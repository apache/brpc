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

#include <algorithm>                            // std::min
#include <gflags/gflags.h>

#include <memory>
#include <string>
#include "butil/fd_guard.h"
#include "butil/fd_utility.h"
#include "butil/memory/scope_guard.h"
#include "butil/logging.h"                   // CHECK, LOG
#include "butil/sys_byteorder.h"             // HostToNet,NetToHost
#include "bthread/bthread.h"
#include "brpc/errno.pb.h"
#include "brpc/event_dispatcher.h"
#include "brpc/input_messenger.h"
#include "brpc/socket.h"
#include "brpc/reloadable_flags.h"
#include "brpc/rdma/block_pool.h"
#include "brpc/rdma/rdma_helper.h"
#include "brpc/rdma/rdma_endpoint.h"
#include "brpc/rdma/srq_worker.h"
#include "brpc/rdma/rq_connection.h"
#include "brpc/rdma_transport.h"
#include "brpc/rdma/rdma_handshake.h"
#include "brpc/rdma/rdma_handshake_constants.h"

DECLARE_int32(task_group_ntags);

namespace brpc {
namespace rdma {

extern bool g_skip_rdma_init;
// Fault injection for hardware-free handshake tests.
butil::atomic<bool> g_fail_resource_alloc_for_test{false};
butil::atomic<bool> g_fail_srq_bringup_for_test{false};

DEFINE_bool(rdma_recv_zerocopy, true, "Enable zerocopy for receive side");
DEFINE_int32(rdma_zerocopy_min_size, 512, "The minimal size for receive zerocopy");
DEFINE_bool(rdma_trace_verbose, false, "Print log message verbosely");
BRPC_VALIDATE_GFLAG(rdma_trace_verbose, brpc::PassValidate);
DEFINE_bool(rdma_connect_srq, false, "Prefer shared receive queues on outgoing v3 RDMA handshakes");
DEFINE_bool(rdma_accept_srq, true, "Accept shared receive queues on incoming RDMA handshakes");
BRPC_VALIDATE_GFLAG(rdma_accept_srq, brpc::PassValidate);
DEFINE_bool(rdma_disable_bthread, false,
            "Dispatch two-sided messages inline and use pthread attributes for pollers. "
            "One-sided RDMA READ waits and asynchronous Buddy pool wakeups still use "
            "normal bthreads to avoid blocking the CQ");

RdmaEndpoint::RdmaEndpoint(Socket* s)
    : _socket(s)
    , _state(UNINIT)
    , _handshake_version(0)
    , _local_info(DefaultRdmaLocalInfo(RdmaQueueMode::PRIVATE_RQ)) {
    _read_butex = bthread::butex_create_checked<butil::atomic<int> >();
    _input_processor.Init(s, InputMessengerProcessor::STREAM_RDMA_QP);
}

RdmaEndpoint::~RdmaEndpoint() {
    Reset();
    bthread::butex_destroy(_read_butex);
}

void RdmaEndpoint::Reset() {
    DeallocateResources();
    SelectQueueMode(RdmaQueueMode::PRIVATE_RQ);
    _state.store(UNINIT, butil::memory_order_relaxed);
    _handshake_version = 0;
    _outgoing_ece.reset();
    _outgoing_mtu.reset();
    _input_processor.Reset();
}

int RdmaEndpoint::SetupWrite(size_t read_bulk_size, butil::IOBuf* data) {
    return _connection != nullptr ? _connection->SetupWrite(read_bulk_size, data) : 0;
}

void RdmaEndpoint::SelectQueueMode(RdmaQueueMode mode) {
    _queue_mode = mode;
    _local_info = DefaultRdmaLocalInfo(mode);
}

void RdmaEndpoint::GetLocalInfo(RdmaLocalInfo* info) const {
    if (_connection) {
        _connection->GetLocalInfo(info);
    } else {
        *info = _local_info;
        info->block_size = g_rdma_recv_block_size;
    }
}

namespace {
// AppConnect is inherited by pooled/short sockets. Completion state must be
// owned by each handshake task, never by the shared RdmaConnect instance.
struct ClientHandshakeTask {
    // Keeps the exact Socket generation alive until its completion is reported.
    SocketUniquePtr socket;
    // Invoked once after this task's handshake, with its own WriteRequest.
    void (*done)(int, void*);
    // Opaque completion argument supplied by StartConnect.
    void* data;
};
}  // namespace

void RdmaConnect::StartConnect(const Socket* socket,
                               void (*done)(int err, void* data),
                               void* data) {
    auto* rdma_transport = static_cast<RdmaTransport*>(socket->_transport.get());
    CHECK(rdma_transport->_rdma_ep != nullptr);
    SocketUniquePtr s;
    if (Socket::Address(socket->id(), &s) != 0) {
        // WriteRequest still holds the Socket. Complete the callback even on
        // failure to release the write request and its reference.
        done(EFAILEDSOCKET, data);
        return;
    }
    if (!IsRdmaAvailable()) {
        rdma_transport->_rdma_state = RdmaTransport::RDMA_OFF;
        rdma_transport->_rdma_ep->_state.store(
            RdmaEndpoint::FALLBACK_TCP, butil::memory_order_release);
        done(s->Failed() ? EFAILEDSOCKET : 0, data);
        return;
    }
    std::unique_ptr<ClientHandshakeTask> task = std::make_unique<ClientHandshakeTask>();
    task->socket = std::move(s);
    task->done = done;
    task->data = data;
    bthread_t tid;
    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    bthread_attr_set_name(&attr, "RdmaProcessHandshakeAtClient");
    int rc = bthread_start_background(
        &tid, &attr, RdmaEndpoint::ProcessHandshakeAtClient, task.get());
    if (rc != 0) {
        LOG(ERROR) << "Fail to start handshake bthread: " << berror(rc);
        done(rc, data);
    } else {
        task.release();
    }
}

void RdmaEndpoint::OnNewDataFromTcp(Socket* s) {
    if (s->CreatedByConnect()) {
        OnNewDataFromTcpAtClient(s);
    } else {
        OnNewDataFromTcpAtServer(s);
    }
}

void RdmaEndpoint::OnNewDataFromTcpAtClient(Socket* s) {
    auto* rdma_transport = static_cast<RdmaTransport*>(s->_transport.get());
    RdmaEndpoint* ep = rdma_transport->GetRdmaEp();
    CHECK(ep != nullptr);

    int progress = Socket::PROGRESS_INIT;
    while (true) {
        // Pair with release stores of FALLBACK_TCP so RDMA_OFF is visible
        // before normal TCP message processing starts.
        const State state = ep->_state.load(butil::memory_order_acquire);
        if (state == UNINIT) {
            // The connection may be closed or reset before the client starts
            // handshake. This will be handled by client handshake. Ignore here.
        } else if (state < ESTABLISHED) {  // during handshake
            ep->_read_butex->fetch_add(1, butil::memory_order_release);
            bthread::butex_wake(ep->_read_butex);
        } else if (state == FALLBACK_TCP){  // handshake finishes
            InputMessenger::OnNewMessages(s);
            return;
        } else if (state == ESTABLISHED) {
            if (!ep->HandleTcpEventAfterEstablished()) {
                return;
            }
        }
        if (!s->MoreReadEvents(&progress)) {
            break;
        }
    }
}

void RdmaEndpoint::OnNewDataFromTcpAtServer(Socket* s) {
    auto* rdma_transport = static_cast<RdmaTransport*>(s->_transport.get());
    RdmaEndpoint* ep = rdma_transport->GetRdmaEp();
    CHECK(ep != nullptr);

    int progress = Socket::PROGRESS_INIT;
    while (true) {
        if (s->Failed()) {
            return;
        }

        // Pair with the release stores of ESTABLISHED / FALLBACK_TCP.
        if (ep->_state.load(butil::memory_order_acquire) != ESTABLISHED) {
            InputMessenger::OnNewMessages(s);
            // That call may have just finished the handshake and turned RDMA
            // on. Start consuming CQ events here rather than inside the parse
            // callback: by now OnNewMessages is done with the Socket's
            // `parsing_context` / `preferred_index`, so the QP stream can take
            // them over without ever overlapping with the fd stream. This is
            // the ordering StartCqEvents() asks for.
            if (!s->Failed() &&
                ep->_state.load(butil::memory_order_acquire) == ESTABLISHED &&
                ep->StartCqEvents() < 0) {
                const int saved_errno = errno;
                PLOG(WARNING) << "Fail to start cq events on " << *s;
                ep->_state.store(FAILED, butil::memory_order_relaxed);
                s->SetFailed(saved_errno, "Fail to start cq events on %s: %s",
                             s->description().c_str(), berror(saved_errno));
            }
            return;
        }
        // RDMA carries the RPCs now, so the fd is watched for EOF only and must
        // not be parsed: `preferred_index' / `parsing_context' live on the Socket
        // and the QP stream is driving them (https://github.com/apache/brpc/issues/3479).
        if (!ep->HandleTcpEventAfterEstablished()) {
            return;
        }
        if (!s->MoreReadEvents(&progress)) {
            break;
        }
    }
}

bool RdmaEndpoint::HandleTcpEventAfterEstablished() {
    uint8_t tmp;
    ssize_t nr = read(_socket->fd(), &tmp, 1);
    if (nr == 0) {
        _socket->SetEOF();
        if (!_socket->Failed() && _connection != nullptr) {
            _connection->OnTcpEof();
        }
        return false;
    }
    if (nr > 0) {
        LOG(WARNING) << "Read unexpected data from " << *_socket;
        _socket->SetFailed(EPROTO, "Read unexpected data from %s",
                           _socket->description().c_str());
        return false;
    }

    if (errno != EAGAIN) {
        const int saved_errno = errno;
        PLOG(WARNING) << "Fail to read from " << *_socket;
        _socket->SetFailed(saved_errno, "Fail to read from %s: %s",
                           _socket->description().c_str(),
                           berror(saved_errno));
        // The socket is dead now, so do not come back for another read of it.
        return false;
    }
    return true;
}

static const int WAIT_TIMEOUT_MS = 50;

static int GetHandshakeWaitTime(Socket* socket, int64_t deadline_us,
                                timespec* duetime) {
    if (socket->Failed()) {
        errno = ECANCELED;
        return -1;
    }
    int64_t now_us = butil::gettimeofday_us();
    if (deadline_us >= 0 && now_us >= deadline_us) {
        errno = ETIMEDOUT;
        return -1;
    }
    int64_t wait_until_us = now_us + WAIT_TIMEOUT_MS * 1000L;
    if (deadline_us >= 0) {
        wait_until_us = std::min(wait_until_us, deadline_us);
    }
    *duetime = butil::microseconds_to_timespec(wait_until_us);
    return 0;
}

// Drive an EAGAIN-aware read loop to completion (exactly `len` bytes).
// `read_once(offset, remaining)` performs ONE underlying read attempt:
//   Returns > 0  : number of bytes consumed (added to running total).
//   Returns = 0  : end-of-stream (the loop fails with EEOF).
//   Returns < 0  : errno set. EAGAIN is handled here via butex_wait,
//                   any other errno bubbles up.
// `offset` is bytes already received in THIS call (initially 0). The
// callable uses it to choose the next write target (e.g. `(char*)buf
// + offset`). Callables that don't need offset (e.g. IOPortal append)
// can ignore it.
//
// Centralizes the EAGAIN/butex/EOF loop so the two ReadFromFd
// overloads below stay one-liners. Any future read source (memory-
// mapped, scatter-vector, etc.) can plug in by passing its own
// `read_once`.
template <class ReadOnce>
static int ReadFromFdLoop(Socket* socket, int64_t deadline_us,
                          butil::atomic<int>* read_butex,
                          size_t len, ReadOnce&& read_once) {
    size_t received = 0;
    while (received < len) {
        int expected_val = read_butex->load(butil::memory_order_acquire);
        timespec duetime;
        if (GetHandshakeWaitTime(socket, deadline_us, &duetime) != 0) {
            return -1;
        }
        ssize_t nr = read_once(received, len - received);
        if (nr < 0) {
            if (errno == EAGAIN) {
                if (bthread::butex_wait(read_butex, expected_val, &duetime) < 0) {
                    if (errno != EWOULDBLOCK && errno != ETIMEDOUT) {
                        return -1;
                    }
                }
            } else {
                return -1;
            }
        } else if (nr == 0) {  // Got EOF
            errno = EEOF;
            return -1;
        } else {
            received += nr;
        }
    }
    return 0;
}

int RdmaEndpoint::ReadFromFd(void* data, size_t len) {
    CHECK(data != nullptr);
    int fd = _socket->fd();
    return ReadFromFdLoop(_socket, _socket->_connect_deadline_us, _read_butex, len,
        [data, fd](size_t offset, size_t remaining) {
            return read(fd, (uint8_t*)data + offset, remaining);
        });
}

int RdmaEndpoint::ReadFromFd(butil::IOPortal* data, size_t len) {
    CHECK(data != nullptr);
    int fd = _socket->fd();
    return ReadFromFdLoop(_socket, _socket->_connect_deadline_us, _read_butex, len,
        [data, fd](size_t /*offset*/, size_t remaining) {
            return data->append_from_file_descriptor(fd, remaining);
        });
}

// Drive an EAGAIN-aware write loop to completion (exactly `len` bytes).
//
// `write_once(offset, remaining)` performs ONE underlying write attempt:
//   - returns >= 0 : number of bytes consumed (added to running total).
//   - returns < 0  : errno set. EAGAIN triggers `wait_writable(duetime)`,
//                   any other errno bubbles up.
// `offset` is bytes already written in THIS call (initially 0). The
// callable uses it to choose the next read source (e.g. `(char*)buf
// + offset`). Callables that drain a self-tracking sink (e.g.
// IOBuf::cut_into_file_descriptor) can ignore both args.
//
// `wait_writable(duetime)` is invoked on EAGAIN to park until the fd
// becomes writable again. It returns 0 on wake-up (or ETIMEDOUT),
// non-zero on hard failure.
template <class WriteOnce, class WaitWritable>
static int WriteToFdLoop(Socket* socket, int64_t deadline_us, size_t len,
                         WriteOnce&& write_once, WaitWritable&& wait_writable) {
    size_t written = 0;
    while (written < len) {
        timespec duetime;
        if (GetHandshakeWaitTime(socket, deadline_us, &duetime) != 0) {
            return -1;
        }
        ssize_t nw = write_once(written, len - written);
        if (nw >= 0) {
            written += nw;
            continue;
        }

        if (errno != EAGAIN) {
            return -1;
        }
        if (!wait_writable(&duetime)) {
            return -1;
        }
    }
    return 0;
}

int RdmaEndpoint::WriteToFd(void* data, size_t len) {
    CHECK(data != nullptr);
    Socket* s = _socket;
    int fd = s->fd();
    return WriteToFdLoop(s, s->_connect_deadline_us, len,
        [data, fd](size_t offset, size_t remaining) {
            return write(fd, (uint8_t*)data + offset, remaining);
        },
        [s, fd](const timespec* duetime) {
            return s->WaitEpollOut(fd, true, duetime, false) == 0 ||
                   errno == ETIMEDOUT;
        });
}

int RdmaEndpoint::WriteToFd(butil::IOBuf* data) {
    CHECK(data != nullptr);
    Socket* s = _socket;
    int fd = s->fd();
    return WriteToFdLoop(s, s->_connect_deadline_us, data->size(),
        [data, fd](size_t /*offset*/, size_t /*remaining*/) {
            return data->cut_into_file_descriptor(fd);
        },
        [s, fd](const timespec* duetime) {
            return s->WaitEpollOut(fd, true, duetime, false) == 0 ||
                   errno == ETIMEDOUT;
        });
}

int RdmaEndpoint::ReconnectForHandshake() {
    Socket* s = _socket;
    timespec duetime;
    if (GetHandshakeWaitTime(s, s->_connect_deadline_us, &duetime) != 0) {
        return -1;
    }
    timespec deadline = butil::microseconds_to_timespec(s->_connect_deadline_us);
    // Use Socket::Connect to preserve the configured device/local address and
    // socket options. Keep ownership of the old fd until replacement succeeds.
    butil::fd_guard new_fd(s->Connect(
        s->_connect_deadline_us >= 0 ? &deadline : nullptr,
        nullptr, nullptr, /*check_failed=*/true));
    if (new_fd < 0 ||
        GetHandshakeWaitTime(s, s->_connect_deadline_us, &duetime) != 0) {
        return -1;
    }
    return ReplaceHandshakeFd(new_fd.release());
}

int RdmaEndpoint::ReplaceHandshakeFd(int fd) {
    Socket* s = _socket;
    butil::fd_guard new_fd(fd);
    int old_fd = s->fd();
    if (s->_transport->HasOnEdgeTrigger()) {
        s->_io_event.RemoveConsumer(old_fd);
    }
    if (s->ResetFileDescriptor(new_fd) != 0) {
        // ResetFileDescriptor clears `_fd` on error. Retain the old fd so normal
        // Socket recycling closes it and balances the connection counter.
        s->_fd.store(old_fd, butil::memory_order_release);
        return -1;
    }
    // SetFailed() can race with the earlier checks or fd setup. Validate
    // after registration, before committing ownership of the new connection.
    // The handshake's Socket reference prevents recycling or health-check
    // reset while we undo the replacement.
    timespec duetime;
    if (GetHandshakeWaitTime(s, s->_connect_deadline_us, &duetime) != 0) {
        int saved_errno = errno;
        if (s->_transport->HasOnEdgeTrigger()) {
            s->_io_event.RemoveConsumer(new_fd);
        }
        s->_fd.store(old_fd, butil::memory_order_release);
        new_fd.reset(-1);
        errno = saved_errno;
        return -1;
    }
    new_fd.release();
    close(old_fd);
    return 0;
}

RdmaEndpoint::State RdmaEndpoint::AllocateClientQueue(RdmaQueueMode mode) {
    DeallocateResources();
    SelectQueueMode(mode);
    _state.store(C_ALLOC_QPCQ, butil::memory_order_relaxed);
    timespec duetime;
    if (GetHandshakeWaitTime(_socket, _socket->_connect_deadline_us, &duetime) != 0) {
        return FAILED;
    }
    if (AllocateResources() < 0) {
        PLOG_EVERY_SECOND(WARNING) << "Fail to allocate "
                                   << (mode == RdmaQueueMode::SHARED_RQ ? "shared" : "private")
                                   << " RQ on " << _socket->description();
        // Allocation may have outlasted the connect deadline. Only a live
        // handshake can try another queue or continue on the TCP stream.
        return GetHandshakeWaitTime(_socket, _socket->_connect_deadline_us, &duetime) == 0
                   ? FALLBACK_TCP : FAILED;
    }
    return C_HELLO_SEND;
}

// The client sends its first hello on TCP connection A and may open B for one retry.
//
//   Prepare the first QP on A (try a private RQ if the preferred SRQ is unavailable)
//     |-- no QP available -> FALLBACK_TCP on A
//     `-- QP ready -> send v3 hello on A
//           |-- matching reply and QP activated -> ACK=1 -> ESTABLISHED
//           |-- RETRY_V2 -> reconnect to B -> reuse or allocate a private QP
//           |                                  |-- unavailable -> FALLBACK_TCP on B
//           |                                  `-- ready -> send v2 private hello on B
//           |-- SRQ declined, private reply to SRQ, or SRQ activation failed
//           |     `-- ACK=0 on A -> allocate a private QP
//           |                         |-- unavailable -> FALLBACK_TCP on A
//           |                         `-- ready -> reconnect to B -> send v3 private hello
//           `-- other complete reply with no active QP -> ACK=0 -> FALLBACK_TCP on A
//
//   Either private hello on B
//     |-- matching reply and QP activated -> ACK=1 -> ESTABLISHED
//     |-- RETRY_V2 from the v3 hello -> FAILED (retry already used)
//     `-- complete reply with no active QP -> ACK=0 -> FALLBACK_TCP on B
//
// Both rounds share the original connect deadline. Cancellation, timeout, failed
// reconnect or a fatal I/O or framing error returns FAILED.
RdmaEndpoint::State RdmaEndpoint::NegotiateAtClient() {
    std::unique_ptr<RdmaHandshake> handshake = std::make_unique<RdmaHandshakeClientV3>(this);
    _handshake_version = handshake->ProtocolVersion();
    RdmaQueueMode first_mode = FLAGS_rdma_connect_srq && IsSrqAvailable()
        ? RdmaQueueMode::SHARED_RQ : RdmaQueueMode::PRIVATE_RQ;
    State next = AllocateClientQueue(first_mode);
    if (next == FALLBACK_TCP && first_mode == RdmaQueueMode::SHARED_RQ) {
        // No hello has been sent, so a private QP can use the original fd.
        next = AllocateClientQueue(RdmaQueueMode::PRIVATE_RQ);
    }
    if (next != C_HELLO_SEND) {
        return next;
    }

    // After the first hello, retry at most once on a fresh fd: v2/private
    // for an unrecognized version, or v3/private for an SRQ refusal.
    bool first_hello = true;
    for (;;) {
        ParsedHello remote{};
        _outgoing_ece.reset();
        _outgoing_mtu.reset();
        _state.store(C_HELLO_SEND, butil::memory_order_relaxed);
        RemoteHelloResult result;
        if (handshake->SendLocalHello() < 0) {
            result = RemoteHelloResult::ERROR;
            if (_handshake_version == 3 && (errno == EPIPE || errno == ECONNRESET)) {
                result = RemoteHelloResult::RETRY_V2;
            }
        } else {
            _state.store(C_HELLO_WAIT, butil::memory_order_relaxed);
            result = handshake->ReceiveAndParseRemoteHello(&remote);
        }
        bool shared = _queue_mode == RdmaQueueMode::SHARED_RQ;
        if (result == RemoteHelloResult::RETRY_V2 && first_hello) {
            LOG_IF(INFO, FLAGS_rdma_trace_verbose)
                << "Retry RDMA handshake with v2 on " << _socket->description();
            if (ReconnectForHandshake() != 0) {
                return FAILED;
            }
            handshake = std::make_unique<RdmaHandshakeClientV2>(this);
            _handshake_version = handshake->ProtocolVersion();
            // A private QP is still in RESET and can be reused.
            if (shared) {
                next = AllocateClientQueue(RdmaQueueMode::PRIVATE_RQ);
                if (next != C_HELLO_SEND) {
                    return next;
                }
            }
            first_hello = false;
            continue;
        }
        if (result == RemoteHelloResult::ERROR || result == RemoteHelloResult::RETRY_V2) {
            return FAILED;
        }
        if (_socket->Failed()) {
            errno = ECANCELED;
            return FAILED;
        }

        bool rdma_on = false;
        if (result == RemoteHelloResult::NEGOTIATED && shared == (remote.srq_protocol == 1)) {
            _state.store(C_BRINGUP_QP, butil::memory_order_relaxed);
            rdma_on = BringUpQp(remote, /*is_server=*/false) == 0;
            if (!rdma_on) {
                PLOG(WARNING) << "Fail to bring up QP on " << _socket->description();
            }
        }
        _state.store(C_ACK_SEND, butil::memory_order_relaxed);
        uint32_t flags_be = butil::HostToNet32(rdma_on ? HELLO_ACK_RDMA_OK : 0);
        if (WriteToFd(&flags_be, HELLO_ACK_LEN) < 0) {
            return FAILED;
        }
        if (rdma_on) {
            return ESTABLISHED;
        }
        // ACK=0 finished this exchange. The current fd can carry TCP RPCs.
        //   Private RQ       -> use TCP. The dedicated queue was already tried.
        //   SRQ + FALLBACK   -> use TCP. The peer sent invalid RDMA parameters.
        //   SRQ + DECLINED   -> retry v3 with a private RQ after a known refusal.
        //   SRQ + NEGOTIATED -> retry v3 with a private RQ. The peer returned
        //                       private RQ parameters or the local SRQ QP failed to activate.
        if (!shared || (result != RemoteHelloResult::DECLINED &&
                        result != RemoteHelloResult::NEGOTIATED)) {
            return FALLBACK_TCP;
        }

        // Allocate the private QP before reconnecting so allocation failure
        // can still fall back to TCP on the current fd.
        LOG_IF(INFO, FLAGS_rdma_trace_verbose)
            << "Retry RDMA handshake with a private RQ on " << _socket->description();
        next = AllocateClientQueue(RdmaQueueMode::PRIVATE_RQ);
        if (next != C_HELLO_SEND) {
            return next;
        }
        if (ReconnectForHandshake() != 0) {
            return FAILED;
        }
        first_hello = false;
    }
}

void* RdmaEndpoint::ProcessHandshakeAtClient(void* arg) {
    std::unique_ptr<ClientHandshakeTask> task(static_cast<ClientHandshakeTask*>(arg));
    Socket* s = task->socket.get();
    auto rdma_transport = static_cast<RdmaTransport*>(s->_transport.get());
    RdmaEndpoint* ep = rdma_transport->GetRdmaEp();
    int error = 0;
    BRPC_SCOPE_EXIT {
        // Report the error to AfterAppConnected so it can apply the connect
        // timeout policy before failing the Socket and releasing the WriteRequest.
        if (s->Failed() && error == 0) {
            error = EFAILEDSOCKET;
        }
        if (error != 0) {
            ep->_state.store(FAILED, butil::memory_order_release);
        }
        task->done(error, task->data);
    };

    if (s->Failed()) {
        return nullptr;
    }

    LOG_IF(INFO, FLAGS_rdma_trace_verbose)
        << "Start handshake on " << s->description();

    State outcome = ep->NegotiateAtClient();
    error = ep->FinishClientHandshake(outcome);
    return nullptr;
}

int RdmaEndpoint::FinishClientHandshake(State outcome) {
    if (outcome == FAILED) {
        int error = errno != 0 ? errno : ERDMA;
        PLOG(WARNING) << "Fail to complete RDMA handshake on " << _socket->description();
        return error;
    }
    // A terminal ACK commits the negotiated protocol. Scheduling before
    // publication may take us past the deadline, but cancellation still wins.
    if (_socket->Failed()) {
        return ECANCELED;
    }

    auto* rdma_transport = static_cast<RdmaTransport*>(_socket->_transport.get());
    if (outcome == ESTABLISHED) {
        rdma_transport->_rdma_state = RdmaTransport::RDMA_ON;
        _state.store(ESTABLISHED, butil::memory_order_release);
        // The handshake is over, so the QP stream may start parsing now.
        if (StartCqEvents() < 0) {
            int error = errno != 0 ? errno : ERDMA;
            PLOG(WARNING) << "Fail to start cq events on " << _socket->description();
            return error;
        }
        LOG_IF(INFO, FLAGS_rdma_trace_verbose)
            << "Client handshake ends (use rdma v" << _handshake_version
            << ") on " << _socket->description();
    } else {
        DeallocateResources();
        rdma_transport->_rdma_state = RdmaTransport::RDMA_OFF;
        _state.store(FALLBACK_TCP, butil::memory_order_release);
        LOG_IF(INFO, FLAGS_rdma_trace_verbose)
            << "Client handshake ends (use tcp) on " << _socket->description();
    }
    return 0;
}

static bool ServerAcceptsSrq() {
    // Read through gflags so a concurrent /flags update is synchronized.
    std::string value;
    return GFLAGS_NAMESPACE::GetCommandLineOption("rdma_accept_srq", &value) &&
           value == "true" && IsSrqAvailable();
}

// Server-side handshake entry: the state machine.
//
//   S_HELLO_WAIT  (read magic + dispatch + hs->ReceiveAndParseRemoteHello)
//     |
//     v
//   [negotiation: ApplyRemoteHello + S_ALLOC_QPCQ + S_BRINGUP_QP]
//     |
//     v
//   S_HELLO_SEND  (hs->SendLocalHello)
//     |
//     v
//   S_ACK_WAIT
//     |
//     v
//   ESTABLISHED / FALLBACK_TCP
ParseResult RdmaEndpoint::ExecuteServerHandshake(butil::IOBuf* source, Socket* s) {
    RdmaTransport* rdma_transport = static_cast<RdmaTransport*>(s->_transport.get());
    RdmaEndpoint* ep = rdma_transport->_rdma_ep;
    CHECK(ep != nullptr);

    const State state = ep->_state.load(butil::memory_order_acquire);
    if (state >= ESTABLISHED) {
        // The handshake is over (ESTABLISHED / FALLBACK_TCP / FAILED). Data
        // arriving now belongs to a real protocol, yet CutInputMessage() still
        // reaches us.
        if (state == ESTABLISHED &&
            s->parsing_stream_type() == InputMessengerProcessor::STREAM_TCP_FD) {
            // RDMA is on, so the fd is not an RPC channel any more and whatever
            // shows up on it is a protocol error. Reached even though
            // OnNewDataFromTcpAtServer() stops handing the fd to OnNewMessages()
            // once RDMA is on, because the handshake completes inside OnNewMessages():
            // that round keeps reading the fd until it goes quiet.
            if (source->empty()) {
                // Nothing to reject yet. Asking for more data keeps the pin, so
                // the rest of this round comes back here rather than reaching a
                // real protocol, and lets OnNewMessages() report EOF as usual.
                return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
            }
            LOG(WARNING) << "Unexpected " << source->size() << " bytes on the tcp "
                            "fd of an RDMA connection, drop connection: "
                         << s->description();
            ep->_state.store(FAILED, butil::memory_order_relaxed);
            return MakeParseError(PARSE_ERROR_ABSOLUTELY_WRONG);
        }
        // Anything else, for the real protocol to parse: the stream carried by
        // the QP, or an fd that stayed a normal RPC stream because the handshake
        // fell back or failed.
        return MakeParseError(PARSE_ERROR_TRY_OTHERS);
    }

    if (s->parsing_context() == nullptr) {
        // Phase 1: read the client hello, negotiate, reply server hello.
        if (source->size() < HELLO_MAGIC_LEN) {
            return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
        }
        uint8_t magic[HELLO_MAGIC_LEN];
        CHECK_EQ(source->copy_to(magic, HELLO_MAGIC_LEN), HELLO_MAGIC_LEN);

        // Pick the version-specific server handshake from the peeked magic (the
        // magic is NOT consumed. ReceiveAndParseRemoteHello() reads it again
        // from `source`).
        std::unique_ptr<RdmaHandshake> hs = CreateServerHandshakeByMagic(ep, source, magic);
        if (hs == nullptr) {
            return MakeParseError(PARSE_ERROR_TRY_OTHERS);
        }
        ep->_handshake_version = hs->ProtocolVersion();
        ep->_state.store(S_HELLO_WAIT, butil::memory_order_relaxed);

        ParsedHello remote{};
        const RemoteHelloResult r = hs->ReceiveAndParseRemoteHello(&remote);
        if (r == RemoteHelloResult::NEED_MORE) {
            return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
        }
        if (r == RemoteHelloResult::ERROR) {
            ep->_state.store(FAILED, butil::memory_order_relaxed);
            return MakeParseError(PARSE_ERROR_ABSOLUTELY_WRONG);
        }

        // Negotiate + allocate resources.
        bool shared = remote.srq_protocol == 1;
        bool negotiated = r == RemoteHelloResult::NEGOTIATED && (!shared || ServerAcceptsSrq());
        if (negotiated) {
            // The validated client hello identifies its QP and flow-control
            // protocol. v2 always translates to a private RQ.
            ep->SelectQueueMode(shared ? RdmaQueueMode::SHARED_RQ : RdmaQueueMode::PRIVATE_RQ);
            ep->_state.store(S_ALLOC_QPCQ, butil::memory_order_relaxed);
            if (ep->AllocateResources() < 0) {
                PLOG_EVERY_SECOND(WARNING) << "Fail to allocate requested RDMA resources on "
                                           << s->description();
                negotiated = false;
            } else {
                ep->_state.store(S_BRINGUP_QP, butil::memory_order_relaxed);
                if (ep->BringUpQp(remote, /*is_server=*/true) < 0) {
                    LOG_EVERY_SECOND(WARNING) << "Fail to bring up requested RDMA QP on "
                                              << s->description();
                    negotiated = false;
                }
            }
        }
        if (!negotiated) {
            rdma_transport->_rdma_state = RdmaTransport::RDMA_OFF;
        }

        // Reply with a usable hello when _rdma_state != RDMA_OFF, or a hello
        // that disables RDMA negotiation otherwise.
        ep->_state.store(S_HELLO_SEND, butil::memory_order_relaxed);
        if (hs->SendLocalHello() < 0) {
            PLOG(WARNING) << "Fail to send server hello to " << s->description();
            ep->_state.store(FAILED, butil::memory_order_relaxed);
            return MakeParseError(PARSE_ERROR_ABSOLUTELY_WRONG);
        }

        // Enter the wait-ACK phase. Whether negotiation succeeded is already
        // recorded in rdma_transport->_rdma_state (RDMA_OFF iff negotiation
        // failed), so the context itself needs no extra flag.
        s->reset_parsing_context(ServerHandshakeContext::Create());
        ep->_state.store(S_ACK_WAIT, butil::memory_order_relaxed);
        return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
    }

    // Phase 2: drain the 4B ACK and finalize.
    if (source->size() < HELLO_ACK_LEN) {
        return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
    }

    uint32_t flags_be = 0;
    CHECK_EQ(source->cutn(&flags_be, HELLO_ACK_LEN), HELLO_ACK_LEN);
    uint32_t flags = butil::NetToHost32(flags_be);
    bool client_ack_ok = (flags & HELLO_ACK_RDMA_OK) != 0;
    if (!client_ack_ok) {
        ep->DeallocateResources();
        LOG_IF(INFO, FLAGS_rdma_trace_verbose)
            << "Server handshake ends (use tcp) on " << s->description();
        rdma_transport->_rdma_state = RdmaTransport::RDMA_OFF;
        ep->_state.store(FALLBACK_TCP, butil::memory_order_release);
        s->reset_parsing_context(nullptr);
        return MakeParseError(PARSE_ERROR_TRY_OTHERS);
    }

    if (rdma_transport->_rdma_state == RdmaTransport::RDMA_OFF) {
        LOG(WARNING) << "Client wants RDMA in ACK but server fell back: "
                     << s->description();
        ep->_state.store(FAILED, butil::memory_order_relaxed);
        s->reset_parsing_context(nullptr);
        return MakeParseError(PARSE_ERROR_ABSOLUTELY_WRONG);
    }

    if (!source->empty()) {
        // RDMA is on, so the TCP fd is no longer an RPC channel. Anything
        // trailing the ACK on it can only be a protocol error. This catches what
        // arrived in the same read as the ACK.
        LOG(WARNING) << "Unexpected " << source->size() << " bytes after the "
                        "handshake ACK of an RDMA connection, drop connection: "
                     << s->description();
        ep->_state.store(FAILED, butil::memory_order_relaxed);
        s->reset_parsing_context(nullptr);
        return MakeParseError(PARSE_ERROR_ABSOLUTELY_WRONG);
    }

    LOG_IF(INFO, FLAGS_rdma_trace_verbose)
        << "Server handshake ends (use rdma v" << ep->_handshake_version
        << ") on " << s->description();
    rdma_transport->_rdma_state = RdmaTransport::RDMA_ON;
    ep->_state.store(ESTABLISHED, butil::memory_order_release);
    s->reset_parsing_context(nullptr);

    // Two things are deliberately not done here.
    //
    // The CQ events are not started: this runs inside CutInputMessage, which
    // keeps touching `preferred_index` / `parsing_context` after we return,
    // and PollCq would race it for those. OnNewDataFromTcpAtServer() starts
    // them once that is over.
    //
    // TRY_OTHERS is not returned: it would hand `preferred_index` to the real
    // protocol, and the remaining reads of this OnNewMessages() round would
    // parse the fd as an RPC stream although RDMA has just taken over. Asking
    // for more data keeps this handler pinned, so those reads come back to the
    // guard at the top of this function and are rejected there.
    return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
}

bool RdmaEndpoint::IsWritable() const {
    return _connection && _connection->IsWritable();
}

ssize_t RdmaEndpoint::CutFromIOBufList(butil::IOBuf** data, size_t count) {
    if (!_connection) {
        errno = g_skip_rdma_init ? EAGAIN : ENOTCONN;
        return -1;
    }
    return _connection->Send(data, count);
}

int RdmaEndpoint::AllocateResources() {
    CHECK(!_connection);
    if (BAIDU_UNLIKELY(g_fail_resource_alloc_for_test.load(butil::memory_order_relaxed))) {
        errno = EINVAL;
        return -1;
    }
    if (BAIDU_UNLIKELY(g_skip_rdma_init)) {
        return 0;
    }
    _connection = CreateRdmaConnection(
        _socket, _queue_mode, _socket->_io_event.bthread_tag());
    return _connection ? 0 : -1;
}

void RdmaEndpoint::DeallocateResources() {
    // Detach before Close can release references or schedule late callbacks.
    std::shared_ptr<RdmaConnection> connection = std::move(_connection);
    if (connection) {
        connection->Detach();
    }
}

int RdmaEndpoint::StartCqEvents() {
    if (InputMessengerProcessor::STREAM_NONE != _socket->parsing_stream_type()) {
        LOG(WARNING) << "StartCqEvents() called while " << *_socket << " is parsing";
        errno = ERDMA;
        return -1;
    }

    if (!_connection) {
        if (g_skip_rdma_init) {
            return 0;
        }
        errno = ENOTCONN;
        return -1;
    }
    return _connection->EnableReceive();
}

int RdmaEndpoint::BringUpQp(const ParsedHello& remote, bool is_server) {
    // MTU negotiation (server side): compute the minimum MTU and store it
    // so FillLocalRdmaHello can advertise the negotiated value in the server
    // hello reply. This is done before the `g_skip_rdma_init` early return so
    // that UT (which skips real QP bring-up) still sets `_outgoing_mtu`.
    if (is_server && remote.path_mtu.has_value()) {
        uint32_t local_mtu = GetRdmaActiveMtu();
        _outgoing_mtu = std::min(local_mtu, *remote.path_mtu);
    }

    if (BAIDU_UNLIKELY(g_skip_rdma_init)) {
        if (_queue_mode == RdmaQueueMode::SHARED_RQ && g_fail_srq_bringup_for_test) {
            errno = ERDMA;
            return -1;
        }
        return 0;
    }
    return _connection->Activate(remote, is_server, &_outgoing_ece);
}

bool RdmaEndpoint::OwnsConnection(const RdmaConnection* connection) const {
    // Delivery retains the owning Socket. Recycling and health-check Reset
    // wait for that reference, while handshake fallback detaches before CQ
    // delivery is enabled. Thus `_connection` cannot be detached concurrently.
    return connection && _connection.get() == connection;
}

int RdmaEndpoint::Deliver(RdmaConnection* source, butil::IOBuf* data,
                          ssize_t bytes, InputMessageClosure* last_msg) {
    if (!OwnsConnection(source)) {
        errno = ENOTCONN;
        return -1;
    }
    _input_processor.read_buf().append(data->movable());
    const int64_t received_us = butil::cpuwide_time_us();
    const int64_t base_realtime = butil::gettimeofday_us() - received_us;
    return _input_processor.ProcessNewMessage(
        bytes, false, received_us, base_realtime, last_msg);
}

int RdmaEndpoint::Deliver(RdmaConnection* source, ReadInputBatch* batch,
                          InputMessageClosure* last_msg) {
    if (!OwnsConnection(source)) {
        errno = ENOTCONN;
        return -1;
    }
    int64_t received_us = butil::cpuwide_time_us();
    int64_t base_realtime = butil::gettimeofday_us() - received_us;
    auto transport = static_cast<RdmaTransport*>(_socket->_transport.get());
    return transport->ProcessRdmaMessages(_input_processor, received_us, base_realtime,
                                          batch, last_msg);
}

std::string RdmaEndpoint::GetStateStr() const {
    switch (_state.load(butil::memory_order_relaxed)) {
    case UNINIT: return "UNINIT";
    case C_ALLOC_QPCQ: return "C_ALLOC_QPCQ";
    case C_HELLO_SEND: return "C_HELLO_SEND";
    case C_HELLO_WAIT: return "C_HELLO_WAIT";
    case C_BRINGUP_QP: return "C_BRINGUP_QP";
    case C_ACK_SEND: return "C_ACK_SEND";
    case S_HELLO_WAIT: return "S_HELLO_WAIT";
    case S_ALLOC_QPCQ: return "S_ALLOC_QPCQ";
    case S_BRINGUP_QP: return "S_BRINGUP_QP";
    case S_HELLO_SEND: return "S_HELLO_SEND";
    case S_ACK_WAIT: return "S_ACK_WAIT";
    case ESTABLISHED: return "ESTABLISHED";
    case FALLBACK_TCP: return "FALLBACK_TCP";
    case FAILED: return "FAILED";
    default: return "UNKNOWN";
    }
}

void RdmaEndpoint::DebugInfo(std::ostream& os, butil::StringPiece connector) const {
    os << "rdma_state=ON"
       << connector << "handshake_state=" << GetStateStr()
       << connector << "handshake_version=" << _handshake_version
       << connector << "rdma_read_buf=" << _input_processor.read_buf().size();
    if (_connection != nullptr) {
        os << connector;
        _connection->Debug(os, connector);
    }
}

int RdmaEndpoint::GlobalInitialize() {
    if (FLAGS_rdma_read_min_size == 0) {
        LOG(ERROR) << "rdma_read_min_size must be positive";
        errno = EINVAL;
        return -1;
    }
    g_rdma_recv_block_size = GetRdmaBlockSize() - IOBUF_BLOCK_HEADER_LEN;
    if (g_rdma_recv_block_size <= 0) {
        LOG(ERROR) << "rdma_recv_block_type incorrect "
                   << "(valid value: default/large/huge)";
        errno = EINVAL;
        return -1;
    }
    return RqConnection::GlobalInitialize();
}

void RdmaEndpoint::GlobalRelease() {
    StopAllSrqWorkers();
    RqConnection::GlobalRelease();
}

int RdmaEndpoint::PollingModeInitialize(bthread_tag_t tag,
                                        std::function<void()> callback,
                                        std::function<void()> init_fn,
                                        std::function<void()> release_fn) {
    return RqConnection::PollingModeInitialize(tag, std::move(callback),
                                               std::move(init_fn),
                                               std::move(release_fn));
}

void RdmaEndpoint::PollingModeRelease(bthread_tag_t tag) {
    RqConnection::PollingModeRelease(tag);
}

}  // namespace rdma
}  // namespace brpc
#endif  // BRPC_WITH_RDMA
