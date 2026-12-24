// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.

#include "brpc/handshake/handshake_adapter.h"

#include <algorithm>
#include <cstring>
#include "butil/sys_byteorder.h"

#include "brpc/handshake/rdma_handshake.h"
#include "brpc/handshake/ubshm_handshake.h"
#include "brpc/socket.h"

namespace brpc {
namespace handshake {
namespace {

const auto& Registrations() {
    // Explicit references keep the protocol handlers linked in static builds,
    // including the recognition paths for transports disabled at build time.
    static const HandshakeRegistration* const registrations[] = {
        &GetUBShmHandshakeRegistration(),
        &GetRdmaHandshakeRegistration(),
    };
    return registrations;
}

bool MatchesMagic(const butil::IOBuf& input, const FrameSpec& spec) {
    const size_t len = std::min(input.size(), spec.magic_len);
    size_t offset = 0;
    for (size_t i = 0; offset < len; ++i) {
        const auto block = input.backing_block(i);
        const size_t count = std::min(block.size(), len - offset);
        if (memcmp(block.data(), spec.magic + offset, count) != 0) {
            return false;
        }
        offset += count;
    }
    return true;
}

}  // namespace

const HandshakeRegistration* HandshakeRegistration::Find(SocketMode mode) {
    for (const auto* registration : Registrations()) {
        if (registration->mode == mode) {
            return registration;
        }
    }
    return nullptr;
}

HandshakeAdapter* HandshakeRegistration::MatchHello(const butil::IOBuf& input) {
    for (const auto* registration : Registrations()) {
        for (const auto* frame : registration->hello_frames) {
            if (MatchesMagic(input, *frame) &&
                (!registration->match_hello_fields ||
                 registration->match_hello_fields(input))) {
                return registration->server;
            }
        }
    }
    return nullptr;
}

StepResult HandshakeAdapter::Decline(butil::IOBuf* source, Socket* socket,
                                     HandshakeSession* session) {
    if (!socket->parsing_context()) {
        for (auto* registration : Registrations()) {
            if (registration->server != this) {
                continue;
            }
            for (auto* spec : registration->hello_frames) {
                if (!MatchesMagic(*source, *spec)) {
                    continue;
                }
                std::string payload;
                const auto frame = FrameCodec::ParseBufferedFrame(source, *spec, &payload);
                if (frame == FRAME_NEED_MORE) {
                    return STEP_NEED_MORE;
                }
                if (frame != FRAME_OK) {
                    return STEP_ERROR;
                }
                butil::IOBuf reply;
                if (reply.append(DeclinedHello(*spec)) != 0 ||
                    socket->Write(&reply) != 0) {
                    return STEP_ERROR;
                }
                auto* context = ServerHandshakeContext::Create(this);
                if (!context) {
                    return STEP_ERROR;
                }
                socket->reset_parsing_context(context);
                break;
            }
        }
    }
    if (source->size() < sizeof(uint32_t)) {
        if (session && socket->parsing_context()) {
            session->set_phase(ACK_WAIT);
        }
        return STEP_NEED_MORE;
    }
    uint32_t flags;
    source->cutn(&flags, sizeof(flags));
    socket->reset_parsing_context(nullptr);
    if (!AcceptPositiveAck() && (butil::NetToHost32(flags) & 1)) {
        return STEP_ERROR;
    }
    if (session) {
        session->PublishFallback();
    }
    return STEP_FALLBACK;
}

ParseResult ParseFallbackHandshake(butil::IOBuf* source, Socket* socket) {
    auto& processor = socket->fd_input_processor();
    if (!processor.CanProbeHandshake()) {
        return MakeParseError(PARSE_ERROR_TRY_OTHERS);
    }
    auto* context = dynamic_cast<ServerHandshakeContext*>(socket->parsing_context());
    auto* adapter = context ? context->adapter() :
        (!socket->parsing_context() && !source->empty()
            ? HandshakeRegistration::MatchHello(*source) : nullptr);
    if (!adapter) {
        return MakeParseError(PARSE_ERROR_TRY_OTHERS);
    }
    const auto result = adapter->Decline(source, socket);
    if (result == STEP_NEED_MORE) {
        return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
    }
    processor.FinishHandshake();
    return MakeParseError(result == STEP_ERROR ? PARSE_ERROR_ABSOLUTELY_WRONG
                                               : PARSE_ERROR_TRY_OTHERS);
}

// InputMessenger may call this entry repeatedly while bytes arrive. Keep all
// connection state in HandshakeSession and Socket rather than in the adapter,
// so a single stateless adapter can serve every connection. The parsing
// context retains that selected adapter while waiting for the peer extension
// or ACK, whose frames have no protocol magic of their own.
ParseResult HandshakeAdapter::ExecuteServerHandshake(
    butil::IOBuf* source, Socket* socket) {
    const StepResult result = RunServerStep(source, socket);
    if (result == STEP_NEED_MORE) {
        const int phase = GetSession(socket)->phase(butil::memory_order_acquire);
        if ((phase == ACK_WAIT || phase == EXTENSION_WAIT) &&
            socket->parsing_context() == nullptr) {
            ServerHandshakeContext* context =
                ServerHandshakeContext::Create(this);
            if (context == nullptr) {
                GetSession(socket)->MarkFailed();
                return MakeParseError(PARSE_ERROR_ABSOLUTELY_WRONG);
            }
            socket->reset_parsing_context(context);
        }
        return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
    }

    socket->reset_parsing_context(nullptr);
    if (result == STEP_ERROR) {
        return MakeParseError(PARSE_ERROR_ABSOLUTELY_WRONG);
    }
    if (GetSession(socket)->phase(butil::memory_order_acquire) == ESTABLISHED) {
        // Do not hand this TCP control stream to ordinary RPC parsers. The
        // outer transport event handler stops reading once upgrade completes.
        return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
    }
    return MakeParseError(PARSE_ERROR_TRY_OTHERS);
}

}  // namespace handshake
}  // namespace brpc
