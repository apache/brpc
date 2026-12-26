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
#include <algorithm>
#include <mutex>
#include <new>
#include <unordered_set>
#include <gflags/gflags.h>
#include "butil/debug/leak_annotations.h"
#include "butil/fd_utility.h"
#include "butil/logging.h"                   // CHECK, LOG
#include "butil/sys_byteorder.h"             // HostToNet,NetToHost
#include "butil/time.h"
#include "bthread/bthread.h"
#include "bthread/butex.h"
#include "bthread/mutex.h"
#include "brpc/errno.pb.h"
#include "brpc/input_messenger.h"
#include "brpc/socket.h"
#include "brpc/reloadable_flags.h"
#include "brpc/rdma/block_pool.h"
#include "brpc/rdma/rdma_helper.h"
#include "brpc/rdma/rdma_endpoint.h"
#include "brpc/rdma/read_session.h"
#include "brpc/rdma/rq_connection.h"
#include "brpc/rdma_transport.h"
#include "brpc/handshake/rdma_handshake_constants.h"


DECLARE_int32(task_group_ntags);

namespace brpc {

DECLARE_bool(usercode_in_pthread);

namespace rdma {
extern ibv_cq* (*IbvCreateCq)(ibv_context*, int, void*, ibv_comp_channel*, int);
extern int (*IbvDestroyCq)(ibv_cq*);
extern ibv_comp_channel* (*IbvCreateCompChannel)(ibv_context*);
extern int (*IbvDestroyCompChannel)(ibv_comp_channel*);
extern int (*IbvGetCqEvent)(ibv_comp_channel*, ibv_cq**, void**);
extern void (*IbvAckCqEvents)(ibv_cq*, unsigned int);
extern ibv_qp* (*IbvCreateQp)(ibv_pd*, ibv_qp_init_attr*);
extern int (*IbvModifyQp)(ibv_qp*, ibv_qp_attr*, ibv_qp_attr_mask);
extern int (*IbvQueryQp)(ibv_qp*, ibv_qp_attr*, ibv_qp_attr_mask, ibv_qp_init_attr*);
extern int (*IbvDestroyQp)(ibv_qp*);
extern int (*IbvQueryEce)(ibv_qp*, ibv_ece*);
extern bool g_skip_rdma_init;

DEFINE_uint32(rdma_read_min_size, 512 * 1024, "Minimum registered bulk size for RDMA READ");
DEFINE_bool(rdma_enable_read, false,
            "Negotiate one-sided RDMA READ on private QPs. Set before RDMA initialization. "
            "False uses SEND and disables remote reads of the shared block pool");

DEFINE_int32(rdma_sq_size, 128, "SQ size for RDMA");
DEFINE_int32(rdma_rq_size, 128, "RQ size for RDMA");
DEFINE_int32(rdma_cqe_poll_once, 32, "The maximum of cqe number polled once.");
DEFINE_int32(rdma_prepared_qp_size, 128, "SQ and RQ size for prepared QP.");
DEFINE_int32(rdma_prepared_qp_cnt, 1024, "Initial count of prepared QP.");
DEFINE_bool(rdma_use_polling, false, "Use polling mode for RDMA.");
DEFINE_int32(rdma_poller_num, 1, "Poller number in RDMA polling mode.");
DEFINE_bool(rdma_poller_yield, false, "Yield thread in RDMA polling mode.");
DECLARE_bool(rdma_recv_zerocopy);
DECLARE_int32(rdma_zerocopy_min_size);
DECLARE_bool(rdma_trace_verbose);
DECLARE_bool(rdma_disable_bthread);
DECLARE_uint32(rdma_read_allocation_timeout_ms);

extern const size_t RESERVED_WR_NUM = 3;
// Inline size asked for at QP creation, and on Mellanox/NVIDIA NICs the
// largest message sent inline: 256 - 16 (ctrl) - 4 (inline header). A bigger
// inlined WQE no longer fits the 256-byte BlueFlame buffer of mlx5 NICs.
static const uint32_t BF_MAX_INLINE_DATA = 256 - 16 - 4;
static const uint32_t MELLANOX_VENDOR_ID = 0x02c9;
// The verbs API cannot report the inline data limit. Devices whose kernel
// driver has a fixed limit try it first: Intel irdma 216, 101 or 48 depending
// on the generation (101 on the E810, 48 on the X722, see
// drivers/infiniband/hw/irdma/ig3rdma_hw.h, user.h, i40iw_hw.h), Alibaba
// erdma 96 (drivers/infiniband/hw/erdma/erdma_verbs.h). Other devices start
// at BF_MAX_INLINE_DATA, and any refused size steps down by INLINE_DATA_STEP
// until one is accepted. libfabric's verbs provider also probes the limit
// (vrb_find_max_inline()).
static const struct {
    uint32_t vendor_id;
    uint32_t max_inline;
} KNOWN_INLINE_LIMITS[] = {
    {0x8086, 216},
    {0x8086, 101},
    {0x8086, 48},
    {0x1ded, 96}};
static const uint32_t INLINE_DATA_STEP = 16;

static bthread::Mutex* g_rdma_resource_mutex = nullptr;
static RdmaResource* g_rdma_resource_list = nullptr;

std::function<void()> RdmaResource::PrepareAsyncEvent(ibv_event_type type) {
    SocketId sid = socket_id.load(butil::memory_order_acquire);
    if (sid == INVALID_SOCKET_ID ||
        (type != IBV_EVENT_QP_FATAL && type != IBV_EVENT_QP_REQ_ERR &&
         type != IBV_EVENT_QP_ACCESS_ERR && type != IBV_EVENT_CQ_ERR)) {
        return {};
    }

    // No resource pointer survives the acknowledgement in the dispatcher.
    return [weak = connection] {
        // Releasing the Socket may destroy a QP/CQ and wait for further async
        // acknowledgements. Keep the event reader free to drain those events.
        auto task = std::make_unique<std::weak_ptr<RqConnection>>(weak);
        auto fail_socket = [](void* arg) -> void* {
            std::unique_ptr<std::weak_ptr<RqConnection>> task(
                static_cast<std::weak_ptr<RqConnection>*>(arg));
            auto connection = task->lock();
            if (connection != nullptr) {
                connection->FailFromAsyncEvent();
            }
            return nullptr;
        };
        bthread_t tid;
        CHECK_EQ(bthread_start_background(&tid, nullptr, fail_socket, task.get()), 0)
            << "Cannot start asynchronous RDMA connection failure task";
        task.release();
    };
}

static void UnregisterRdmaResource(RdmaResource* resource) {
    // Stop all virtual callbacks and wait for in-flight callback capture before
    // entering the destructor. Unregistering each CQ only when it is destroyed
    // would allow PrepareAsyncEvent to race with object destruction.
    UnregisterRdmaAsyncEventContext(resource->qp);
    UnregisterRdmaAsyncEventContext(resource->polling_cq);
    UnregisterRdmaAsyncEventContext(resource->send_cq);
    UnregisterRdmaAsyncEventContext(resource->recv_cq);
}

static void DeleteRdmaResource(RdmaResource* resource) {
    UnregisterRdmaResource(resource);
    delete resource;
}

RdmaResource::~RdmaResource() {
    if (qp != nullptr) {
        int error = IbvDestroyQp(qp);
        LOG_IF(WARNING, error != 0) << "Fail to destroy QP: " << berror(error);
    }
    for (auto* cq : {polling_cq, send_cq, recv_cq}) {
        if (cq) {
            int error = IbvDestroyCq(cq);
            LOG_IF(WARNING, error != 0) << "Fail to destroy CQ: " << berror(error);
        }
    }
    if (comp_channel != nullptr) {
        int error = IbvDestroyCompChannel(comp_channel);
        LOG_IF(WARNING, error != 0)
            << "Fail to destroy CQ channel: " << berror(error);
    }
}

uint16_t RqConnection::ReadQueueDepth(const RdmaReadCapabilities& caps, uint16_t data_sq_size,
                                      uint16_t rq_size) {
    // Every WR can generate a flush CQE. In polling mode SEND and RECV share
    // one CQ, so reserve the entire data window before adding READ slots.
    uint32_t data_cqe = data_sq_size + (FLAGS_rdma_use_polling ? rq_size : 0);
    if (!FLAGS_rdma_enable_read || caps.max_sge == 0 || caps.max_message_size == 0 ||
        caps.responder_depth == 0 || caps.max_qp_wr <= data_sq_size || caps.max_cqe <= data_cqe) {
        return 0;
    }
    return std::min({caps.initiator_depth, caps.max_qp_wr - data_sq_size, caps.max_cqe - data_cqe});
}

bool RqConnection::CanNegotiateRead() {
    const RdmaLocalInfo info = DefaultRdmaLocalInfo(RdmaQueueMode::PRIVATE_RQ);
    return ReadQueueDepth(GetRdmaReadCapabilities(), info.sq_size, info.rq_size) != 0;
}

RqConnection::RqConnection(Socket* s)
    : _socket(s)
    , _sid(s->id())
    , _resource(nullptr)
    , _send_cq_events(0)
    , _recv_cq_events(0)
    , _sq_size(FLAGS_rdma_sq_size)
    , _rq_size(FLAGS_rdma_rq_size)
    , _remote_recv_block_size(0)
    , _accumulated_ack(0)
    , _unsolicited(0)
    , _unsolicited_bytes(0)
    , _sq_current(0)
    , _sq_unsignaled(0)
    , _sq_sent(0)
    , _rq_received(0)
    , _local_window_capacity(0)
    , _remote_window_capacity(0)
    , _sq_imm_window_size(0)
    , _remote_rq_window_size(0)
    , _sq_window_size(0)
    , _new_rq_wrs(0)
{
    if (_sq_size < MIN_QP_SIZE) {
        _sq_size = MIN_QP_SIZE;
    }
    if (_sq_size > MAX_QP_SIZE) {
        _sq_size = MAX_QP_SIZE;
    }
    if (_rq_size < MIN_QP_SIZE) {
        _rq_size = MIN_QP_SIZE;
    }
    if (_rq_size > MAX_QP_SIZE) {
        _rq_size = MAX_QP_SIZE;
    }
}

void RqConnection::Destroy(RqConnection* conn) {
    conn->Close();
    if (conn->_unfenced) {
        ANNOTATE_LEAKING_OBJECT_PTR(conn);
        return;
    }
    delete conn;
}

std::shared_ptr<RqConnection> RqConnection::Create(Socket* socket) {
    std::shared_ptr<RqConnection> connection(
        new RqConnection(socket), &RqConnection::Destroy);
    if (connection->Initialize() != 0) {
        const int saved_errno = errno;
        connection.reset();
        errno = saved_errno;
        return {};
    }
    return connection;
}

RqConnection::~RqConnection() {
    Close();
}

void RqConnection::GetLocalInfo(RdmaLocalInfo* info) const {
    *info = DefaultRdmaLocalInfo(RdmaQueueMode::PRIVATE_RQ);
    info->read_depth = LocalReadDepth();
    info->max_read_segments = RDMA_READ_MAX_SEGMENTS;
    info->sq_size = _sq_size;
    info->rq_size = _rq_size;
    info->qp_num = _resource && _resource->qp ? _resource->qp->qp_num : 0;
}

int RqConnection::QueryEce(ibv_ece* ece) {
    return _resource && _resource->qp && IbvQueryEce ?
           IbvQueryEce(_resource->qp, ece) : ENOTCONN;
}

uint16_t RqConnection::LocalReadDepth() const {
    return _resource == nullptr ? 0 : std::min(_read_depth, _resource->read_wr_capacity);
}

int RqConnection::ApplyRemoteHello(const ParsedHello& remote,
                                   ReceiveAllocatorConfig config) {
    DCHECK(_read_session == nullptr);
    _read_depth = std::min<uint32_t>(LocalReadDepth(), remote.read_depth);
    if (_read_depth != 0) {
        if (config.allocator == nullptr) {
            _read_depth = 0;
            errno = EINVAL;
            return -1;
        }
        _read_session = std::make_unique<ReadSession>(*this, std::move(config),
            std::max(FLAGS_rdma_read_min_size, remote.read_min_size), remote.read_max_size,
            std::min(RDMA_READ_MAX_SEGMENTS, remote.max_read_segments));
        int rc = _read_session->WatchSocketFailure();
        if (rc != 0) {
            _read_session.reset();
            _read_depth = 0;
            errno = rc;
            return -1;
        }
    }
    _remote_recv_block_size = remote.block_size;
    _local_window_capacity = std::min(_sq_size, remote.rq_size) - RESERVED_WR_NUM;
    _remote_window_capacity = std::min(_rq_size, remote.sq_size) - RESERVED_WR_NUM;
    if (one_sided_enabled()) {
        // Reserve SQ and RQ WRs for up to MAX_CONTROL_SLOTS in-flight READ result
        // messages so control traffic never contends with or deadlocks on data credits.
        _local_window_capacity -= ReadSession::MAX_CONTROL_SLOTS;
        _remote_window_capacity -= ReadSession::MAX_CONTROL_SLOTS;
    }
    _sq_imm_window_size = RESERVED_WR_NUM;
    _remote_rq_window_size.store(_local_window_capacity, butil::memory_order_relaxed);
    _sq_window_size.store(_local_window_capacity, butil::memory_order_relaxed);
    return 0;
}

int RqConnection::Activate(const ParsedHello& peer, bool is_server,
                           butil::optional<ibv_ece>* outgoing_ece) {
    if (!_resource || !_resource->qp) {
        errno = ENOTCONN;
        return -1;
    }

    ReceiveAllocatorConfig config;
    if (LocalReadDepth() != 0 && peer.read_depth != 0) {
        int rc = GetReceiveAllocator(&config);
        if (rc != 0) {
            errno = rc;
            return -1;
        }
    }
    if (ApplyRemoteHello(peer, std::move(config)) != 0) {
        return -1;
    }
    bool use_ece;
    if (InitializeRcQp(_resource->qp, peer, one_sided_enabled(), &use_ece) != 0 ||
        PostRecv(_rq_size, true) != 0) {
        return -1;
    }
    if (ConnectRcQp(_resource->qp, peer, is_server, 0, 0, _read_depth) != QpActivationStage::RTS) {
        return -1;
    }
    QueryNegotiatedEce(_resource->qp, peer, is_server, use_ece, outgoing_ece);
    return 0;
}

void RqConnection::Close(int error) {
    if (_closed.exchange(true, butil::memory_order_acq_rel)) {
        return;
    }
    const bool notify = error != 0 && RecordFailure();
    if (_read_session != nullptr) {
        _read_session->Fail(error != 0 ? error : EPIPE);
        _read_session->CancelPendingWorkBeforeFence();
    }
    if (DeallocateResources()) {
        if (_read_session != nullptr) {
            // Allocation callbacks may still hold the connection and its session.
            _read_session->ReleaseFencedBuffers();
        }
        _sbuf.clear();
        _rbuf.clear();
        _rbuf_data.clear();
        _received.clear();
    } else {
        // Keep buffers pinned while the QP may still access them.
        _unfenced = true;
    }
    if (notify) {
        SocketUniquePtr socket;
        if (Socket::Address(_sid, &socket) == 0 && CanNotifySocketFailure()) {
            socket->SetFailed(error, "Private RQ connection closed: %s", berror(error));
        }
    }
}

void RqConnection::OnTcpEof() {
    _eof.store(true, butil::memory_order_release);
    if (_read_session != nullptr) {
        _read_session->Fail(EEOF);
    }
}

int RqConnection::SetupWrite(size_t read_bulk_size, butil::IOBuf* data) {
    return _read_session != nullptr ? _read_session->SetupWrite(read_bulk_size, data) : 0;
}

void RqConnection::FailFromAsyncEvent() {
    SocketUniquePtr socket;
    if (Socket::Address(_sid, &socket) != 0) {
        return;
    }
    // Holding the Socket reference prevents health-check reset. RecordFailure
    // arbitrates with commit, including before the endpoint publishes this QP.
    if (!_closed.load(butil::memory_order_acquire) && RecordFailure()) {
        socket->SetFailed(ERDMA, "RDMA QP/CQ asynchronous error");
    }
}

bool RqConnection::IsWritable() {
    if (BAIDU_UNLIKELY(g_skip_rdma_init)) {
        // Just for UT
        return false;
    }

    return _resource && !_eof.load(butil::memory_order_acquire) &&
           _remote_rq_window_size.load(butil::memory_order_relaxed) > 0 &&
           _sq_window_size.load(butil::memory_order_relaxed) > 0;
}

ssize_t RqConnection::Send(butil::IOBuf** from, size_t ndata) {
    // An earlier writer may have failed mid-frame after Socket::Write's check.
    if (_socket->Failed()) {
        if (_socket->ConductError(INVALID_BTHREAD_ID) >= 0) {
            errno = EFAILEDSOCKET;
        }
        return -1;
    }
    if (BAIDU_UNLIKELY(g_skip_rdma_init) || _eof.load(butil::memory_order_acquire)) {
        errno = EAGAIN;
        return -1;
    }

    if (!_resource) {
        errno = ENOTCONN;
        return -1;
    }

    CHECK(from != nullptr);
    CHECK(ndata > 0);

    size_t posted_bytes = 0;
    // Socket cancels only the bytes still in its write requests on failure.
    // Account for the posted prefix and cancel the bytes cut into the failed WR.
    auto settle_failed_send = [this, &posted_bytes](butil::IOBuf* unposted_slot) {
        if (posted_bytes != 0) {
            _socket->AddOutputBytes(posted_bytes);
        }
        // Release references held by the unposted WR immediately and
        // leave the slot empty since _sq_current did not advance.
        const size_t unposted_bytes = unposted_slot->size();
        if (unposted_bytes != 0) {
            unposted_slot->clear();
            _socket->CancelUnwrittenBytes(unposted_bytes);
        }
    };
    size_t current = 0;
    bool unsignaled_has_user_data = false;
    uint32_t remote_rq_window_size = _remote_rq_window_size.load(butil::memory_order_relaxed);
    uint32_t sq_window_size = _sq_window_size.load(butil::memory_order_acquire);
    ibv_send_wr wr;
    int max_sge = GetRdmaMaxSge();
    ibv_sge sglist[max_sge];
    while (current < ndata) {
        if (remote_rq_window_size == 0 || sq_window_size == 0) {
            // There is no space left in SQ or remote RQ.
            if (posted_bytes > 0) {
                break;
            } else {
                errno = EAGAIN;
                return -1;
            }
        }
        butil::IOBuf* to = &_sbuf[_sq_current];
        size_t this_len = 0;

        memset(&wr, 0, sizeof(wr));
        wr.sg_list = sglist;
        wr.opcode = IBV_WR_SEND_WITH_IMM;

        size_t sge_index = 0;
        bool in_pool = true;
        while (current < ndata) {
            butil::IOBuf* data = from[current];
            // Skip drained and trailing empty inputs before checking WR limits
            // so current == ndata even when the last byte or SGE fills the WR.
            if (data->empty()) {
                ++current;
                continue;
            }
            if (sge_index == static_cast<size_t>(max_sge) ||
                this_len == _remote_recv_block_size) {
                break;
            }

            ssize_t len = CutRdmaSges(data, max_sge, _remote_recv_block_size - this_len,
                                      sglist, &sge_index, to, &in_pool, &unsignaled_has_user_data);
            if (len < 0) {
                const int saved_errno = errno;
                settle_failed_send(to);
                errno = saved_errno;
                return -1;
            }
            CHECK(len > 0);
            this_len += len;
        }
        if (this_len == 0) {
            continue;
        }

        wr.num_sge = sge_index;
        if (ShouldPostInline(in_pool, this_len, _resource->max_inline_data)) {
            wr.send_flags |= IBV_SEND_INLINE;
        }

        uint32_t imm = TakeCredits();
        wr.imm_data = butil::HostToNet32(imm);
        // Avoid too much recv completion event to reduce the cpu overhead
        bool solicited = false;
        if (remote_rq_window_size == 1 || sq_window_size == 1 || current + 1 >= ndata) {
            // Only last message in the write queue or last message in the
            // current window will be flagged as solicited.
            solicited = true;
        } else {
            if (_unsolicited > _local_window_capacity / 4) {
                // Make sure the recv side can be signaled to return ack
                solicited = true;
            } else if (_accumulated_ack > _remote_window_capacity / 4) {
                // Make sure the recv side can be signaled to handle ack
                solicited = true;
            } else if (_unsolicited_bytes > 1048576) {
                // Make sure the recv side can be signaled when it receives enough data
                solicited = true;
            } else {
                ++_unsolicited;
                _unsolicited_bytes += this_len;
                _accumulated_ack += static_cast<uint16_t>(imm);
            }
        }
        if (solicited) {
            wr.send_flags |= IBV_SEND_SOLICITED;
            _unsolicited = 0;
            _unsolicited_bytes = 0;
            _accumulated_ack = 0;
        }

        // Avoid too much send completion event to reduce the CPU overhead
        ++_sq_unsignaled;
        // Retire user blocks even if no more SENDs follow this batch.
        const bool end_of_batch =
            current == ndata || remote_rq_window_size == 1 || sq_window_size == 1;
        if (_sq_unsignaled >= _local_window_capacity / 4 ||
            (unsignaled_has_user_data && end_of_batch)) {
            // Refer to:
            // http::www.rdmamojo.com/2014/06/30/working-unsignaled-completions/
            wr.send_flags |= IBV_SEND_SIGNALED;
            wr.wr_id = _sq_unsignaled;
            _sq_unsignaled = 0;
            unsignaled_has_user_data = false;
        }

        // A peer ACK or local completion can return credit before
        // ibv_post_send returns. Debit both windows before publishing the WR.
        remote_rq_window_size =
            _remote_rq_window_size.fetch_sub(1, butil::memory_order_relaxed) - 1;
        sq_window_size = _sq_window_size.fetch_sub(1, butil::memory_order_acquire) - 1;
        ibv_send_wr* bad = nullptr;
        int err = ibv_post_send(_resource->qp, &wr, &bad);
        if (err != 0) {
            std::ostringstream oss;
            Debug(oss, ", ");
            LOG(WARNING) << "Fail to ibv_post_send: " << berror(err) << " " << oss.str();
            settle_failed_send(to);
            // Socket retries EAGAIN, but this WR already consumed data and credits.
            errno = (err == EAGAIN ? ERDMA : err);
            return -1;
        }

        posted_bytes += this_len;
        ++_sq_current;
        if (_sq_current == _sq_size - RESERVED_WR_NUM) {
            _sq_current = 0;
        }
    }

    return posted_bytes;
}

uint32_t RqConnection::TakeCredits() {
    uint32_t imm = _new_rq_wrs.exchange(0, butil::memory_order_relaxed);
    if (one_sided_enabled()) {
        uint32_t control = _read_session->_control_credits_to_return.exchange(
                0, butil::memory_order_relaxed);
        imm |= control << 16;
    }
    return imm;
}

// Callers store `_read_wakeup = true' before calling ScheduleReadProgress().
// Poller threads continuously call PollCq() and observe `_read_wakeup'.
// In event mode, bumping `cq_socket->_nevent' ensures either an active PollCq()
// loops via MoreReadEvents() or the 0->1 transition spawns Transport::OnEdge.
int RqConnection::ScheduleReadProgress() {
    SocketId cq = _cq_sid.load(butil::memory_order_acquire);
    if (FLAGS_rdma_use_polling || cq == INVALID_SOCKET_ID) {
        return 0;
    }
    SocketUniquePtr cq_socket;
    if (Socket::Address(cq, &cq_socket) != 0) {
        return -1;
    }
    if (!cq_socket->_transport->HasOnEdgeTrigger() ||
        cq_socket->_fd.load(butil::memory_order_acquire) < 0) {
        return -1;
    }
    if (cq_socket->_nevent.fetch_add(1, butil::memory_order_acq_rel) == 0) {
        Socket* const p = cq_socket.release();
        bthread_attr_t attr = FLAGS_usercode_in_pthread ? BTHREAD_ATTR_PTHREAD : BTHREAD_ATTR_NORMAL;
        attr.keytable_pool = p->_keytable_pool;
        attr.tag = p->_io_event.bthread_tag();
        attr.flags = attr.flags & (~BTHREAD_GLOBAL_PRIORITY);
        bthread_t tid;
        int rc = bthread_start_background(&tid, &attr, Transport::OnEdge, p);
        if (rc != 0) {
            LOG(ERROR) << "Fail to start RDMA CQ progress bthread: " << berror(rc);
            DereferenceSocket(p);
            SocketUniquePtr main_socket;
            if (Socket::Address(_sid, &main_socket) == 0 &&
                !_closed.load(butil::memory_order_acquire)) {
                main_socket->SetFailed(rc, "Fail to start RDMA CQ progress bthread: %s",
                                       berror(rc));
            }
            return rc;
        }
    }
    return 0;
}

int RqConnection::SendAck(int num) {
    uint16_t pending = _new_rq_wrs.fetch_add(num, butil::memory_order_relaxed);
    bool control_ack = one_sided_enabled() &&
        _read_session->_control_credits_to_return.load(butil::memory_order_relaxed) >=
            ReadSession::MAX_CONTROL_SLOTS / 2;
    if (_sq_imm_window_size > 0 && (pending > _remote_window_capacity / 2 || control_ack)) {
        return SendImm(TakeCredits());
    }
    return 0;
}

int RqConnection::SendImm(uint32_t imm) {
    if (imm == 0) {
        return 0;
    }

    ibv_send_wr wr;
    memset(&wr, 0, sizeof(wr));
    wr.opcode = IBV_WR_SEND_WITH_IMM;
    wr.imm_data = butil::HostToNet32(imm);
    wr.send_flags |= IBV_SEND_SOLICITED | IBV_SEND_SIGNALED;
    wr.wr_id = 0;

    ibv_send_wr* bad = nullptr;
    int err = ibv_post_send(_resource->qp, &wr, &bad);
    if (err != 0) {
        std::ostringstream oss;
        Debug(oss, ", ");
        // We use other way to guarantee the Send Queue is not full.
        // So we just consider this error as an unrecoverable error.
        LOG(WARNING) << "Fail to ibv_post_send: " << berror(err) << " " << oss.str();
        errno = err;
        return -1;
    }

    // `_sq_imm_window_size' will never be negative.
    // Because IMM can only be sent if
    // `_sq_imm_window_size` is greater than 0.
    _sq_imm_window_size -= 1;
    return 0;
}

ssize_t RqConnection::HandleCompletion(ibv_wc& wc) {
    if (one_sided_enabled() && wc.opcode == IBV_WC_RDMA_READ) {
        return _read_session->CompleteReadBatch(wc.wr_id);
    }
    switch (wc.opcode) {
    case IBV_WC_SEND: {  // send completion
        if (one_sided_enabled() && (wc.wr_id & ReadSession::READ_CONTROL_WR) != 0) {
            return _read_session->CompleteReadControlSend(wc.wr_id);
        }
        if (wc.wr_id == 0) {
            _sq_imm_window_size += 1;
            // If there are any unacknowledged recvs, send an ack.
            return SendAck(0);
        }
        // Update SQ window.
        uint16_t wnd_to_update = wc.wr_id;
        for (uint16_t i = 0; i < wnd_to_update; ++i) {
            _sbuf[_sq_sent++].clear();
            if (_sq_sent == _sq_size - RESERVED_WR_NUM) {
                _sq_sent = 0;
            }
        }
        // Publish the _sbuf clears when returning SQ credits. Send() uses
        // load(acquire) on entry and fetch_sub(acquire) for its next
        // iteration. If either reads from this release or its release
        // sequence, the clears happen before the writer reuses those slots,
        // even when it needs no wakeup.
        uint16_t old_sq = _sq_window_size.fetch_add(wnd_to_update, butil::memory_order_release);
        // Only a previously empty window can unblock the writer. The same
        // CQ consumer handles both SQ completions and remote RQ credits.
        if (old_sq == 0 && _remote_rq_window_size.load(butil::memory_order_relaxed) > 0) {
            _socket->WakeAsEpollOut();
        }
        return 0;
    }
    case IBV_WC_RECV: {  // recv completion
        if (wc.byte_len > g_rdma_recv_block_size) {
            errno = EPROTO;
            return -1;
        }
        const uint32_t imm = (wc.wc_flags & IBV_WC_WITH_IMM) ? butil::NetToHost32(wc.imm_data) : 0;
        const uint32_t kind = one_sided_enabled() ? imm & ReadSession::READ_KIND_MASK : 0;
        uint32_t acks = imm;
        uint32_t returned = 0;
        if (one_sided_enabled()) {
            returned = (imm & ReadSession::READ_CONTROL_CREDIT_MASK) >> 16;
            acks = imm & UINT16_MAX;
            // Only this CQ adds credits. Validate them before consuming the payload.
            const uint32_t available = _remote_rq_window_size.load(butil::memory_order_relaxed);
            const uint32_t used =
                ReadSession::MAX_CONTROL_SLOTS - _read_session->_remote_control_credits;
            if (returned > used || available + acks > _local_window_capacity ||
                (kind == 0 && wc.byte_len > 0 &&
                 _read_session->_held_data_credits >= _remote_window_capacity)) {
                errno = EPROTO;
                return -1;
            }
        }
        // A pure ACK or a READ control message can reuse the posted buffer in place.
        const bool zero_copy = kind == 0 && wc.byte_len > 0 && FLAGS_rdma_recv_zerocopy &&
            wc.byte_len >= static_cast<uint32_t>(FLAGS_rdma_zerocopy_min_size);
        if (kind != 0) {
            if (_read_session->HandleReadResults(kind, _rbuf_data[_rq_received], wc.byte_len) != 0) {
                return -1;
            }
        } else if (wc.byte_len > 0) {
            CHECK(_receiving_enabled);
            butil::IOBuf& read_buf = _received;
            if (zero_copy) {
                _rbuf[_rq_received].cutn(&read_buf, wc.byte_len);
            } else {
                const size_t before = read_buf.size();
                if (read_buf.append(_rbuf_data[_rq_received], wc.byte_len) != 0) {
                    // append may have filled a partial block before allocation failed.
                    read_buf.pop_back(read_buf.size() - before);
                    errno = ENOMEM;
                    return -1;
                }
            }
        }
        // Repost the consumed receive WR before publishing returned credits so a
        // resumed writer cannot trigger a peer ACK against an empty RQ (rnr_retry=0).
        if (PostRecv(1, zero_copy) < 0) {
            return -1;
        }
        if (returned != 0) {
            _read_session->_remote_control_credits += returned;
        }
        if (acks != 0) {
            uint16_t old_rq = _remote_rq_window_size.fetch_add(acks, butil::memory_order_relaxed);
            if (old_rq == 0 && _sq_window_size.load(butil::memory_order_relaxed) > 0) {
                _socket->WakeAsEpollOut();
            }
        }
        if (kind != 0) {
            _read_session->_control_credits_to_return.fetch_add(1, butil::memory_order_relaxed);
        } else if (wc.byte_len > 0) {
            if (one_sided_enabled()) {
                ++_read_session->_held_data_credits;
            } else if (SendAck(1) != 0) {
                return -1;
            }
        }
        return kind != 0 ? 0 : wc.byte_len;
    }
    default:
        // Some driver bugs may lead to unexpected completion opcode.
        // If this happens, please update your driver.
        CHECK(false) << "This should not happen. Got a completion with opcode="
                     << wc.opcode;
        return -1;
    }
    return 0;
}

int RqConnection::DoPostRecv(void* block, size_t block_size) {
    ibv_recv_wr wr;
    memset(&wr, 0, sizeof(wr));
    ibv_sge sge{};
    sge.addr = (uint64_t)block;
    sge.length = block_size;
    if (block != nullptr && !GetPoolLKey(block, block_size, &sge.lkey)) {
        errno = ERDMAMEM;
        return -1;
    }
    wr.num_sge = 1;
    wr.sg_list = &sge;

    ibv_recv_wr* bad = nullptr;
    int err = ibv_post_recv(_resource->qp, &wr, &bad);
    if (err != 0) {
        LOG(WARNING) << "Fail to ibv_post_recv: " << berror(err);
        errno = err;
        return -1;
    }
    return 0;
}

int RqConnection::PostRecv(uint32_t num, bool zero_copy) {
    // We do the post repeatedly from the _rbuf[_rq_received].
    while (num > 0) {
        if (zero_copy) {
            _rbuf[_rq_received].clear();
            butil::IOBufAsZeroCopyOutputStream os(
                &_rbuf[_rq_received], g_rdma_recv_block_size + IOBUF_BLOCK_HEADER_LEN);
            int size = 0;
            if (!os.Next(&_rbuf_data[_rq_received], &size)) {
                // Memory is not enough for preparing a block
                PLOG(WARNING) << "Fail to allocate rbuf";
                return -1;
            } else {
                CHECK_EQ(static_cast<uint32_t>(size), g_rdma_recv_block_size);
            }
        }
        if (DoPostRecv(_rbuf_data[_rq_received], g_rdma_recv_block_size) < 0) {
            _rbuf[_rq_received].clear();
            return -1;
        }
        --num;
        ++_rq_received;
        if (_rq_received == _rq_size) {
            _rq_received = 0;
        }
    };
    return 0;
}

// On the first try, cap the requested inline size at the vendor's first known
// limit. After a refusal, use the next smaller known limit if available, or
// reduce the size by one step otherwise. Exposed for unit tests.
uint32_t InlineDataToRequest(uint32_t vendor_id, uint32_t size, bool refused) {
    for (const auto& known : KNOWN_INLINE_LIMITS) {
        if (known.vendor_id == vendor_id &&
            (!refused || known.max_inline < size)) {
            return std::min(known.max_inline, size);
        }
    }
    if (refused) {
        size = size > INLINE_DATA_STEP ? size - INLINE_DATA_STEP : 0;
    }
    return size;
}

// The inline size the last QP was created with (UINT32_MAX: none yet). All
// QPs use the same device and attributes apart from their queue sizes, so
// later QPs start here instead of repeating the step-down. Not static:
// exposed for UT.
butil::atomic<uint32_t> g_inline_data_request(UINT32_MAX);

// Creates a QP with attr, asking for the inline size the last QP was created
// with (at first BF_MAX_INLINE_DATA, capped by the vendor's known limit), or
// less if the device refuses that size, and sets *max_inline_data to the
// largest message to post inline on it. Not static: exposed for UT.
ibv_qp* CreateQpWithInlineData(ibv_pd* pd, ibv_qp_init_attr* attr,
                               uint32_t vendor_id, uint32_t* max_inline_data) {
    uint32_t inline_size =
        g_inline_data_request.load(butil::memory_order_relaxed);
    if (inline_size == UINT32_MAX) {
        inline_size = InlineDataToRequest(vendor_id, BF_MAX_INLINE_DATA, false);
    }
    attr->cap.max_inline_data = inline_size;
    ibv_qp* qp = IbvCreateQp(pd, attr);
    // A refused inline size fails with EINVAL. Any other failure is left to
    // the caller, which reports its errno.
    while (qp == nullptr && errno == EINVAL && inline_size > 0) {
        uint32_t next = InlineDataToRequest(vendor_id, inline_size, true);
        LOG_IF(INFO, FLAGS_rdma_trace_verbose)
            << "ibv_create_qp refused " << inline_size
            << " bytes of inline data, trying " << next;
        inline_size = next;
        attr->cap.max_inline_data = inline_size;
        qp = IbvCreateQp(pd, attr);
    }
    if (qp != nullptr) {
        g_inline_data_request.store(inline_size, butil::memory_order_relaxed);
        // ibv_create_qp writes the granted inline data size back into attr
        *max_inline_data = attr->cap.max_inline_data;
        if (vendor_id == MELLANOX_VENDOR_ID) {
            *max_inline_data = std::min(*max_inline_data, BF_MAX_INLINE_DATA);
        }
    }
    return qp;
}

static ibv_qp* AllocateQp(ibv_cq* send_cq, ibv_cq* recv_cq, uint32_t sq_size,
                          uint32_t rq_size, RdmaResource* resource) {
    ibv_qp_init_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.qp_context = static_cast<RdmaAsyncEventContext*>(resource);
    attr.send_cq = send_cq;
    attr.recv_cq = recv_cq;
    attr.cap.max_send_wr = sq_size;
    attr.cap.max_recv_wr = rq_size;
    attr.cap.max_send_sge = GetRdmaMaxSge();
    attr.cap.max_recv_sge = 1;
    attr.qp_type = IBV_QPT_RC;
    ibv_qp* qp = CreateQpWithInlineData(GetRdmaPd(), &attr, GetRdmaVendorId(),
                                        &resource->max_inline_data);
    resource->max_read_sge = std::min(GetRdmaReadCapabilities().max_sge, attr.cap.max_send_sge);
    resource->max_read_message_size = GetRdmaReadCapabilities().max_message_size;
    return qp;
}

static RdmaResource* AllocateQpCq(uint16_t data_sq_size, uint16_t rq_size, uint16_t read_depth) {
    std::unique_ptr<RdmaResource, decltype(&DeleteRdmaResource)> resource(
        new RdmaResource, DeleteRdmaResource);
    resource->read_wr_capacity = read_depth;
    uint32_t sq_size = data_sq_size + read_depth;
    auto* context = static_cast<RdmaAsyncEventContext*>(resource.get());
    if (!FLAGS_rdma_use_polling) {
        resource->comp_channel = IbvCreateCompChannel(GetRdmaContext());
        if (resource->comp_channel == nullptr) {
            PLOG(WARNING) << "Fail to create comp channel for CQ";
            return nullptr;
        }

        if (butil::make_close_on_exec(resource->comp_channel->fd) < 0) {
            PLOG(WARNING) << "Fail to set comp channel close-on-exec";
            return nullptr;
        }
        if (butil::make_non_blocking(resource->comp_channel->fd) < 0) {
            PLOG(WARNING) << "Fail to set comp channel nonblocking";
            return nullptr;
        }

        resource->send_cq = IbvCreateCq(GetRdmaContext(), sq_size,
                                        context, resource->comp_channel, GetRdmaCompVector());
        if (resource->send_cq == nullptr) {
            PLOG(WARNING) << "Fail to create send CQ";
            return nullptr;
        }
        RegisterRdmaAsyncEventContext(resource->send_cq, context);

        resource->recv_cq = IbvCreateCq(GetRdmaContext(), rq_size,
                                        context, resource->comp_channel, GetRdmaCompVector());
        if (resource->recv_cq == nullptr) {
            PLOG(WARNING) << "Fail to create recv CQ";
            return nullptr;
        }
        RegisterRdmaAsyncEventContext(resource->recv_cq, context);

        resource->qp = AllocateQp(resource->send_cq, resource->recv_cq, sq_size, rq_size,
                                  resource.get());
        if (resource->qp == nullptr) {
            PLOG(WARNING) << "Fail to create QP";
            return nullptr;
        }
    } else {
        resource->polling_cq =
            IbvCreateCq(GetRdmaContext(), sq_size + rq_size, context, nullptr, 0);
        if (resource->polling_cq == nullptr) {
            PLOG(WARNING) << "Fail to create polling CQ";
            return nullptr;
        }
        RegisterRdmaAsyncEventContext(resource->polling_cq, context);
        resource->qp = AllocateQp(resource->polling_cq,
                                  resource->polling_cq,
                                  sq_size, rq_size,
                                  resource.get());
        if (resource->qp == nullptr) {
            PLOG(WARNING) << "Fail to create QP";
            return nullptr;
        }
    }

    RegisterRdmaAsyncEventContext(resource->qp, context);
    return resource.release();
}

int RqConnection::Initialize() {
    // Keep one READ depth snapshot for queue allocation, hello and activation.
    _read_depth = ReadQueueDepth(GetRdmaReadCapabilities(), _sq_size, _rq_size);
    if (_sq_size <= FLAGS_rdma_prepared_qp_size &&
        _rq_size <= FLAGS_rdma_prepared_qp_size) {
        BAIDU_SCOPED_LOCK(*g_rdma_resource_mutex);
        if (g_rdma_resource_list && g_rdma_resource_list->read_wr_capacity >= _read_depth) {
            _resource = g_rdma_resource_list;
            g_rdma_resource_list = g_rdma_resource_list->next;
        }
    }
    if (_resource == nullptr) {
        _resource = AllocateQpCq(_sq_size, _rq_size, _read_depth);
    } else {
        _resource->next = nullptr;
    }
    if (_resource == nullptr) {
        return -1;
    }
    _resource->connection = shared_from_this();
    _resource->socket_id.store(_socket->id(), butil::memory_order_release);

    if (!FLAGS_rdma_use_polling) {
        if (ReqNotifyCq(true, false) != 0) {
            return -1;
        }
        if (ReqNotifyCq(false, false) != 0) {
            return -1;
        }
    }

    _sbuf.resize(_sq_size - RESERVED_WR_NUM);
    if (_sbuf.size() != _sq_size - RESERVED_WR_NUM) {
        return -1;
    }
    _rbuf.resize(_rq_size);
    if (_rbuf.size() != _rq_size) {
        return -1;
    }
    _rbuf_data.resize(_rq_size, nullptr);
    if (_rbuf_data.size() != _rq_size) {
        return -1;
    }

    return 0;
}

int RqConnection::EnableReceive() {
    if (_resource == nullptr) {
        if (BAIDU_UNLIKELY(g_skip_rdma_init)) {
            // For UT: AllocateResources() succeeds without allocating anything.
            return 0;
        }

        LOG(WARNING) << "No RDMA resource to start CQ events on, " << *_socket;
        errno = ERDMA;
        return -1;
    }
    // Two TCP callbacks can both observe ESTABLISHED before either publishes _cq_sid.
    if (_receiving_enabled.exchange(true, butil::memory_order_acq_rel)) {
        return 0;
    }

    // Attach the owning context before publishing the CQ fd. A failed
    // Socket::Create must never ambiguously own/delete the context.
    SocketOptions options;
    options.keytable_pool = _socket->_keytable_pool;
    options.bthread_tag = _socket->_io_event.bthread_tag();
    options.on_edge_triggered_events = PollCq;
    SocketId cq_id;
    if (Socket::Create(options, &cq_id) < 0) {
        PLOG(WARNING) << "Fail to create socket for cq";
        return -1;
    }
    SocketUniquePtr cq_socket;
    if (Socket::Address(cq_id, &cq_socket) != 0) {
        errno = ENOTCONN;
        return -1;
    }
    cq_socket->set_user(new CqContext(shared_from_this()));
    _cq_sid.store(cq_id, butil::memory_order_release);
    if (!FLAGS_rdma_use_polling &&
        cq_socket->ResetFileDescriptor(_resource->comp_channel->fd) != 0) {
        return -1;
    }
    if (FLAGS_rdma_use_polling && PollerAddCqSid() != 0) {
        const int error = errno;
        _receiving_enabled = false;
        _cq_sid = INVALID_SOCKET_ID;
        cq_socket->SetFailed();
        errno = error;
        return -1;
    }

    return 0;
}

bool RqConnection::DeallocateResources() {
    if (_resource == nullptr) {
        return true;
    }
    if (FLAGS_rdma_use_polling) {
        PollerRemoveCqSid();
    }
    // Stop publishing callbacks before destroying the channel fd. Queued
    // callbacks still own their CqContext and reject the detached connection.
    const SocketId cq_id = _cq_sid.exchange(INVALID_SOCKET_ID, butil::memory_order_release);
    SocketUniquePtr cq_socket;
    if (cq_id != INVALID_SOCKET_ID &&
        Socket::AddressFailedAsWell(cq_id, &cq_socket) >= 0) {
        if (!FLAGS_rdma_use_polling) {
            cq_socket->_io_event.RemoveConsumer(cq_socket->_fd);
        }
        cq_socket->_fd = -1;  // The verbs channel owns and closes this fd.
        cq_socket->SetFailed();
    }
    _receiving_enabled.store(false, butil::memory_order_release);
    if (_resource->send_cq != nullptr) {
        IbvAckCqEvents(_resource->send_cq, _send_cq_events);
    }
    if (_resource->recv_cq != nullptr) {
        IbvAckCqEvents(_resource->recv_cq, _recv_cq_events);
    }
    _send_cq_events = 0;
    _recv_cq_events = 0;

    // Destroy activated QPs directly. RESET plus an empty CQ cannot prove that
    // async events have drained, so an old QP must not be rebound to another
    // SocketId. The preallocated pool keeps only unused resources.
    UnregisterRdmaResource(_resource);
    if (_resource->qp != nullptr) {
        const int err = IbvDestroyQp(_resource->qp);
        if (err == 0) {
            _resource->qp = nullptr;
        } else {
            ibv_qp_attr attr{};
            attr.qp_state = IBV_QPS_RESET;
            const int reset = IbvModifyQp(_resource->qp, &attr, IBV_QP_STATE);
            if (reset != 0) {
                LOG(ERROR) << "Cannot fence RDMA QP, destroy failed (" << berror(err)
                           << ") and RESET failed (" << berror(reset)
                           << "), pinning connection";
                return false;
            }
            // RESET fenced DMA. The resource destructor retries QP destruction.
        }
    }
    delete _resource;
    _resource = nullptr;
    return true;
}

static const int MAX_CQ_EVENTS = 128;

int RqConnection::GetAndAckEvents(SocketUniquePtr& s) {
    void* context = nullptr;
    ibv_cq* cq = nullptr;
    while (true) {
        if (IbvGetCqEvent(_resource->comp_channel, &cq, &context) != 0) {
            if (errno != EAGAIN) {
                const int saved_errno = errno;
                PLOG(ERROR) << "Fail to get cq event from " << s->description();
                s->SetFailed(saved_errno, "Fail to get cq event from %s: %s",
                             s->description().c_str(), berror(saved_errno));
                return -1;
            }
            break;
        }
        if (cq == _resource->send_cq) {
            ++_send_cq_events;
        } else if (cq == _resource->recv_cq) {
            ++_recv_cq_events;
        } else {
            // Unexpected CQ event that does not belong to
            // this endpoint's send/recv CQs.
            LOG(WARNING) << "Unexpected CQ event from cq=" << cq
                         << " of " << s->description();
            // Acknowledge this single event immediately
            // to avoid leaking unacknowledged events.
            IbvAckCqEvents(cq, 1);
        }
    }
    if (_send_cq_events >= MAX_CQ_EVENTS) {
        IbvAckCqEvents(_resource->send_cq, _send_cq_events);
        _send_cq_events = 0;
    }
    if (_recv_cq_events >= MAX_CQ_EVENTS) {
        IbvAckCqEvents(_resource->recv_cq, _recv_cq_events);
        _recv_cq_events = 0;
    }
    return 0;
}

int RqConnection::ReqNotifyCq(bool send_cq, bool fatal_on_error) {
    const int err = ibv_req_notify_cq(
        send_cq ? _resource->send_cq : _resource->recv_cq,
        send_cq ? 0 : 1);
    if (err != 0) {
        errno = err;
        PLOG(WARNING) << "Fail to arm " << (send_cq ? "send" : "recv")
                      << " CQ comp channel from " << _socket->description();
        if (fatal_on_error) {
            _socket->SetFailed(err, "Fail to arm %s CQ channel from %s: %s",
                               send_cq ? "send" : "recv", _socket->description().c_str(),
                               berror(err));
        }
        // The logging and SetFailed() above may clobber errno.
        errno = err;
        return -1;
    }

    return 0;
}

void RqConnection::PollCq(Socket* m) {
    auto* context = static_cast<CqContext*>(m->user());
    if (!context) {
        return;
    }
    auto connection = context->connection;
    auto* c = connection.get();
    SocketUniquePtr s;
    if (Socket::Address(c->_sid, &s) < 0 ||
        c->_closed.load(butil::memory_order_acquire) ||
        m->id() != c->_cq_sid.load(butil::memory_order_acquire)) {
        return;
    }
    auto* transport = RdmaTransport::Get(s);
    RdmaEndpoint* ep = transport->GetRdmaEp();
    if (!ep->OwnsConnection(c)) {
        return;
    }
    CHECK(c->_receiving_enabled.load(butil::memory_order_relaxed));

    bool send = false;
    ibv_cq* cq = c->_resource->recv_cq;

    if (!FLAGS_rdma_use_polling) {
        if (c->GetAndAckEvents(s) < 0) {
            return;
        }
    } else {
        // Polling is considered as non-send, so no need to change `send'.
        // Only need to poll polling_cq.
        cq = c->_resource->polling_cq;
    }

    int progress = Socket::PROGRESS_INIT;
    bool notified = false;
    InputMessageClosure last_msg;
    ReadInputBatch batch;
    ibv_wc wc[FLAGS_rdma_cqe_poll_once];
    while (true) {
        if (s->Failed() || c->_eof.load(butil::memory_order_acquire)) {
            return;
        }
        int cnt = ibv_poll_cq(cq, FLAGS_rdma_cqe_poll_once, wc);
        if (cnt < 0) {
            const int saved_errno = errno;
            PLOG(WARNING) << "Fail to poll cq: " << s->description();
            s->SetFailed(saved_errno, "Fail to poll cq from %s: %s",
                    s->description().c_str(), berror(saved_errno));
            return;
        }
        // A completed target allocation can resume a frame even on an idle QP.
        const bool resume_read = c->one_sided_enabled() &&
            c->_read_wakeup.exchange(false, butil::memory_order_acq_rel);
        if (cnt == 0 && !resume_read) {
            if (FLAGS_rdma_use_polling) {
                return;
            }

            if (!send) {
                // It's send cq's turn.
                send = true;
                cq = c->_resource->send_cq;
                continue;
            }
            // `recv_cq' and `send_cq' have been polled.
            if (!notified) {
                // Since RDMA only provides one shot event, we have to call the
                // notify function every time. Because there is a possibility
                // that the event arrives after the poll but before the notify,
                // we should re-poll the CQ once after the notify to check if
                // there is an available CQE.
                // The connection is already working in RDMA mode here, a
                // failed re-arm means no more CQ event will be reported,
                // which is fatal for this connection.
                if (c->ReqNotifyCq(true, true) != 0) {
                    return;
                }
                if (c->ReqNotifyCq(false, true) != 0) {
                    return;
                }
                notified = true;
                // Both CQs have just been re-armed, thus both of them must be
                // re-polled. Note that `cq' is `send_cq' here, so we have to
                // switch back to `recv_cq' explicitly. Otherwise only
                // `send_cq' would be re-polled, and a recv CQE arriving in
                // the window between the poll and the notify of `recv_cq'
                // would be left in the CQ without any following event
                // (one shot notification is not triggered by the CQE which
                // is already in the CQ before the arming), which stalls the
                // connection until the next CQE happens to come.
                send = false;
                cq = c->_resource->recv_cq;
                continue;
            }
            if (!m->MoreReadEvents(&progress)) {
                break;
            }

            if (c->GetAndAckEvents(s) != 0) {
                return;
            }

            // Restart polling from `recv_cq'.
            send = false;
            cq = c->_resource->recv_cq;
            notified = false;
            continue;
        }

        // Another batch needs the CQ. Dispatch the previous SEND now, even
        // if the new work consists only of credits or an allocation wakeup.
        InputMessageBase* deferred = last_msg.release();
        if (deferred != nullptr && !RdmaTransport::TryQueueMessage(deferred, 0)) {
            last_msg.reset(deferred);
        }
        if (cnt != 0) {
            notified = false;
        }

        ssize_t bytes = 0;
        for (int i = 0; i < cnt; ++i) {
            if (s->Failed() || c->_eof.load(butil::memory_order_acquire)) {
                return;
            }

            if (wc[i].status != IBV_WC_SUCCESS) {
                PLOG(WARNING) << "Fail to handle RDMA completion, error status("
                              << wc[i].status << "): " << s->description();
                s->SetFailed(ERDMA, "RDMA completion error(%d) from %s: %s",
                             wc[i].status, s->description().c_str(), berror(ERDMA));
                return;
            }

            ssize_t nr = c->HandleCompletion(wc[i]);
            if (nr < 0) {
                const int saved_errno = errno;
                PLOG(WARNING) << "Fail to handle RDMA completion: " << s->description();
                s->SetFailed(saved_errno, "Fail to handle rdma completion from %s: %s",
                             s->description().c_str(), berror(saved_errno));
                return;
            } else if (nr > 0) {
                bytes += nr;
            }
        }
        if (c->one_sided_enabled()) {
            if (s->Failed() || c->_eof.load(butil::memory_order_acquire)) {
                return;
            }
            // Partial frame headers and bytes waiting for target memory are
            // already socket activity. Decoding accounts their RPC bytes later.
            if (bytes != 0) {
                s->_last_readtime_us.store(butil::cpuwide_time_us(), butil::memory_order_relaxed);
            }
            const int rc = c->_read_session->Progress(resume_read, &batch);
            if (c->_eof.load(butil::memory_order_acquire)) {
                return;
            }
            if (rc != 0 ||
                ((!batch.parts.empty() || batch.new_bytes != 0 ||
                  batch.requires_message_boundary_at_end) &&
                 ep->Deliver(c, &batch, &last_msg) != 0)) {
                s->SetFailed(errno, "Failed to process RDMA READ frame on %s",
                             s->description().c_str());
                return;
            }
            continue;
        }
        // Send CQE has no messages to process.
        if (send) {
            continue;
        }

        // Just call PrcessNewMessage once for all of these CQEs.
        // Otherwise it may call too many bthread_flush to affect performance.
        if (ep->Deliver(c, &c->_received, bytes, &last_msg) < 0) {
            return;
        }
    }
}

void RqConnection::Debug(std::ostream& os, butil::StringPiece connector) const {
    os << "rdma_private_rq=ON"
       << connector << "rdma_negotiated_read_depth=" << _read_depth
       << connector << "rdma_sq_imm_window_size=" << _sq_imm_window_size
       << connector << "rdma_remote_rq_window_size=" << _remote_rq_window_size.load(butil::memory_order_relaxed)
       << connector << "rdma_sq_window_size=" << _sq_window_size.load(butil::memory_order_relaxed)
       << connector << "rdma_local_window_capacity=" << _local_window_capacity
       << connector << "rdma_remote_window_capacity=" << _remote_window_capacity
       << connector << "rdma_sbuf_head=" << _sq_current
       << connector << "rdma_sbuf_tail=" << _sq_sent
       << connector << "rdma_rbuf_head=" << _rq_received
       << connector << "rdma_unacked_rq_wr=" << _new_rq_wrs.load(butil::memory_order_relaxed)
       << connector << "rdma_received_ack=" << _accumulated_ack
       << connector << "rdma_unsolicited_sent=" << _unsolicited
       << connector << "rdma_unsignaled_sq_wr=" << _sq_unsignaled
       << connector << "rdma_pending_receive_bytes=" << _received.size();
}

int RqConnection::GlobalInitialize() {
    if (FLAGS_rdma_read_allocation_timeout_ms == 0) {
        LOG(ERROR) << "rdma_read_allocation_timeout_ms must be positive";
        errno = EINVAL;
        return -1;
    }
    g_rdma_resource_mutex = new bthread::Mutex;
    for (int i = 0; i < FLAGS_rdma_prepared_qp_cnt; ++i) {
        uint16_t size = FLAGS_rdma_prepared_qp_size;
        RdmaResource* res = AllocateQpCq(size, size,
                                         ReadQueueDepth(GetRdmaReadCapabilities(), size, size));
        if (!res) {
            return -1;
        }
        res->next = g_rdma_resource_list;
        g_rdma_resource_list = res;
    }

    if (FLAGS_rdma_use_polling) {
        _poller_groups = std::vector<PollerGroup>(FLAGS_task_group_ntags);
    }

    return 0;
}

void RqConnection::GlobalRelease() {
    if (g_rdma_resource_mutex) {
        BAIDU_SCOPED_LOCK(*g_rdma_resource_mutex);
        while (g_rdma_resource_list) {
            RdmaResource* res = g_rdma_resource_list;
            g_rdma_resource_list = g_rdma_resource_list->next;
            DeleteRdmaResource(res);
        }
    }
    // release polling mode at exit or call RqConnection::PollingModeRelease
    // explicitly
    if (FLAGS_rdma_use_polling) {
        for (size_t i = 0; i < _poller_groups.size(); ++i) {
            PollingModeRelease(i);
        }
    }
}

RqConnection::PollerGroup::PollerGroup()
    : pollers(FLAGS_rdma_poller_num)
    , state(UNINITIALIZED)
    , error(0)
    , running(false)
    , startup_result(bthread::butex_create_checked<butil::atomic<int>>()) {
    CHECK(startup_result);
    startup_result->store(PENDING, butil::memory_order_relaxed);
}

RqConnection::PollerGroup::~PollerGroup() {
    bthread::butex_destroy(startup_result);
}

std::vector<RqConnection::PollerGroup> RqConnection::_poller_groups;

#if defined(UNIT_TEST)
// Inject poller creation failures without requiring an RDMA device.
decltype(&bthread_start_background) g_start_rdma_poller_for_test =
    bthread_start_background;
std::function<void()> g_before_rdma_poller_start_for_test;
#endif

int RqConnection::PollingModeInitialize(bthread_tag_t tag,
                                        std::function<void()> callback,
                                        std::function<void()> init_fn,
                                        std::function<void()> release_fn) {
    if (!FLAGS_rdma_use_polling) {
        return 0;
    }
    if (tag < 0 || static_cast<size_t>(tag) >= _poller_groups.size()) {
        errno = EINVAL;
        return -1;
    }
    auto& group = _poller_groups[tag];
    BAIDU_SCOPED_LOCK(group.lifecycle_mutex);
    if (group.state == PollerGroup::STARTED) {
        return 0;
    }
    if (group.state == PollerGroup::FAILED ||
        group.state == PollerGroup::RELEASED) {
        errno = group.error;
        return -1;
    }
    auto& pollers = group.pollers;
    if (pollers.empty()) {
        group.state = PollerGroup::FAILED;
        group.error = EINVAL;
        errno = group.error;
        return -1;
    }
    struct FnArgs {
        Poller* poller;
        PollerGroup* group;
    };
    auto fn = [](void* p) -> void* {
        std::unique_ptr<FnArgs> args(static_cast<FnArgs*>(p));
        auto poller = args->poller;
        auto group = args->group;
        // Do not enter user callbacks until every poller has been created.
        // In particular, callbacks may wait for other pollers to initialize.
        while (group->startup_result->load(butil::memory_order_acquire) ==
               PollerGroup::PENDING) {
            bthread::butex_wait(group->startup_result, PollerGroup::PENDING,
                               nullptr);
        }
        if (group->startup_result->load(butil::memory_order_acquire) !=
            PollerGroup::SUCCEEDED) {
            return nullptr;
        }
        auto running = &group->running;
        std::unordered_set<SocketId> cq_sids;
        CqSidOp op;

        if (poller->init_fn) {
            poller->init_fn();
        }

        while (running->load(butil::memory_order_relaxed)) {
            while (poller->op_queue.Dequeue(op)) {
                if (op.type == CqSidOp::ADD) {
                    cq_sids.emplace(op.sid);
                } else if (op.type == CqSidOp::REMOVE) {
                    cq_sids.erase(op.sid);
                }
            }
            for (auto sid : cq_sids) {
                SocketUniquePtr s;
                if (Socket::Address(sid, &s) < 0) {
                    continue;
                }
                PollCq(s.get());
            }
            if (poller->callback) {
                poller->callback();
            }
            if (FLAGS_rdma_poller_yield) {
                bthread_yield();
            }
        }

        if (poller->release_fn) {
            poller->release_fn();
        }

        return nullptr;
    };
    int creation_error = 0;
    for (size_t i = 0; i < pollers.size(); ++i) {
        std::unique_ptr<FnArgs> args(
            new (std::nothrow) FnArgs{&pollers[i], &group});
        if (!args) {
            creation_error = ENOMEM;
            break;
        }
        auto attr = FLAGS_rdma_disable_bthread ? BTHREAD_ATTR_PTHREAD
                                               : BTHREAD_ATTR_NORMAL;
        attr.tag = tag;
        bthread_attr_set_name(&attr, "RdmaPolling");
        pollers[i].callback = callback;
        pollers[i].init_fn = init_fn;
        pollers[i].release_fn = release_fn;
#if defined(UNIT_TEST)
        if (g_before_rdma_poller_start_for_test) {
            g_before_rdma_poller_start_for_test();
        }
        const int rc = g_start_rdma_poller_for_test(
#else
        const int rc = bthread_start_background(
#endif
            &pollers[i].tid, &attr, fn, args.get());
        if (rc != 0) {
            pollers[i].tid = INVALID_BTHREAD;
            creation_error = rc;
            break;
        }
        args.release();
    }
    if (creation_error != 0) {
        group.state = PollerGroup::FAILED;
        group.error = creation_error;
        group.startup_result->store(PollerGroup::ABORTED,
                                    butil::memory_order_release);
        bthread::butex_wake_all(group.startup_result);
        for (auto& poller : pollers) {
            if (poller.tid != INVALID_BTHREAD) {
                bthread_join(poller.tid, nullptr);
                poller.tid = INVALID_BTHREAD;
            }
        }
        LOG(ERROR) << "Fail to start rdma polling bthread: "
                   << berror(creation_error);
        errno = creation_error;
        return -1;
    }
    group.running.store(true, butil::memory_order_relaxed);
    group.state = PollerGroup::STARTED;
    group.startup_result->store(PollerGroup::SUCCEEDED,
                                butil::memory_order_release);
    // Wake every waiter without switching to a poller while holding the
    // lifecycle mutex. A busy poller may never yield this worker back.
    bthread::butex_wake_except(group.startup_result, INVALID_BTHREAD);
    return 0;
}

void RqConnection::PollingModeRelease(bthread_tag_t tag) {
    if (!FLAGS_rdma_use_polling) {
        return;
    }
    if (tag < 0 || static_cast<size_t>(tag) >= _poller_groups.size()) {
        return;
    }
    auto& group = _poller_groups[tag];
    BAIDU_SCOPED_LOCK(group.lifecycle_mutex);
    // Preserve the original creation error, including after final shutdown.
    if (group.state == PollerGroup::FAILED ||
        group.state == PollerGroup::RELEASED) {
        return;
    }
    group.state = PollerGroup::RELEASED;
    group.error = ESHUTDOWN;
    group.running.store(false, butil::memory_order_relaxed);
    for (auto& poller : group.pollers) {
        if (poller.tid != INVALID_BTHREAD) {
            bthread_join(poller.tid, nullptr);
            poller.tid = INVALID_BTHREAD;
        }
    }
}

int RqConnection::PollerAddCqSid() {
    const SocketId cq_id = _cq_sid.load(butil::memory_order_relaxed);
    const auto tag = _socket->_io_event.bthread_tag();
    auto& group = _poller_groups[tag];
    BAIDU_SCOPED_LOCK(group.lifecycle_mutex);
    if (group.state != PollerGroup::STARTED) {
        errno = ESHUTDOWN;
        return -1;
    }

    _poller_tag = tag;
    const auto index = butil::fmix32(cq_id) % group.pollers.size();
    auto& poller = group.pollers[index];
    poller.op_queue.Enqueue(CqSidOp{cq_id, CqSidOp::ADD});
    return 0;
}

void RqConnection::PollerRemoveCqSid() {
    const SocketId cq_id = _cq_sid.load(butil::memory_order_relaxed);
    if (cq_id == INVALID_SOCKET_ID || _poller_tag == BTHREAD_TAG_INVALID) {
        return;
    }

    auto& pollers = _poller_groups[_poller_tag].pollers;
    auto index = butil::fmix32(cq_id) % pollers.size();
    auto& poller = pollers[index];
    poller.op_queue.Enqueue(CqSidOp{cq_id, CqSidOp::REMOVE});
    _poller_tag = BTHREAD_TAG_INVALID;
}

}  // namespace rdma
}  // namespace brpc
#endif  // BRPC_WITH_RDMA
