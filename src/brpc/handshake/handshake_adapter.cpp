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
#include <new>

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

class FallbackHandshakeContext : public Destroyable {
public:
    FallbackHandshakeContext(HandshakeAdapter* handler, Socket* socket)
        : adapter(handler), session(socket) {}

    void Destroy() override { delete this; }

    HandshakeAdapter* const adapter;
    HandshakeSession session;
};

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

ParseResult ParseFallbackHandshake(butil::IOBuf* source, Socket* socket) {
    auto& processor = socket->fd_input_processor();
    if (!processor.CanProbeHandshake()) {
        return MakeParseError(PARSE_ERROR_TRY_OTHERS);
    }
    Destroyable* current = socket->parsing_context();
    auto* context = dynamic_cast<FallbackHandshakeContext*>(current);
    std::unique_ptr<FallbackHandshakeContext> pending;
    if (context == nullptr) {
        if (current != nullptr || source->empty()) {
            return MakeParseError(PARSE_ERROR_TRY_OTHERS);
        }
        auto* adapter = HandshakeRegistration::MatchHello(*source);
        if (adapter == nullptr) {
            return MakeParseError(PARSE_ERROR_TRY_OTHERS);
        }
        pending.reset(new (std::nothrow) FallbackHandshakeContext(
            adapter, socket));
        if (!pending) {
            return MakeParseError(PARSE_ERROR_NO_RESOURCE);
        }
        context = pending.get();
    }

    const StepResult result = context->adapter->RunFallback(
        source, &context->session);
    if (result == STEP_NEED_MORE) {
        if (pending &&
            context->session.phase(butil::memory_order_acquire) == ACK_WAIT) {
            socket->reset_parsing_context(pending.release());
        }
        return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
    }
    if (current != nullptr) {
        socket->reset_parsing_context(nullptr);
    }
    if (result == STEP_FALLBACK) {
        processor.FinishHandshake();
    }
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
