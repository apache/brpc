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

#if BRPC_WITH_RDMA

#include "brpc/rdma_transport.h"
#include "brpc/event_dispatcher.h"
#include "brpc/tcp_transport.h"
#include "brpc/input_messenger.h"
#include "brpc/policy/baidu_rpc_protocol.h"
#include "brpc/policy/flatbuffers_protocol.h"
#include "brpc/policy/rpc_message.h"
#include "brpc/rdma/rdma_endpoint.h"
#include "brpc/rdma/rdma_helper.h"
#include "brpc/rdma/read_allocator.h"
#include "brpc/rdma/read_frame.h"
#include "brpc/rdma/rq_connection.h"

namespace brpc {
DECLARE_bool(usercode_in_coroutine);
DECLARE_bool(usercode_in_pthread);
namespace rdma {
DECLARE_bool(rdma_connect_srq);
}

extern SocketVarsCollector *g_vars;

namespace {

// On success the new bthread owns msg. On failure the caller still owns it.
int StartMessageBthread(InputMessageBase* msg, bthread_attr_t attr, void* (*run)(void*)) {
    attr.tag = bthread_self_tag();
    attr.keytable_pool = msg->socket()->keytable_pool();
    bthread_t th;
    return bthread_start_background(&th, &attr, run, msg);
}

template <bool handles_refusal>
void* ProcessAfterRead(void* arg) {
    auto* msg = static_cast<policy::RpcMessage*>(arg);
    if (!msg->WaitForRead(msg->socket())) {
        msg->Destroy();
        return nullptr;
    }
    if (!handles_refusal && msg->read_allocation_error != 0) {
        msg->socket()->SetFailed(EPROTONOSUPPORT, "RPC handler cannot process a refused RDMA READ");
        msg->Destroy();
        return nullptr;
    }
    if (!FLAGS_usercode_in_pthread) {
        return Transport::ProcessInputMessage(msg);
    }
    // A BTHREAD_ATTR_PTHREAD task pins an OS worker thread during butex_wait.
    // Wait in this suspendable bthread first, then hop to BTHREAD_ATTR_PTHREAD
    // once WaitForRead() has consumed `read_handle'.
    int rc = StartMessageBthread(msg, BTHREAD_ATTR_PTHREAD, Transport::ProcessInputMessage);
    if (rc != 0) {
        LOG(ERROR) << "Failed to schedule ready RDMA READ message: " << berror(rc);
        msg->socket()->SetFailed(rc, "Failed to schedule ready RDMA READ message");
        msg->Destroy();
    }
    return nullptr;
}

}  // namespace

int RdmaTransport::SetupWrite(size_t read_bulk_size, butil::IOBuf* data) {
    if (_rdma_state == RDMA_ON) {
        return _rdma_ep->SetupWrite(read_bulk_size, data);
    }
    return 0;
}

void RdmaTransport::Init(Socket *socket, const SocketOptions &options) {
    CHECK(_rdma_ep == nullptr);
    _prpc_read_handler = {};
    _frpc_read_handler = {};
    _read_handlers_resolved = false;
    if (options.socket_mode == SOCKET_MODE_RDMA) {
        _rdma_ep = new rdma::RdmaEndpoint(socket);
        _rdma_state = RDMA_UNKNOWN;
    } else {
        _rdma_state = RDMA_OFF;
        socket->_socket_mode = SOCKET_MODE_TCP;
    }
    _socket = socket;
    _default_connect = options.app_connect;
    _on_edge_trigger = options.on_edge_triggered_events;
    if (options.need_on_edge_trigger && _on_edge_trigger == nullptr) {
        if (_rdma_ep != nullptr) {
            _on_edge_trigger = rdma::RdmaEndpoint::OnNewDataFromTcp;
        } else {
            _on_edge_trigger = InputMessenger::OnNewMessages;
        }
    }
    _tcp_transport = std::make_shared<TcpTransport>();
    _tcp_transport->Init(socket, options);
}

void RdmaTransport::EnsureReadHandlersResolved() {
    if (BAIDU_LIKELY(_read_handlers_resolved)) {
        return;
    }
    _read_handlers_resolved = true;
    auto messenger = dynamic_cast<InputMessenger*>(_socket->user());
    if (messenger == nullptr) {
        return;
    }
    BAIDU_SCOPED_LOCK(messenger->_add_handler_mutex);
    if (messenger->_handlers == nullptr) {
        return;
    }
    auto cache = [&](int index, InputMessageHandler::Parse parse,
                     InputMessageHandler::Verify verify,
                     InputMessageHandler::Process request,
                     InputMessageHandler::Process response,
                     ReadHandler* entry) {
        if (index < 0 || static_cast<size_t>(index) >= messenger->_capacity ||
            entry->index != -EPROTO) {
            return;
        }
        const InputMessageHandler& handler = messenger->_handlers[index];
        if (handler.parse != parse) {
            return;
        }
        ReadHandler result{index,
                           handler.process == request || handler.process == response};
        if (handler.verify != nullptr && handler.verify != verify) {
            // PrepareMessage() runs `verify' before WaitForRead(); custom verifiers
            // might inspect the not-yet-transferred payload or cast to MostCommonMessage.
            result = {-EPROTONOSUPPORT, false};
        }
        *entry = result;
    };
    if (!messenger->_non_protocol) {
        cache(PROTOCOL_BAIDU_STD, policy::ParseRpcMessage, policy::VerifyRpcRequest,
              policy::ProcessRpcRequest, policy::ProcessRpcResponse,
              &_prpc_read_handler);
#if BRPC_WITH_FLATBUFFERS
        cache(PROTOCOL_FLATBUFFERS_RPC, policy::ParseFlatBuffersMessage,
              policy::VerifyFlatBuffersRequest, policy::ProcessFlatBuffersRequest,
              policy::ProcessFlatBuffersResponse, &_frpc_read_handler);
#endif
        return;
    }
    int max_index = messenger->_max_index.load(butil::memory_order_relaxed);
    for (int i = 0; i <= max_index; ++i) {
        cache(i, policy::ParseRpcMessage, policy::VerifyRpcRequest,
              policy::ProcessRpcRequest, policy::ProcessRpcResponse,
              &_prpc_read_handler);
#if BRPC_WITH_FLATBUFFERS
        cache(i, policy::ParseFlatBuffersMessage,
              policy::VerifyFlatBuffersRequest, policy::ProcessFlatBuffersRequest,
              policy::ProcessFlatBuffersResponse, &_frpc_read_handler);
#endif
    }
}

void RdmaTransport::Release() {
    if (_rdma_ep != nullptr) {
        delete _rdma_ep;
        _rdma_ep = nullptr;
        _rdma_state = RDMA_UNKNOWN;
    }
    _prpc_read_handler = {};
    _frpc_read_handler = {};
    _read_handlers_resolved = false;
}

int RdmaTransport::Reset(int32_t expected_nref) {
    if (_rdma_ep != nullptr) {
        _rdma_ep->Reset();
        _rdma_state = RDMA_UNKNOWN;
    }
    _prpc_read_handler = {};
    _frpc_read_handler = {};
    _read_handlers_resolved = false;
    return 0;
}

std::shared_ptr<AppConnect> RdmaTransport::Connect() {
    if (_default_connect == nullptr) {
        return  std::make_shared<rdma::RdmaConnect>();
    }
    return _default_connect;
}

int RdmaTransport::CutFromIOBuf(butil::IOBuf *buf) {
    // Only send over the RDMA channel once the handshake has NEGOTIATED it
    // (RDMA_ON). While the state is still RDMA_UNKNOWN (handshake in progress,
    // or a server connection that turned out to be plain TCP and never
    // handshook) or RDMA_OFF (fell back), the QP is not usable and everything
    // must go over the TCP fd. Mirrors the RDMA_ON check in WaitEpollOut().
    if (_rdma_ep != nullptr && _rdma_state == RDMA_ON) {
        butil::IOBuf *data_arr[1] = {buf};
        return _rdma_ep->CutFromIOBufList(data_arr, 1);
    } else {
        return _tcp_transport->CutFromIOBuf(buf);
    }
}

ssize_t RdmaTransport::CutFromIOBufList(butil::IOBuf **buf, size_t ndata) {
    if (_rdma_ep != nullptr && _rdma_state == RDMA_ON) {
        return _rdma_ep->CutFromIOBufList(buf, ndata);
    }
    return _tcp_transport->CutFromIOBufList(buf, ndata);
}

int RdmaTransport::WaitEpollOut(butil::atomic<int>* epollout_butex,
                                bool pollin, const timespec duetime) {
    if (_rdma_state != RDMA_ON) {
        return _tcp_transport->WaitEpollOut(epollout_butex, pollin, duetime);
    }
    // OnFailed() increments this sequence before waking writers. Check the
    // socket after the snapshot so an earlier failure cannot leave us asleep.
    int expected_val = epollout_butex->load(butil::memory_order_acquire);
    if (_socket->Failed()) {
        return 1;
    }
    CHECK(_rdma_ep != nullptr);
    if (_rdma_ep->IsWritable()) {
        return 0;
    }
    g_vars->nwaitepollout << 1;
    if (bthread::butex_wait(epollout_butex, expected_val, &duetime) < 0 &&
        errno != EAGAIN && errno != ETIMEDOUT) {
        int saved_errno = errno;
        PLOG(WARNING) << "Fail to wait rdma window of " << _socket;
        _socket->SetFailed(saved_errno, "Fail to wait rdma window of %s: %s",
                           _socket->description().c_str(), berror(saved_errno));
    }
    // A wake from OnFailed() can make butex_wait return success.
    return _socket->Failed() ? 1 : 0;
}

void RdmaTransport::ProcessEvent(bthread_attr_t attr) {
    bthread_t tid;
    if (FLAGS_usercode_in_coroutine) {
        OnEdge(_socket);
    } else if (!EventDispatcherUnsched()) {
        int rc = bthread_start_urgent(&tid, &attr, OnEdge, _socket);
        if (rc != 0) {
            LOG(FATAL) << "Fail to start ProcessEvent";
            OnEdge(_socket);
        }
    } else if (bthread_start_background(&tid, &attr, OnEdge, _socket) != 0) {
        LOG(FATAL) << "Fail to start ProcessEvent";
        OnEdge(_socket);
    }
}

int RdmaTransport::ProcessRdmaMessages(
        InputMessengerProcessor& processor, uint64_t received_us, uint64_t base_realtime,
        rdma::ReadInputBatch* input, InputMessageClosure* last_msg) {
    InputMessengerProcessor::MessageBatch batch(_socket, received_us, base_realtime, last_msg);
    if (input->new_bytes != 0) {
        // CQ receipt updates `_last_readtime_us'; deferred READ retries must not refresh idle timers.
        _socket->AddInputBytes(input->new_bytes);
    }
    int rc = ProcessRdmaParts(processor, input, &batch);
    batch.DispatchLastMessage();
    return rc;
}

int RdmaTransport::ProcessRdmaParts(
        InputMessengerProcessor& processor, rdma::ReadInputBatch* input,
        InputMessengerProcessor::MessageBatch* batch) {
    // In [SEND A][READ B][SEND C], B is parsed from its own
    // part.data. If A is incomplete, we could dispatch B and then consume
    // C's header as the missing tail of A. A streaming parser may have
    // consumed all of A's prefix, so check its state even when read_buf is empty.
    auto at_message_boundary = [&]() {
        if (processor.AtMessageBoundary()) {
            return true;
        }
        _socket->SetFailed(EPROTO, "RDMA READ starts inside an unfinished message");
        return false;
    };
    for (rdma::ReadInputPart& part : input->parts) {
        if (!part.IsRead()) {
            processor.read_buf().append(part.data.movable());
            if (processor.ProcessBufferedMessages(false, batch) != 0) {
                return -1;
            }
            continue;
        }
        if (!at_message_boundary()) {
            return -1;
        }
        EnsureReadHandlersResolved();

        const policy::RpcHeader& header = part.rpc_header;
        ProtocolType type = header.protocol;
        ReadHandler handler;
        if (type == PROTOCOL_BAIDU_STD) {
            handler = _prpc_read_handler;
        } else if (type == PROTOCOL_FLATBUFFERS_RPC) {
            handler = _frpc_read_handler;
        }
        int index = handler.index;
        if (index < 0) {
            _socket->SetFailed(-index, "No compatible handler for RDMA READ protocol %d: %s",
                               type, berror(-index));
            return -1;
        }

        // A stream frame or a concurrent RPC may have changed the client's hint.
        const int previous = _socket->preferred_index();
        if (previous >= 0 && previous != index && _socket->CreatedByConnect() &&
            !InputMessengerProcessor::IsSharedResponseProtocol(previous)) {
            _socket->SetFailed(EPROTO, "Unexpected RDMA READ protocol %d on client protocol %d",
                               type, previous);
            return -1;
        }

        if (part.allocation_error != 0 && !handler.handles_deferred_read) {
            _socket->SetFailed(EPROTONOSUPPORT, "RPC handler cannot process a refused RDMA READ");
            return -1;
        }
        // A READ part carries only its inline prefix in `part.data' here; the
        // trailing `part.bulk_size' bytes still count toward `header.body_size'.
        size_t size = part.data.size();
        uint64_t missing_bytes = part.bulk_size;
        if (size + missing_bytes != policy::RpcHeader::SIZE + uint64_t{header.body_size} ||
            header.body_size > FLAGS_max_body_size || header.meta_size > header.body_size ||
            part.bulk_size > header.body_size - header.meta_size) {
            _socket->SetFailed(EPROTO, "RDMA READ requires exactly one message of protocol %d", type);
            return -1;
        }
        policy::RpcMessage* rpc = policy::RpcMessage::Get();
        if (rpc == nullptr) {
            _socket->SetFailed(ENOMEM, "Failed to allocate RDMA READ message");
            return -1;
        }
        part.data.pop_front(policy::RpcHeader::SIZE);
        part.data.cutn(&rpc->meta, header.meta_size);
        rpc->payload.swap(part.data);
        rpc->read_bulk_size = part.bulk_size;
        rpc->read_allocation_error = part.allocation_error;
        rpc->read_handle = std::move(part.handle);
        if (previous >= 0 && previous != index && !_socket->CreatedByConnect() &&
            _socket->parsing_context() != nullptr) {
            _socket->reset_parsing_context(nullptr);
        }
        _socket->set_preferred_index(index);
        DestroyingPtr<InputMessageBase> msg(rpc);
        if (processor.PrepareMessage(index, size, batch, &msg) != 0) {
            return -1;
        }
        if (msg.get() == nullptr) {
            continue;
        }

        // Built-in handlers validate inline metadata before calling WaitForRead().
        // Custom handlers need the full payload materialized before entry, and
        // -usercode_in_pthread must wait in a normal bthread first so WaitForRead()
        // never pins an OS pthread worker while the READ or allocation is pending.
        void* (*run)(void*) = ProcessInputMessage;
        if (!handler.handles_deferred_read) {
            run = ProcessAfterRead<false>;
        } else if (FLAGS_usercode_in_pthread) {
            run = ProcessAfterRead<true>;
        }
        int rc = StartMessageBthread(msg.release(), BTHREAD_ATTR_NORMAL, run);
        if (rc != 0) {
            LOG(ERROR) << "Failed to schedule RDMA READ message: " << berror(rc);
            rpc->Destroy();
            _socket->SetFailed(rc, "Failed to schedule RDMA READ message");
            return -1;
        }
    }
    // We may have seen B's READ header while admission is pending or its
    // inline bytes are incomplete. The loop has no part for B yet, but the
    // header already tells us that A must end here.
    if (input->requires_message_boundary_at_end && !at_message_boundary()) {
        return -1;
    }
    return 0;
}

void RdmaTransport::QueueMessage(InputMessageClosure& input_msg, bool last_msg,
                                 int* num_bthread_created) {
    if (last_msg && !rdma::FLAGS_rdma_use_polling) {
        return;
    }
    InputMessageBase* to_run_msg = input_msg.release();
    if (to_run_msg == nullptr) {
        return;
    }

    // MessageBatch flushes the bthreads queued with BTHREAD_NOSIGNAL.
    if (TryQueueMessage(to_run_msg, BTHREAD_NOSIGNAL)) {
        ++*num_bthread_created;
    } else {
        ProcessInputMessage(to_run_msg);
    }
}

bool RdmaTransport::TryQueueMessage(InputMessageBase* msg, bthread_attrflags_t flags) {
    if (rdma::FLAGS_rdma_disable_bthread || FLAGS_usercode_in_coroutine) {
        return false;
    }
    bthread_attr_t attr = (FLAGS_usercode_in_pthread ?
        BTHREAD_ATTR_PTHREAD : BTHREAD_ATTR_NORMAL) | flags;
    bthread_attr_set_name(&attr, "ProcessInputMessage");
    return StartMessageBthread(msg, attr, ProcessInputMessage) == 0;
}

void RdmaTransport::Debug(std::ostream &os) {
    if (_rdma_state == RDMA_ON && _rdma_ep) {
        _rdma_ep->DebugInfo(os, "\n");
    }
}

int RdmaTransport::ContextInitOrDie(bool serverOrNot, const void* _options) {
    bthread_tag_t tag;
    if (serverOrNot) {
        auto options = static_cast<const ServerOptions*>(_options);
        if (!OptionsAvailableOverRdma(options)) {
            return -1;
        }
        tag = options->bthread_tag;
    } else {
        if (!OptionsAvailableForRdma(static_cast<const ChannelOptions *>(_options))) {
            return -1;
        }
        tag = bthread_self_tag();
    }
    rdma::GlobalRdmaInitializeOrDie();
    // A client starting with SRQ can initialize its target pool in the v3
    // private-RQ hello if the peer declines SRQ. Servers can accept either mode.
    if ((serverOrNot || !rdma::FLAGS_rdma_connect_srq || !rdma::IsSrqAvailable()) &&
        rdma::RqConnection::CanNegotiateRead()) {
        int rc = rdma::GetReceiveAllocator(nullptr);
        if (rc != 0) {
            errno = rc;
            return -1;
        }
    }
    return rdma::InitPollingModeWithTag(tag, nullptr, nullptr, nullptr) ? 0 : -1;
}

bool RdmaTransport::OptionsAvailableForRdma(const ChannelOptions* opt) {
    if (opt->has_ssl_options()) {
        LOG(WARNING) << "Cannot use SSL and RDMA at the same time";
        return false;
    }
    if (!rdma::SupportedByRdma(opt->protocol.name())) {
        LOG(WARNING) << "Cannot use " << opt->protocol.name()
                     << " over RDMA";
        return false;
    }
    return true;
}

bool RdmaTransport::OptionsAvailableOverRdma(const ServerOptions* opt) {
    if (opt->rtmp_service != nullptr) {
        LOG(WARNING) << "RTMP is not supported by RDMA";
        return false;
    }
    if (opt->has_ssl_options()) {
        LOG(WARNING) << "SSL is not supported by RDMA";
        return false;
    }
    if (opt->nshead_service != nullptr) {
        LOG(WARNING) << "NSHEAD is not supported by RDMA";
        return false;
    }
    if (opt->mongo_service_adaptor != nullptr) {
        LOG(WARNING) << "MONGO is not supported by RDMA";
        return false;
    }
    return true;
}
} // namespace brpc
#endif
