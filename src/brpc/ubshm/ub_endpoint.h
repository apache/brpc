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

#ifndef BRPC_UB_ENDPOINT_H
#define BRPC_UB_ENDPOINT_H

#if BRPC_WITH_UBRING

#include "brpc/handshake/ubshm_handshake.h"
#include "brpc/socket.h"
#include "bthread/mutex.h"
#include "bthread/condition_variable.h"
#include "brpc/ubshm/ubr_data_format.h"
#include "brpc/ubshm/shm/shm_def.h"
#include "brpc/ubshm/ub_helper.h"
#include "brpc/ubshm/ub_ring.h"
#include "butil/atomicops.h"
#include "butil/containers/mpsc_queue.h"
#include "butil/iobuf.h"
#include "butil/macros.h"
#include <functional>
#include <vector>

namespace brpc {
class Socket;
class UBShmTransport;
namespace handshake {
class UBShmServerHandshakeAdapter;
}
namespace ubring {

DECLARE_int32(ub_poller_num);
DECLARE_bool(ub_edisp_unsched);
DECLARE_bool(ub_disable_bthread);

// Builds the server-side shared-memory name derived from a peer name.
// Returns false when the result cannot fit in shm_name.
bool BuildServerShmName(const char* peer_name,
                        char (&shm_name)[SHM_MAX_NAME_BUFF_LEN]);

class BAIDU_CACHELINE_ALIGNMENT UBShmEndpoint : public SocketUser {
friend class Socket;
friend class ::brpc::UBShmTransport;
friend class ::brpc::handshake::UBShmServerHandshakeAdapter;

public:
    explicit UBShmEndpoint(Socket* s);
    ~UBShmEndpoint() override;

    // Global initialization
    // Return 0 if success, -1 if failed and errno set
    static int GlobalInitialize();

    static void GlobalRelease();

    // Reset the endpoint (for next use)
    void Reset();
    bool CommitUpgrade();
    void SetNegotiatedDataFormat(UbrDataFormat format) {
        _negotiated_data_format = format;
    }
    UbrDataFormat negotiated_data_format() const {
        return _negotiated_data_format;
    }

    // Cut data from the given IOBuf list and use UBRING to send
    // Return bytes cut if success, -1 if failed and errno set
    ssize_t CutFromIOBufList(butil::IOBuf** data, size_t ndata);

    // Whether the endpoint can send more data
    bool IsWritable();

    // Start receiving only after the TCP handshake parser has returned.
    void StartReceiveEvents();

    void PollerRegisterEpollOut(bool pollin) {
        uint32_t events = EPOLLOUT | EPOLLET;
        if (pollin) {
            PollerRegisterEvent(PollerSidOp::MOD, events | EPOLLIN);
            return;
        }
        PollerRegisterEvent(PollerSidOp::ADD, events);
    }

    void PollerUnRegisterEpollOut(bool pollin) {
        uint32_t events = EPOLLIN | EPOLLET;
        if (pollin) {
            PollerRegisterEvent(PollerSidOp::MOD, events);
            return;
        }
        PollerRegisterEvent(PollerSidOp::REMOVE);
    }

    // Initialize polling mode
    static int PollingModeInitialize(bthread_tag_t tag,
                                     std::function<void(void)> callback,
                                     std::function<void(void)> init_fn,
                                     std::function<void(void)> release_fn);

    static void PollingModeRelease(bthread_tag_t tag);

private:
    // Allocate resources
    // Return 0 if success, -1 if failed and errno set
    int AllocateClientResources(SHM* local_trx_shm, const char* shm_name);

    int AllocateServerResources(SHM* remote_trx_shm, SHM* local_trx_shm,
                                UbrDataFormat format);

    // Release resources
    void DeallocateResources();


    // Releases the synthetic poller socket of a failed allocation. Nothing was
    // registered for it, so DeallocateResources() will not do it.
    void ReleasePollerSocket(SocketId poller_sid);

    // Mark the ring in use so that it is not destroyed while it is read or
    // written. Return false when the endpoint has no usable ring, i.e. it is
    // not allocated yet or it is being released. Each successful call must be
    // paired with ReleaseRing(). DeallocateResources() waits for the users.
    bool AcquireRing(UBRing** ring);

    // Stop using the ring returned by AcquireRing().
    void ReleaseRing();
    // Poll inbound and outbound UBRing events of `ring', which belongs to `s'
    // and `ep'.
    static void PollIn(UBShmEndpoint* ep, Socket* s, UBRing* ring,
                       uint32_t ep_event);

