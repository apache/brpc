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
#include "brpc/rdma/rdma_endpoint.h"
#include "brpc/rdma/rdma_helper.h"

namespace brpc {
DECLARE_bool(usercode_in_coroutine);
DECLARE_bool(usercode_in_pthread);

// Test-only injection point: when true, RdmaTransport::DoInit() pretends the
// RdmaEndpoint allocation failed, to exercise the TCP fallback path. Defined
// in this file (not a gflag) so only tests can flip it.
bool g_rdma_ep_alloc_fail = false;

extern SocketVarsCollector *g_vars;

void RdmaTransport::DoInit(Socket *socket, const SocketOptions &options, bool use_gdr) {
    CHECK(_rdma_ep == nullptr);
    // gdr mode is a special mode of rdma mode.
    // both rdma mode and gdr mode need init rdma::RdmaEndpoint.
    if (options.socket_mode == SOCKET_MODE_RDMA ||
            options.socket_mode == SOCKET_MODE_GDR) {
        // g_rdma_ep_alloc_fail simulates a failed new(std::nothrow).
        if (!g_rdma_ep_alloc_fail) {
            _rdma_ep = new(std::nothrow)rdma::RdmaEndpoint(socket, use_gdr);
        }
        if (!_rdma_ep) {
            // Do NOT call socket->SetFailed() here: the Socket still only
            // holds its creation reference at this point, so SetFailed()
            // would synchronously recycle it while OnCreated()/DoInit() are
            // still initializing it. Fall back to TCP instead:
            // - _rdma_state = RDMA_OFF makes the data path use the TCP
            //   transport (CutFromIOBuf*, WaitEpollOut, ...).
            // - socket_mode = SOCKET_MODE_TCP makes the server handshake
            //   (ExecuteServerHandshake) take the fallback path instead of
            //   dereferencing the null endpoint, and makes the client use
            //   the TCP connection logic (Connect() below returns
            //   nullptr so Socket uses its own TCP connect).
            PLOG(ERROR) << "Fail to create RdmaEndpoint, "
                           "fall back to TCP transport";
            _rdma_state = RDMA_OFF;
            socket->_socket_mode = SOCKET_MODE_TCP;
        } else {
            _rdma_state = RDMA_UNKNOWN;
        }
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

void RdmaTransport::Init(Socket *socket, const SocketOptions &options) {
    DoInit(socket, options, false);
}

void RdmaTransport::Release() {
    if (_rdma_ep) {
        delete _rdma_ep;
        _rdma_ep = nullptr;
        _rdma_state = RDMA_UNKNOWN;
    }
}

int RdmaTransport::Reset(int32_t expected_nref) {
    if (_rdma_ep) {
        _rdma_ep->Reset();
        _rdma_state = RDMA_UNKNOWN;
    }
    return 0;
}

std::shared_ptr<AppConnect> RdmaTransport::Connect() {
    // Without an RdmaEndpoint (allocation failed in DoInit) the connection
    // has already fallen back to TCP; returning nullptr makes Socket skip
    // RdmaConnect::StartConnect (which CHECKs for a non-null endpoint) and
    // use its own TCP connection logic (AfterAppConnected directly).
    if (_rdma_ep == nullptr) {
        return nullptr;
    }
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
    if (_rdma_ep && _rdma_state == RDMA_ON) {
        butil::IOBuf *data_arr[1] = {buf};
        return _rdma_ep->CutFromIOBufList(data_arr, 1);
    } else {
        return _tcp_transport->CutFromIOBuf(buf);
    }
}

ssize_t RdmaTransport::CutFromIOBufList(butil::IOBuf **buf, size_t ndata) {
    if (_rdma_ep && _rdma_state == RDMA_ON) {
        return _rdma_ep->CutFromIOBufList(buf, ndata);
    }
    return _tcp_transport->CutFromIOBufList(buf, ndata);
}

#if BRPC_WITH_GDR
ssize_t RdmaTransport::CutFromIOBufList(butil::IOBuf** buf, size_t ndata,
                                        butil::GpuBuf** gpu) {
    // Device bytes require a negotiated GDR connection. Anything else (TCP
    // fallback, plain RDMA, handshake in progress) cannot dereference device
    // memory: fail instead of silently falling back, so the caller can fail
    // the request explicitly instead of the NIC (or CPU) hitting device
    // addresses on a host path. (The endpoint re-checks _use_gdr as well.)
    if (_rdma_ep && _rdma_state == RDMA_ON) {
        return _rdma_ep->CutFromIOBufList(buf, ndata, gpu);
    }
    errno = ENOSYS;
    return -1;
}
#endif  // BRPC_WITH_GDR

int RdmaTransport::WaitEpollOut(butil::atomic<int> *_epollout_butex,
                                    bool pollin, const timespec duetime) {
    if (_rdma_state == RDMA_ON) {
        const int expected_val = _epollout_butex->load(butil::memory_order_acquire);
        CHECK(_rdma_ep != nullptr);
        if (!_rdma_ep->IsWritable()) {
            g_vars->nwaitepollout << 1;
            if (bthread::butex_wait(_epollout_butex, expected_val, &duetime) < 0) {
                if (errno != EAGAIN && errno != ETIMEDOUT) {
                    const int saved_errno = errno;
                    PLOG(WARNING) << "Fail to wait rdma window of " << _socket;
                    _socket->SetFailed(saved_errno,
                                       "Fail to wait rdma window of %s: %s",
                                       _socket->description().c_str(),
                                       berror(saved_errno));
                }
                if (_socket->Failed()) {
                    // NOTE:
                    // Different from TCP, we cannot find the RDMA channel
                    // failed by writing to it. Thus we must check if it
                    // is already failed here.
                    return 1;
                }
            }
        }
    } else {
        return _tcp_transport->WaitEpollOut(_epollout_butex, pollin, duetime);
    }
    return 0;
}

void RdmaTransport::ProcessEvent(bthread_attr_t attr) {
    bthread_t tid;
    if (FLAGS_usercode_in_coroutine) {
        OnEdge(_socket);
    } else if (!EventDispatcherUnsched()) {
        auto rc = bthread_start_urgent(&tid, &attr, OnEdge, _socket);
        if (rc != 0) {
            LOG(FATAL) << "Fail to start ProcessEvent";
            OnEdge(_socket);
        }
    } else if (bthread_start_background(&tid, &attr, OnEdge, _socket) != 0) {
        LOG(FATAL) << "Fail to start ProcessEvent";
        OnEdge(_socket);
    }
}

void RdmaTransport::QueueMessage(InputMessageClosure& input_msg,
                                 int* num_bthread_created, bool last_msg) {
    if (last_msg && !rdma::FLAGS_rdma_use_polling) {
        return;
    }
    InputMessageBase* to_run_msg = input_msg.release();
    if (!to_run_msg) {
        return;
    }

    if (rdma::FLAGS_rdma_disable_bthread) {
        ProcessInputMessage(to_run_msg);
        return;
    }
    // Create bthread for last_msg. The bthread is not scheduled
    // until bthread_flush() is called (in the worse case).

    // TODO(gejun): Join threads.
    bthread_t th;
    bthread_attr_t tmp = (FLAGS_usercode_in_pthread ?
                                      BTHREAD_ATTR_PTHREAD :
                                                                    BTHREAD_ATTR_NORMAL) | BTHREAD_NOSIGNAL;
    tmp.keytable_pool = _socket->keytable_pool();
    tmp.tag = bthread_self_tag();
    bthread_attr_set_name(&tmp, "ProcessInputMessage");

    if (!FLAGS_usercode_in_coroutine && bthread_start_background(
            &th, &tmp, ProcessInputMessage, to_run_msg) == 0) {
        ++*num_bthread_created;
    } else {
        ProcessInputMessage(to_run_msg);
    }
}

void RdmaTransport::Debug(std::ostream &os) {
    if (_rdma_state == RDMA_ON && _rdma_ep) {
        _rdma_ep->DebugInfo(os);
    }
}

int RdmaTransport::ContextInitOrDie(bool serverOrNot, const void* _options) {
    if (serverOrNot) {
        if (!OptionsAvailableOverRdma(static_cast<const ServerOptions *>(_options))) {
            return -1;
        }
        rdma::GlobalRdmaInitializeOrDie();
        if (!rdma::InitPollingModeWithTag(static_cast<const ServerOptions *>(_options)->bthread_tag)) {
            return -1;
        }
    } else {
        if (!OptionsAvailableForRdma(static_cast<const ChannelOptions *>(_options))) {
            return -1;
        }
        rdma::GlobalRdmaInitializeOrDie();
        if (!rdma::InitPollingModeWithTag(bthread_self_tag())) {
            return -1;
        }
        return 0;
    }

    return 0;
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
    if (opt->rtmp_service) {
        LOG(WARNING) << "RTMP is not supported by RDMA";
        return false;
    }
    if (opt->has_ssl_options()) {
        LOG(WARNING) << "SSL is not supported by RDMA";
        return false;
    }
    if (opt->nshead_service) {
        LOG(WARNING) << "NSHEAD is not supported by RDMA";
        return false;
    }
    if (opt->mongo_service_adaptor) {
        LOG(WARNING) << "MONGO is not supported by RDMA";
        return false;
    }
    return true;
}
} // namespace brpc
#endif
