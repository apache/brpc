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

#include <algorithm>
#include <iterator>

#include "butil/logging.h"
#include "butil/binary_printer.h"
#include "bthread/unstable.h"
#include "brpc/options.pb.h"
#include "brpc/transport.h"
#include "brpc/input_messenger_processor.h"
#include "brpc/input_messenger.h"

namespace brpc {

DECLARE_uint64(max_body_size);

const size_t MSG_SIZE_WINDOW = 10;  // Take last so many message into stat.
const size_t MIN_ONCE_READ = 4096;
const size_t MAX_ONCE_READ = 524288;

static const char* StreamTypeName(InputMessengerProcessor::StreamType type) {
    switch (type) {
    case InputMessengerProcessor::STREAM_NONE: return "none";
    case InputMessengerProcessor::STREAM_TCP_FD: return "tcp_fd";
    case InputMessengerProcessor::STREAM_RDMA_QP: return "rdma_qp";
    case InputMessengerProcessor::STREAM_URMA_JETTY: return "urma_jetty";
    }
    return "unknown";
}

InputMessengerProcessor::ParsingStreamGuard::ParsingStreamGuard(Socket* socket, StreamType type)
    : _socket(socket) {
    CHECK(socket != nullptr)
        << "Parsing through a processor that was never Init()ed, socket is NULL";
    CHECK_NE(STREAM_NONE, type)
        << "Parsing through a processor that was never Init()ed, " << *socket;
    CHECK_EQ(STREAM_NONE, socket->parsing_stream_type())
        << "Two input streams of " << *socket << " are parsing at the same time: "
        << StreamTypeName(socket->parsing_stream_type()) << " and "
        << StreamTypeName(type);
    socket->set_parsing_stream_type(type);
}

InputMessengerProcessor::ParsingStreamGuard::~ParsingStreamGuard() {
    _socket->set_parsing_stream_type(STREAM_NONE);
}

static constexpr ProtocolType SHARED_RESPONSE_PROTOCOLS[] = {
    PROTOCOL_BAIDU_STD,
#if BRPC_WITH_FLATBUFFERS
    PROTOCOL_FLATBUFFERS_RPC,
#endif
    // A baidu_std stream sends STRM frames on the same socket as its RPC.
    PROTOCOL_STREAMING_RPC,
};

bool InputMessengerProcessor::IsSharedResponseProtocol(int index) {
    return std::any_of(std::begin(SHARED_RESPONSE_PROTOCOLS),
                        std::end(SHARED_RESPONSE_PROTOCOLS),
                        [index](ProtocolType protocol) { return index == protocol; });
}

ParseResult InputMessengerProcessor::CutInputMessage(InputMessenger* messenger,
                                                     bool read_eof, size_t* index) {
    ParsingStreamGuard parsing_stream_guard(_socket, _stream_type);
    InputMessageHandler* handlers = messenger->_handlers;
    int preferred = _socket->preferred_index();
    int max_index = (int)messenger->_max_index.load(butil::memory_order_acquire);
    // Try preferred handler first. The preferred_index is set on last
    // selection or by client.
    if (preferred >= 0 && preferred <= max_index && handlers[preferred].parse != nullptr) {
        size_t initial_size = _read_buf.size();
        for (size_t attempt = 0; attempt <= arraysize(SHARED_RESPONSE_PROTOCOLS); ++attempt) {
            int cur_index = preferred;
            if (attempt != 0) {
                cur_index = SHARED_RESPONSE_PROTOCOLS[attempt - 1];
                if (cur_index == preferred || cur_index > max_index ||
                    handlers[cur_index].parse == nullptr) {
                    continue;
                }
            }
            ParseResult result =
                handlers[cur_index].parse(&_read_buf, _socket, read_eof,
                                          handlers[cur_index].arg);
            if (result.is_ok() ||
                result.error() == PARSE_ERROR_NOT_ENOUGH_DATA) {
                _socket->set_preferred_index(cur_index);
                *index = cur_index;
                return result;
            } else if (result.error() != PARSE_ERROR_TRY_OTHERS) {
                // Critical error, return directly.
                LOG_IF(ERROR, result.error() == PARSE_ERROR_TOO_BIG_DATA)
                    << "A message from " << _socket->remote_side()
                    << "(protocol=" << handlers[cur_index].name
                    << ") is bigger than " << FLAGS_max_body_size
                    << " bytes, the connection will be closed."
                    " Set max_body_size to allow bigger messages";
                return result;
            }

            if (!_socket->CreatedByConnect()) {
                // Try other protocols.
                //
                // A handler may lean on this: returning PARSE_ERROR_NOT_ENOUGH_DATA
                // above keeps `preferred_index' pinned on it, TRY_OTHERS here gives
                // it up. RdmaEndpoint::ExecuteServerHandshake() pins itself that way
                // to keep the last handshake read from being taken for a protocol
                // detection. See the tail of its phase 2 before changing what
                // happens to `preferred_index' here.
                break;
            }
            // A later request may have changed the client's hint. Let the other
            // registered response parsers check their signatures at the same boundary.
            if (!IsSharedResponseProtocol(preferred) || _parser_has_partial_message ||
                _read_buf.size() != initial_size) {
                break;
            }
        }
        if (_socket->CreatedByConnect()) {
            LOG(ERROR) << "Fail to parse response from " << _socket->remote_side()
                       << " by " << handlers[preferred].name << " at client-side";
            return MakeParseError(PARSE_ERROR_ABSOLUTELY_WRONG);
        }
        // Clear context before trying next protocol which probably has
        // an incompatible context with the current one.
        if (_socket->parsing_context()) {
            _socket->reset_parsing_context(nullptr);
        }
        _socket->set_preferred_index(-1);
    }
    // A non-negative max_index (acquire) implies _probe_order is set.
    const int* probe_order = messenger->_probe_order;
    for (size_t k = 0; max_index >= 0 && k < messenger->_capacity; ++k) {
        const int i = probe_order[k];
        if (i > max_index || i == preferred || handlers[i].parse == nullptr) {
            // Don't try preferred handler(already tried) or invalid handler
            continue;
        }
        ParseResult result = handlers[i].parse(&_read_buf, _socket, read_eof, handlers[i].arg);
        if (result.is_ok() ||
            result.error() == PARSE_ERROR_NOT_ENOUGH_DATA) {
            _socket->set_preferred_index(i);
            *index = i;
            return result;
        } else if (result.error() != PARSE_ERROR_TRY_OTHERS) {
            // Critical error, return directly.
            LOG_IF(ERROR, result.error() == PARSE_ERROR_TOO_BIG_DATA)
                << "A message from " << _socket->remote_side()
                << "(protocol=" << handlers[i].name
                << ") is bigger than " << FLAGS_max_body_size
                << " bytes, the connection will be closed."
                " Set max_body_size to allow bigger messages";
            return result;
        }
        // Clear context before trying next protocol which definitely has
        // an incompatible context with the current one.
        if (_socket->parsing_context()) {
            _socket->reset_parsing_context(nullptr);
        }
        // Try other protocols.
    }
    return MakeParseError(PARSE_ERROR_TRY_OTHERS);
}

size_t InputMessengerProcessor::OnceReadSize() const {
    size_t once_read = _avg_msg_size * 16;
    if (once_read < MIN_ONCE_READ) {
        once_read = MIN_ONCE_READ;
    } else if (once_read > MAX_ONCE_READ) {
        once_read = MAX_ONCE_READ;
    }
    return once_read;
}

void InputMessengerProcessor::Reset() {
    _read_buf.clear();
    _parser_has_partial_message = false;
    ResetMsgSizeStats();
}

InputMessengerProcessor::MessageBatch::MessageBatch(
        Socket* s, uint64_t received, uint64_t realtime, InputMessageClosure* last)
    : socket(s), messenger(static_cast<InputMessenger*>(s->user())),
      received_us(received), base_realtime(realtime), last_msg(last) {}

void InputMessengerProcessor::MessageBatch::RecordInput(size_t bytes) {
    socket->AddInputBytes(bytes);
    socket->_last_readtime_us.store(received_us, butil::memory_order_relaxed);
}

void InputMessengerProcessor::MessageBatch::DispatchLastMessage() {
    // Polling transports (e.g. RDMA polling mode) must offload even the last
    // message to a worker bthread so user callbacks never block the poller.
    if (socket->_socket_mode == SOCKET_MODE_RDMA ||
        socket->_socket_mode == SOCKET_MODE_UBRING ||
        socket->_socket_mode == SOCKET_MODE_URMA) {
        socket->_transport->QueueMessage(*last_msg, true, &num_bthread_created);
    }
}

InputMessengerProcessor::MessageBatch::~MessageBatch() {
    // Wake any queued bthreads even if an inline callback calls bthread_exit().
    if (num_bthread_created != 0) {
        bthread_flush();
    }
}

int InputMessengerProcessor::ProcessNewMessage(ssize_t bytes, bool read_eof,
                                               uint64_t received_us,
                                               uint64_t base_realtime,
                                               InputMessageClosure* last_msg) {
    MessageBatch batch(_socket, received_us, base_realtime, last_msg);
    batch.RecordInput(bytes);
    int rc = ProcessBufferedMessages(read_eof, &batch);
    batch.DispatchLastMessage();
    return rc;
}

int InputMessengerProcessor::ProcessBufferedMessages(bool read_eof, MessageBatch* batch) {
    size_t last_size = _read_buf.size();
    while (true) {
        size_t index = 8888;
        ParseResult pr = CutInputMessage(batch->messenger, read_eof, &index);
        size_t cur_size = _read_buf.size();
        if (!pr.is_ok()) {
            if (pr.error() == PARSE_ERROR_NOT_ENOUGH_DATA) {
                // An empty probe consumes nothing and preserves the parser state.
                if (last_size != cur_size) {
                    _parser_has_partial_message = true;
                    _consumed_msg_bytes += last_size - cur_size;
                }
                return 0;
            } else if (pr.error() == PARSE_ERROR_TRY_OTHERS) {
                LOG(WARNING) << "Close " << *_socket << " due to unknown message: "
                             << butil::ToPrintable(_read_buf);
                _socket->SetFailed(EINVAL, "Close %s due to unknown message",
                                   _socket->description().c_str());
            } else {
                LOG(WARNING) << "Close " << *_socket << ": " << pr.error_str();
                _socket->SetFailed(EINVAL, "Close %s: %s",
                                   _socket->description().c_str(), pr.error_str());
            }
            return -1;
        }

        if (cur_size == 0) {
            _read_buf.return_cached_blocks();
        }
        size_t size = _consumed_msg_bytes + (last_size - cur_size);
        // Each PARSE_OK contributes one size sample, including a progressive
        // HTTP header and the later null result when its body completes.
        _consumed_msg_bytes = 0;
        // Track the logical boundary separately. A progressive HTTP message
        // remains partial until the parser releases its context.
        _parser_has_partial_message = _socket->is_read_progressive() &&
                                      pr.message() != nullptr &&
                                      _socket->parsing_context() == pr.message();
        last_size = cur_size;
        DestroyingPtr<InputMessageBase> msg(pr.message());
        if (PrepareMessage(index, size, batch, &msg) != 0) {
            return -1;
        }
        if (msg.get() != nullptr) {
            batch->last_msg->reset(msg.release());
            if (_socket->is_read_progressive()) {
                _socket->_transport->QueueMessage(*batch->last_msg, false,
                                                  &batch->num_bthread_created);
                bthread_flush();
                batch->num_bthread_created = 0;
            }
        }
    }
}

int InputMessengerProcessor::PrepareMessage(
        size_t index, size_t size, MessageBatch* batch, DestroyingPtr<InputMessageBase>* message) {
    _socket->AddInputMessages(1);
    size_t old_avg = _avg_msg_size;
    if (old_avg != 0) {
        _avg_msg_size = (old_avg * (MSG_SIZE_WINDOW - 1) + size) / MSG_SIZE_WINDOW;
    } else {
        _avg_msg_size = size;
    }
    InputMessageBase* msg = message->get();
    if (msg == nullptr) {
        return 0;
    }
    msg->_received_us = batch->received_us;
    msg->_base_real_us = batch->base_realtime;
    _socket->_transport->QueueMessage(*batch->last_msg, false, &batch->num_bthread_created);
    const InputMessageHandler& handler = batch->messenger->_handlers[index];
    if (handler.process == nullptr) {
        LOG(ERROR) << "process of index=" << index << " is NULL";
        message->reset();
        return 0;
    }
    _socket->ReAddress(&msg->_socket);
    _socket->PostponeEOF();
    msg->_process = handler.process;
    msg->_arg = handler.arg;
    if (handler.verify != nullptr) {
        int auth_error = 0;
        if (_socket->FightAuthentication(&auth_error) == 0) {
            if (handler.verify(msg)) {
                _socket->SetAuthentication(0);
            } else {
                // SetAuthentication calls SetFailed before waking waiters.
                _socket->SetAuthentication(ERPCAUTH);
                LOG(WARNING) << "Fail to authenticate " << *_socket;
                return -1;
            }
        } else if (auth_error != 0) {
            return -1;
        }
    }
    return 0;
}

} // namespace brpc