    static void PollOut(Socket* s, UBRing* ring);


    // Not owner
    Socket* _socket;
    SocketId _socket_id;
    UbrDataFormat _negotiated_data_format{UBR_DATA_FORMAT_NONE};
    // may run concurrently with them, so it is reference counted: see
    // AcquireRing() and ReleaseRing().
    butil::atomic<UBRing*> _ub_ring{nullptr};
    // Number of threads currently using _ub_ring. DeallocateResources() waits
    // until it drops to zero; ReleaseRing() only touches this counter, so the
    // endpoint may destroy its state as soon as the counter reads zero.
    butil::atomic<int> _ring_ref{0};
    // Set while the endpoint does not hand out _ub_ring. See AcquireRing().
    butil::atomic<bool> _ring_closed{false};

    // Synthetic SocketId registered with the UBRing poller.
    butil::atomic<SocketId> _poller_sid{INVALID_SOCKET_ID};

    DISALLOW_COPY_AND_ASSIGN(UBShmEndpoint);

    struct PollerSidOp {
        enum OpType { ADD, REMOVE, MOD };
        SocketId sid;
        SocketId owner_sid;
        uint32_t event;
        OpType type;
    };

    static void Poll(const PollerSidOp& op);

    struct PollerSidOpHash {
        std::size_t operator()(const PollerSidOp& op) const { return op.sid; }
    };

    struct PollerSidOpEqual {
        bool operator()(const PollerSidOp& lhs, const PollerSidOp& rhs) const {
            return lhs.sid == rhs.sid;
        }
    };

    // Poller instance
    struct BAIDU_CACHELINE_ALIGNMENT Poller {
        bthread_t tid{INVALID_BTHREAD};
        butil::MPSCQueue<PollerSidOp, butil::ObjectPoolAllocator<PollerSidOp>> op_queue;
        // Callback used for io_uring/spdk etc
        std::function<void()> callback;
        // Init and Destroy function
        std::function<void()> init_fn;
        std::function<void()> release_fn;
    };
    std::vector<Poller>& SocketPollers();

    // Poller group
    struct BAIDU_CACHELINE_ALIGNMENT PollerGroup {
        enum StartupResult { PENDING, SUCCEEDED, ABORTED };
        PollerGroup();
        ~PollerGroup();
        bthread::Mutex mutex;
        std::vector<Poller> pollers;
        butil::atomic<bool> running{false};
        butil::atomic<int>* startup_result;
        enum StopState { NOT_STOPPING, STOP_REQUESTED, JOINING };
        StopState stop_state{NOT_STOPPING};
        bthread::ConditionVariable stopped;
        void Stop(std::unique_lock<bthread::Mutex>& lock, bool join);
    };
    static std::vector<PollerGroup> _poller_groups;

    butil::atomic<bool> _receive_events_started{false};

    // The poller serving _poller_sid. It is chosen when the ring is allocated
    // and reused by MOD/REMOVE, which must reach the same op queue as ADD:
    // bthread_self_tag() at MOD/REMOVE time may name another poller group, and
    // the stale sid would be left in the original poller set for ever.
    butil::atomic<Poller*> _poller{nullptr};

    // Serializes registering events with DeallocateResources(), which enqueues
    // the REMOVE of the registration: an ADD/MOD that was captured before the
    // release must not be enqueued after that REMOVE.
    butil::Mutex _poller_mutex;

    void PollerRegisterEvent(PollerSidOp::OpType op,
                             uint32_t events = EPOLLET);

    // Enqueues an op for the current registration. The caller holds
    // _poller_mutex.
    void EnqueuePollerOp(PollerSidOp::OpType op, uint32_t events);
};

#ifdef UNIT_TEST
typedef void (*PollerHook)(UBShmEndpoint*);

// Called by the poller after it resolved an endpoint and took a reference on
// its ring, before it polls it. A test can let the poller stop there to use the
// ring of the endpoint from another thread, e.g. to release the endpoint while
// the poller is inside it. It is an atomic pointer because the poller reads it
// while a test installs or clears it.
butil::atomic<PollerHook>& PollerHookForTest();
#endif
}  // namespace ubring
}  // namespace brpc

#else  // if BRPC_WITH_UBRING

class UBShmEndpoint { };

#endif

#endif //BRPC_UB_ENDPOINT_H
