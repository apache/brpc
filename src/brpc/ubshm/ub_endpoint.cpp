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

#if BRPC_WITH_UBRING

#include <algorithm>
#include <errno.h>
#include <cstdlib>
#include <new>

#include "brpc/errno.pb.h"
#include "brpc/event_dispatcher.h"
#include "brpc/input_messenger.h"
#include "brpc/socket.h"
#include "brpc/ubshm/common/common.h"
#include "brpc/ubshm/shm/shm_def.h"
#include "brpc/ubshm/ub_endpoint.h"
#include "brpc/ubshm/ub_helper.h"
#include "brpc/ubshm/ubr_trx.h"
#include "brpc/ubshm_transport.h"
#include "bthread/bthread.h"
#include "bthread/butex.h"
#include "butil/scoped_lock.h"
#include "butil/logging.h" // CHECK, LOG
#include <gflags/gflags.h>

DECLARE_int32(task_group_ntags);

namespace brpc {
DECLARE_bool(log_connection_close);
namespace ubring {

extern bool g_skip_ub_init;
DEFINE_int32(ub_poller_num, 1, "Poller number in ub polling mode.");
DEFINE_bool(ub_poller_yield, false, "Yield thread in UBRing polling mode.");
DEFINE_bool(ub_edisp_unsched, false, "Disable event dispatcher schedule");
DEFINE_bool(ub_disable_bthread, false, "Disable bthread in UBRing polling mode.");

static const size_t IOBUF_IOV_MAX = 256;

bool BuildServerShmName(const char* peer_name,
                        char (&shm_name)[SHM_MAX_NAME_BUFF_LEN]) {
    const int result = snprintf(shm_name, SHM_MAX_NAME_BUFF_LEN, "%s_%s",
                                peer_name, SERVER_SHM_NAME_SUFFIX);
    if (UNLIKELY(result < 0 || result >= SHM_MAX_NAME_BUFF_LEN)) {
        LOG(WARNING) << "Build server shared memory name failed, ret=" << result;
        return false;
    }
    return true;
}

UBShmEndpoint::UBShmEndpoint(Socket* s)
    : _socket(s), _socket_id(s ? s->id() : INVALID_SOCKET_ID),
      _ub_ring(nullptr), _poller_sid(INVALID_SOCKET_ID) {
}

UBShmEndpoint::~UBShmEndpoint() {
    Reset();
}

void UBShmEndpoint::Reset() {
    _receive_events_started.store(false, butil::memory_order_release);
    DeallocateResources();
    _negotiated_data_format = UBR_DATA_FORMAT_NONE;
}

bool UBShmEndpoint::CommitUpgrade() {
    if (!g_skip_ub_init && !_ub_ring.load()->CommitHandshake()) {
        errno = ECONNRESET;
        return false;
    }
    return true;
}

// _ring_ref and _ring_closed implement one protocol that keeps DeallocateResources()
// from closing the ring while a poller or a sender is using it:
//   user:   _ring_ref++ (seq_cst), then check _ring_closed (seq_cst)
//   owner:  _ring_closed = true (seq_cst), then read _ring_ref (seq_cst)
// Both sides access the two variables with sequential consistency, so either
// the teardown sees the counter of a new user, or the user sees the closed
// flag. Mixing in a weaker order would let a user return a ring that the
// teardown already destroyed.
bool UBShmEndpoint::AcquireRing(UBRing** ring) {
    _ring_ref.fetch_add(1, butil::memory_order_seq_cst);
    if (_ring_closed.load(butil::memory_order_seq_cst)) {
        ReleaseRing();
        return false;
    }
    *ring = _ub_ring.load(butil::memory_order_seq_cst);
    if (BAIDU_UNLIKELY(*ring == nullptr)) {
        ReleaseRing();
        return false;
    }
    return true;
}

void UBShmEndpoint::ReleaseRing() {
    // This is deliberately the only access: once the counter reads zero the
    // endpoint may close the ring and destroy itself, so a wake-up epilogue
    // here would touch freed memory.
    _ring_ref.fetch_sub(1, butil::memory_order_seq_cst);
}

static inline bool IsRingWritable(UBRing* ring) {
    return ring->IsUbrTrxWriteable(EPOLLET) == 0;
}

bool UBShmEndpoint::IsWritable() {
    if (BAIDU_UNLIKELY(g_skip_ub_init)) {
        // Just for UT
        return false;
    }
    UBRing* ring = nullptr;
    if (!AcquireRing(&ring)) {
        return false;
    }
    const bool writable = IsRingWritable(ring);
    ReleaseRing();
    return writable;
}

ssize_t UBShmEndpoint::CutFromIOBufList(butil::IOBuf** from, size_t ndata) {
    if (BAIDU_UNLIKELY(g_skip_ub_init)) {
        // Just for UT
        errno = EAGAIN;
        return -1;
    }
    if (BAIDU_UNLIKELY(ndata == 0)) {
        return 0;
    }
    struct iovec vec[IOBUF_IOV_MAX];
    size_t nvec = 0;
    for (size_t i = 0; i < ndata; ++i) {
        const butil::IOBuf* p = from[i];
        const size_t nref = p->backing_block_num();
        for (size_t j = 0; j < nref && nvec < IOBUF_IOV_MAX; ++j, ++nvec) {
            butil::StringPiece sp = p->backing_block(j);
            vec[nvec].iov_base = const_cast<char*>(sp.data());
            vec[nvec].iov_len = sp.size();
        }
    }

    UBRing* ring = nullptr;
    if (BAIDU_UNLIKELY(!AcquireRing(&ring))) {
        // The endpoint is being released.
        errno = EPIPE;
        return -1;
    }
    ssize_t nw = 0;
    errno = 0;
    nw = ring->UbrTrxWritev(vec, nvec);
    ReleaseRing();
    if (UNLIKELY(nw == -1)) {
        if (errno == EMSGSIZE) {
            LOG(ERROR) << "Non-blocking send msg failed, message is larger than ubring capacity.";
        } else {
            LOG(ERROR) << "Non-blocking send msg in failed, connection has been closed.";
            errno = EPIPE;
        }
    } else if (UNLIKELY(nw == UBRING_RETRY)) {
        errno = EAGAIN;
        nw = -1;
    }
    if (nw <= 0) {
        return nw;
    }
    size_t npop_all = nw;
    for (size_t i = 0; i < ndata; ++i) {
        npop_all -= from[i]->pop_front(npop_all);
        if (npop_all == 0) {
            break;
        }
    }
    return nw;
}

std::vector<UBShmEndpoint::Poller>& UBShmEndpoint::SocketPollers() {
    return _poller_groups[_socket->_io_event.bthread_tag()].pollers;
}

int UBShmEndpoint::AllocateClientResources(ubring::SHM* local_trx_shm, const char* shm_name) {
    if (BAIDU_UNLIKELY(g_skip_ub_init)) {
        // For UT
        return 0;
    }

    if (!InitPollingModeWithTag(_socket->_io_event.bthread_tag())) {
        return -1;
    }
    CHECK(_ub_ring.load(butil::memory_order_relaxed) == nullptr);
    // TODO: Pooling management
    std::unique_ptr<UBRing> ring(new UBRing(_socket_id, _socket->fd_version()));

    SocketOptions options;
    options.keytable_pool = _socket->_keytable_pool;
    SocketId poller_sid = INVALID_SOCKET_ID;
    if (Socket::Create(options, &poller_sid) < 0) {
        PLOG(WARNING) << "Fail to create socket for UBRing poller";
        return -1;
    }
    auto& pollers = SocketPollers();
    if (BAIDU_UNLIKELY(pollers.empty())) {
        LOG(ERROR) << "No UBRing poller for bthread_tag="
                   << _socket->_io_event.bthread_tag();
        ReleasePollerSocket(poller_sid);
        return -1;
    }
    int ret = ring->UbrAllocateLocalShm(local_trx_shm, shm_name);
    if (ret != 0) {
        ReleasePollerSocket(poller_sid);
        return ret;
    }
    BAIDU_SCOPED_LOCK(_poller_mutex);
    _poller.store(&pollers[butil::fmix32(poller_sid) % pollers.size()],
                  butil::memory_order_seq_cst);
    _poller_sid.store(poller_sid, butil::memory_order_seq_cst);
    _ring_closed.store(false, butil::memory_order_seq_cst);
    _ub_ring.store(ring.release(), butil::memory_order_seq_cst);
    return 0;
}

int UBShmEndpoint::AllocateServerResources(ubring::SHM* remote_trx_shm,
                                           ubring::SHM* local_trx_shm,
                                           UbrDataFormat format) {
    if (BAIDU_UNLIKELY(g_skip_ub_init)) {
        // For UT
        return 0;
    }

    if (!InitPollingModeWithTag(_socket->_io_event.bthread_tag())) {
        return -1;
    }
    CHECK(_ub_ring.load(butil::memory_order_relaxed) == nullptr);
    // TODO: Pooling management
    std::unique_ptr<UBRing> ring(new UBRing(_socket_id, _socket->fd_version()));

    SocketOptions options;
    options.keytable_pool = _socket->_keytable_pool;
    SocketId poller_sid = INVALID_SOCKET_ID;
    if (Socket::Create(options, &poller_sid) < 0) {
        PLOG(WARNING) << "Fail to create socket for UBRing poller";
        return -1;
    }
    auto& pollers = SocketPollers();
    if (BAIDU_UNLIKELY(pollers.empty())) {
        LOG(ERROR) << "No UBRing poller for bthread_tag="
                   << _socket->_io_event.bthread_tag();
        ReleasePollerSocket(poller_sid);
        return -1;
    }
    int ret = ring->UbrAllocateServerShm(
        remote_trx_shm, local_trx_shm, format);
    if (ret != 0) {
        ReleasePollerSocket(poller_sid);
        return ret;
    }
    BAIDU_SCOPED_LOCK(_poller_mutex);
    _poller.store(&pollers[butil::fmix32(poller_sid) % pollers.size()],
                  butil::memory_order_seq_cst);
    _poller_sid.store(poller_sid, butil::memory_order_seq_cst);
    _ring_closed.store(false, butil::memory_order_seq_cst);
    _ub_ring.store(ring.release(), butil::memory_order_seq_cst);
    return ret;
}

void UBShmEndpoint::StartReceiveEvents() {
    if (g_skip_ub_init || _ub_ring == nullptr ||
        _poller_sid == INVALID_SOCKET_ID ||
        _receive_events_started.load(butil::memory_order_acquire)) {
        return;
    }
    // The last TCP parse pins the handshake handler on NOT_ENOUGH_DATA.
    // Release that preference before the first shared-memory RPC is parsed.
    _socket->set_preferred_index(-1);
    if (!_receive_events_started.exchange(true, butil::memory_order_acq_rel)) {
        // The poller is level-triggered: bytes queued before registration are
        // picked up on its first scan, without needing another peer write.
        PollerRegisterEvent(PollerSidOp::ADD, EPOLLIN);
    }
}

void UBShmEndpoint::ReleasePollerSocket(SocketId poller_sid) {
    // SetFailed() addresses the socket first: when that fails the socket is
    // already failed or recycled and only has to be dereferenced.
    Socket::SetFailed(poller_sid);
}

void UBShmEndpoint::DeallocateResources() {
    UBRing* ring = nullptr;
    SocketId poller_sid = INVALID_SOCKET_ID;
    {
        // Holding _poller_mutex orders the REMOVE below after every ADD/MOD
        // that a sender enqueued, and orders it before the registration is
        // cleared, so a sender that captured this registration can no longer
        // enqueue an op for it.
        BAIDU_SCOPED_LOCK(_poller_mutex);
        // Stop handing the ring out first (see the protocol above
        // AcquireRing()), so that no new user can start.
        _ring_closed.store(true, butil::memory_order_seq_cst);
        ring = _ub_ring.exchange(nullptr, butil::memory_order_seq_cst);
        if (ring == nullptr) {
            return;
        }
        // Remove the socket id from the poller set so that the poller stops
        // polling this endpoint as well.
        EnqueuePollerOp(PollerSidOp::REMOVE, EPOLLET);
        poller_sid = _poller_sid.exchange(INVALID_SOCKET_ID,
                                          butil::memory_order_seq_cst);
        _poller.store(nullptr, butil::memory_order_seq_cst);
    }
    if (INVALID_SOCKET_ID != poller_sid) {
        SocketUniquePtr s;
        if (Socket::Address(poller_sid, &s) == 0) {
            s->_fd = -1;
            s->SetFailed();
        }
    }
    // A poller or a sender may be inside the ring right now: closing the trx
    // invalidates the shared memory it reads, so wait for it to leave. Such a
    // user never releases the endpoint by itself (the poller keeps the owning
    // Socket referenced and the other users do not touch it), so the wait
    // ends.
    // The counter is polled instead of being waited on with a butex: the last
    // ReleaseRing() must be a single atomic op, so that nothing touches this
    // endpoint after the counter reached zero and the ring is closed. Sleep
    // briefly at first to keep the teardown responsive, then back off so that
    // a long wait (e.g. a handshake that is mapping the shared memory) does not
    // wake up this thread all the time.
    int sleep_us = 10;
    while (_ring_ref.load(butil::memory_order_seq_cst) != 0) {
        bthread_usleep(sleep_us);
        if (sleep_us < 1000) {
            sleep_us *= 2;
        }
    }
    if (_negotiated_data_format == UBR_DATA_FORMAT_NONE) {
        ring->UbrTrxAbort();
    } else {
        ring->UbrTrxClose();
    }
    delete ring;
}

void UBShmEndpoint::PollIn(UBShmEndpoint* ep, Socket* s, UBRing* ring,
                           uint32_t ep_event) {
    if (!ep->_receive_events_started.load(butil::memory_order_acquire)) {
        return;
    }
    InputMessageClosure last_msg;
    while (true) {
        // A busy peer may keep the ring readable for a long time and this loop
        // drains it until it is empty. Leave as soon as the endpoint is being
        // released, otherwise the teardown would wait for the peer to stop
        // sending.
        if (BAIDU_UNLIKELY(ep->_ring_closed.load(butil::memory_order_seq_cst))) {
            return;
        }
        int ret = ring->IsUbrTrxReadable(ep_event);
        if (ret < 0) {
            return;
        }

        InputMessengerProcessor& processor = s->fd_input_processor();
        bool read_eof = false;
        while (!read_eof) {
            if (BAIDU_UNLIKELY(
                    ep->_ring_closed.load(butil::memory_order_seq_cst))) {
                return;
            }
            const int64_t received_us = butil::cpuwide_time_us();
            const int64_t base_realtime = butil::gettimeofday_us() - received_us;

            const ssize_t nr = processor.read_buf().append_from_reader(
                ring, processor.OnceReadSize());
            if (nr <= 0) {
                if (0 == nr) {
                    // Set `read_eof' flag and proceed to feed EOF into `Protocol'
                    // (implied by an empty processor.read_buf()), which may produce
                    // a new `InputMessageBase' under some protocols such as HTTP
                    LOG_IF(WARNING, FLAGS_log_connection_close) << *s << " was closed by remote side";
                    read_eof = true;
                } else if (errno != EAGAIN) {
                    if (errno == EINTR) {
                        continue;
                    }
                    const int saved_errno = errno;
                    PLOG(WARNING) << "Fail to read from " << *s;
                    s->SetFailed(saved_errno, "Fail to read from %s: %s",
                                 s->description().c_str(), berror(saved_errno));
                    return;
                } else {
                    return;
                }
            }

            if (processor.ProcessNewMessage(nr, read_eof, received_us,
                                            base_realtime, &last_msg) < 0) {
                return;
            }
        }

        if (read_eof) {
            s->SetEOF();
        }
    }
}

void UBShmEndpoint::PollOut(Socket* s, UBRing* ring) {
    if (IsRingWritable(ring)) {
        s->WakeAsEpollOut();
    }
}

void UBShmEndpoint::Poll(const PollerSidOp& op) {
    SocketUniquePtr owner;
    if (Socket::Address(op.owner_sid, &owner) < 0) {
        return;
    }
    UBShmEndpoint* ep = UBShmTransport::Get(owner.get())->_ub_ep;
    if (ep == nullptr || ep->_poller_sid != op.sid) {
        return;
    }
    UBRing* ring = nullptr;
    if (!ep->AcquireRing(&ring)) {
        return;
    }
    BRPC_SCOPE_EXIT { ep->ReleaseRing(); };
    if (ep->_poller_sid != op.sid) {
        return;
    }
#ifdef UNIT_TEST
    if (auto hook = PollerHookForTest().load()) {
        hook(ep);
    }
#endif
    if (op.event & EPOLLIN) {
        PollIn(ep, owner.get(), ring, op.event);
    }
    if (op.event & EPOLLOUT) {
        PollOut(owner.get(), ring);
    }
}

int UBShmEndpoint::GlobalInitialize() {
    if (FLAGS_ub_poller_num <= 0) {
        LOG(ERROR) << "ub_poller_num must be positive";
        errno = EINVAL;
        return -1;
    }
    _poller_groups = std::vector<PollerGroup>(FLAGS_task_group_ntags);
    // Stop polling before the static poller storage is destroyed.
    static const int registered = std::atexit(GlobalRelease);
    return registered == 0 ? 0 : -1;
}

void UBShmEndpoint::GlobalRelease() {
    for (size_t i = 0; i < _poller_groups.size(); ++i) {
        PollingModeRelease(i);
    }
}

UBShmEndpoint::PollerGroup::PollerGroup()
    : pollers(FLAGS_ub_poller_num),
      startup_result(bthread::butex_create_checked<butil::atomic<int>>()) {
    CHECK(startup_result != nullptr);
}

UBShmEndpoint::PollerGroup::~PollerGroup() {
    bthread::butex_destroy(startup_result);
}

std::vector<UBShmEndpoint::PollerGroup> UBShmEndpoint::_poller_groups;

#if defined(UNIT_TEST)
decltype(&bthread_start_background) StartPollingThread = bthread_start_background;
#endif

void UBShmEndpoint::PollerGroup::Stop(std::unique_lock<bthread::Mutex>& lock,
                                      bool join) {
    const bool was_running = running.exchange(false, butil::memory_order_relaxed);
    if (!join) {
        if (was_running && stop_state == NOT_STOPPING) {
            stop_state = STOP_REQUESTED;
        }
        return;
    }
    if (stop_state == JOINING) {
        stopped.wait(lock, [this] { return stop_state != JOINING; });
        return;
    }
    stop_state = JOINING;
    lock.unlock();
    for (const auto& poller : pollers) {
        if (poller.tid != INVALID_BTHREAD) {
            bthread_join(poller.tid, nullptr);
        }
    }
    lock.lock();
    for (auto& poller : pollers) {
        poller.tid = INVALID_BTHREAD;
    }
    stop_state = NOT_STOPPING;
    stopped.notify_all();
}

int UBShmEndpoint::PollingModeInitialize(bthread_tag_t tag,
                                        std::function<void()> callback,
                                        std::function<void()> init_fn,
                                        std::function<void()> release_fn) {
    if (tag < 0 || static_cast<size_t>(tag) >= _poller_groups.size()) {
        errno = EINVAL;
        return -1;
    }
    auto& group = _poller_groups[tag];
    auto& pollers = group.pollers;
    auto& running = group.running;
    std::unique_lock<bthread::Mutex> lock(group.mutex);
    if (group.stop_state != PollerGroup::NOT_STOPPING) {
        errno = EBUSY;
        return -1;
    }
    if (running.load(butil::memory_order_relaxed)) {
        return 0;
    }
    running.store(true, butil::memory_order_relaxed);
    group.startup_result->store(PollerGroup::PENDING,
                                butil::memory_order_relaxed);
    struct FnArgs {
        Poller* poller;
        PollerGroup* group;
    };
    auto fn = [](void* p) -> void* {
        std::unique_ptr<FnArgs> args(static_cast<FnArgs*>(p));
        auto poller = args->poller;
        auto* startup_result = args->group->startup_result;
        int result;
        while ((result = startup_result->load(butil::memory_order_acquire)) ==
               PollerGroup::PENDING) {
            bthread::butex_wait(startup_result, PollerGroup::PENDING, nullptr);
        }
        if (result == PollerGroup::ABORTED) {
            return nullptr;
        }
        auto* running = &args->group->running;
        std::unordered_set<PollerSidOp, PollerSidOpHash, PollerSidOpEqual> cq_sids;
        PollerSidOp op;

        if (poller->init_fn) {
            poller->init_fn();
        }
        while (running->load(butil::memory_order_relaxed)) {
            while (poller->op_queue.Dequeue(op)) {
                if (op.type == PollerSidOp::ADD) {
                    cq_sids.emplace(op);
                } else if (op.type == PollerSidOp::REMOVE) {
                    cq_sids.erase(op);

                } else if (op.type == PollerSidOp::MOD) {
                    cq_sids.erase(op);
                    cq_sids.emplace(op);
                }
            }
            for (auto cq : cq_sids) {
                Poll(cq);
            }
            if (poller->callback) {
                poller->callback();
            }
            if (FLAGS_ub_poller_yield) {
                bthread_yield();
            }
        }

        if (poller->release_fn) {
            poller->release_fn();
        }

        return nullptr;
    };
    for (size_t i = 0; i < pollers.size(); ++i) {
        auto* args = new (std::nothrow) FnArgs{&pollers[i], &group};
        auto attr =
            FLAGS_ub_disable_bthread ? BTHREAD_ATTR_PTHREAD : BTHREAD_ATTR_NORMAL;
        attr.tag = tag;
        bthread_attr_set_name(&attr, "UBPolling");
        pollers[i].callback = callback;
        pollers[i].init_fn = init_fn;
        pollers[i].release_fn = release_fn;
#if defined(UNIT_TEST)
        const auto start_polling_thread = StartPollingThread;
#else
        const auto start_polling_thread = bthread_start_background;
#endif
        const int rc = args == nullptr ? ENOMEM
            : start_polling_thread(&pollers[i].tid, &attr, fn, args);
        if (rc != 0) {
            pollers[i].tid = INVALID_BTHREAD;
            delete args;
            group.startup_result->store(PollerGroup::ABORTED,
                                        butil::memory_order_release);
            bthread::butex_wake_except(group.startup_result, INVALID_BTHREAD);
            group.Stop(lock, true);
            LOG(ERROR) << "Fail to start ubring polling bthread: "
                       << berror(rc);
            errno = rc;
            return -1;
        }
    }
    group.startup_result->store(PollerGroup::SUCCEEDED,
                                butil::memory_order_release);
    bthread::butex_wake_except(group.startup_result, INVALID_BTHREAD);
    return 0;
}

void UBShmEndpoint::PollingModeRelease(bthread_tag_t tag) {
    // Poller callbacks can stop another group. Only external callers join.
    const bthread_t self = bthread_self();
    bool called_from_poller = false;
    if (self != INVALID_BTHREAD) {
        for (auto& group : _poller_groups) {
            BAIDU_SCOPED_LOCK(group.mutex);
            if (std::any_of(group.pollers.begin(), group.pollers.end(),
                            [self](const Poller& poller) {
                                return poller.tid == self;
                            })) {
                called_from_poller = true;
                break;
            }
        }
    }

    auto& group = _poller_groups[tag];
    std::unique_lock<bthread::Mutex> lock(group.mutex);
    group.Stop(lock, !called_from_poller);
}


#ifdef UNIT_TEST
butil::atomic<PollerHook>& PollerHookForTest() {
    static butil::atomic<PollerHook> hook{nullptr};
    return hook;
}
#endif

void UBShmEndpoint::PollerRegisterEvent(PollerSidOp::OpType op,
                                        uint32_t events) {
    BAIDU_SCOPED_LOCK(_poller_mutex);
    // A sender may register EPOLLOUT after DeallocateResources() stopped
    // handing out the ring. Such an op must not reach the poller: it would be
    // applied after the REMOVE of the teardown and put the socket id back into
    // the poller set. The lock makes this check and the enqueue atomic with
    // respect to DeallocateResources().
    if (op != PollerSidOp::REMOVE &&
        _ring_closed.load(butil::memory_order_seq_cst)) {
        return;
    }
    EnqueuePollerOp(op, events);
}

void UBShmEndpoint::EnqueuePollerOp(PollerSidOp::OpType op, uint32_t events) {
    const SocketId sid = _poller_sid.load(butil::memory_order_seq_cst);
    if (INVALID_SOCKET_ID == sid) {
        return;
    }
    Poller* poller = _poller.load(butil::memory_order_seq_cst);
    if (poller == nullptr) {
        // The endpoint is released or not published yet.
        return;
    }
    poller->op_queue.Enqueue(PollerSidOp{sid, _socket_id, events, op});
}

}  // namespace ubring
}  // namespace brpc

#endif  // if BRPC_WITH_UBRING
