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
#include "brpc/rdma/read_session.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <mutex>
#include <utility>
#include <gflags/gflags.h>
#include "brpc/protocol.h"
#include "brpc/rdma/block_pool.h"
#include "brpc/rdma/rdma_helper.h"
#include "brpc/socket.h"
#include "brpc/versioned_ref_with_id.h"
#include "bthread/unstable.h"
#include "butil/containers/stack_container.h"
#include "butil/iobuf_inl.h"
#include "butil/object_pool.h"
#include "butil/sys_byteorder.h"
#include "butil/time.h"

namespace brpc {
namespace rdma {

DEFINE_uint32(rdma_read_segment_cost, 64 * 1024,
              "Sender allows 1 + ceil(bulk bytes / rdma_read_segment_cost) coalesced "
              "RDMA READ segments. Zero leaves only the negotiated segment limit");
DEFINE_int64(rdma_read_max_pending_inline_bytes, 64 * 1024 * 1024,
             "Maximum total inline bytes of READs waiting for target memory per QP. "
             "A non-positive value disables this limit");
DEFINE_uint32(rdma_read_allocation_timeout_ms, 30000,
              "Maximum queue time for a READ target allocation before refusing that receive");

extern uint32_t g_rdma_recv_block_size;

namespace {
// SQ wr_id tag for the signaled tail WR of each PostTransferSlice() batch.
// Completions arrive in FIFO SQ order and pop _posted_batches.front().
constexpr uint64_t READ_BATCH_WR = UINT64_C(1) << 63;

void ReturnReceiveSlot(ReceiveSlot* slot) {
    if (slot == nullptr) {
        return;
    }
    slot->target.clear();
    std::vector<RemoteReadSegment>().swap(slot->remote);
    slot->pending_alloc = ReadTargetFuture();
    slot->transfer_id = 0;
    slot->inline_size = 0;
    slot->bulk_size = 0;
    slot->deadline_us = 0;
    slot->waiting_it = std::list<std::shared_ptr<ReceiveSlot>>::iterator();
    slot->waiting_for_alloc = false;
    slot->inline_dispatched = false;
    butil::return_object(slot);
}
}  // namespace

std::shared_ptr<ReceiveSlot> ReceiveSlot::Create() {
    ReceiveSlot* slot = butil::get_object<ReceiveSlot>();
    if (slot == nullptr) {
        return nullptr;
    }
    if (!slot->Init()) {
        butil::return_object(slot);
        return nullptr;
    }
    return std::shared_ptr<ReceiveSlot>(slot, ReturnReceiveSlot);
}

uint32_t RqConnection::ReadSession::ControlSlot::local_key() const {
    butil::StringPiece block = backing_block(0);
    uint32_t lkey = 0;
    if (!block.empty()) {
        GetPoolLKey(block.data(), block.size(), &lkey);
    }
    return lkey;
}

RqConnection::ReadSession::ReadSession(RqConnection& rq, ReceiveAllocatorConfig config,
                                       uint32_t min_size, uint32_t max_size,
                                       uint32_t max_segments)
    : _rq(rq)
    , _allocator(std::move(config.allocator))
    , _local_read_max_size(config.max_bytes)
    , _remote_read_min_size(min_size)
    , _remote_read_max_size(MaxReadBulkSize(max_size))
    , _remote_max_read_segments(max_segments) {}

RqConnection::ReadSession::~ReadSession() {
    CancelAllocTimer();
    if (_failure_id != INVALID_BTHREAD_ID && bthread_id_lock(_failure_id, nullptr) == 0) {
        bthread_id_unlock_and_destroy(_failure_id);
    }
}

int RqConnection::ReadSession::WatchSocketFailure() {
    int rc = bthread_id_create(&_failure_id, this, [](bthread_id_t id, void* arg, int error) {
        if (error == 0) {
            error = EFAILEDSOCKET;
        }
        static_cast<ReadSession*>(arg)->Fail(error);
        bthread_id_unlock_and_destroy(id);
        return error;
    });
    if (rc != 0) {
        LOG(ERROR) << "Fail to create bthread_id for RDMA READ failure watcher: " << berror(rc);
        return rc;
    }
    CHECK_EQ(0, bthread_id_trylock(_failure_id, nullptr));
    _rq._socket->NotifyOnFailed(_failure_id);
    return bthread_id_unlock(_failure_id);
}

int RqConnection::ReadSession::SetupWrite(size_t bulk_size, butil::IOBuf* data) {
    ReadFrame frame;
    if (!SelectReadSuffix(*data, bulk_size, _remote_read_min_size,
                          _remote_read_max_size, FLAGS_rdma_read_segment_cost,
                          _remote_max_read_segments, &frame)) {
        return 0;
    }
    if (_failure_code.load(butil::memory_order_acquire) != 0) {
        return EPIPE;
    }
    butil::ResourceId<PublicationSlot> index;
    PublicationSlot* slot = butil::get_resource(&index);
    if (slot == nullptr) {
        return ENOMEM;
    }
    if (index.value > UINT32_MAX) {
        butil::return_resource(index);
        return EOVERFLOW;
    }
    slot->source.clear();
    uint32_t prev_ver = slot->version.load(butil::memory_order_relaxed);
    // Odd versions represent live publications; wrap past 0/UINT32_MAX cleanly to 1.
    uint32_t version = (prev_ver >= UINT32_MAX - 1) ? 1u : (prev_ver + 1u);
    if ((version & 1u) == 0) {
        ++version;
    }
    frame.transfer_id = MakeVRefId(version, index);
    butil::IOBuf wire;
    int rc = AppendReadFrameHeader(frame, &wire);
    if (rc != 0) {
        butil::return_resource(index);
        return rc;
    }

    // Amortized O(1) 2-step cursor GC: avoids periodic O(N) std::remove_if spikes;
    // capacity stabilizes near historical peak concurrency and shrinks by 1 per
    // subsequent write after a burst drains.
    for (int step = 0; step < 2 && !_publication_ids.empty(); ++step) {
        if (_pub_gc_cursor >= _publication_ids.size()) {
            _pub_gc_cursor = 0;
        }
        if (FindPublication(_publication_ids[_pub_gc_cursor]) == nullptr) {
            _publication_ids[_pub_gc_cursor] = _publication_ids.back();
            _publication_ids.pop_back();
        } else {
            ++_pub_gc_cursor;
        }
    }
    _publication_ids.push_back(frame.transfer_id);

    data->cutn(&wire, frame.inline_size);
    slot->source.swap(*data);
    // Socket adds only the inline `wire` bytes remaining in `*data` after
    // SetupWrite(); charge the detached READ source here until ReleasePublication
    // or CancelPendingWorkBeforeFence deducts it via CancelUnwrittenBytes().
    _rq._socket->_unwritten_bytes.fetch_add(bulk_size, butil::memory_order_relaxed);
    slot->owner.store(this, butil::memory_order_relaxed);
    slot->version.store(version, butil::memory_order_release);
    data->swap(wire);
    return 0;
}

RqConnection::ReadSession::PublicationSlot*
RqConnection::ReadSession::FindPublication(uint64_t id) const {
    uint32_t version = VersionOfVRefId(id);
    if ((version & 1u) == 0) {
        return nullptr;
    }
    PublicationSlot* slot = butil::address_resource(SlotOfVRefId<PublicationSlot>(id));
    if (slot != nullptr && slot->version.load(butil::memory_order_acquire) == version &&
        slot->owner.load(butil::memory_order_relaxed) == this) {
        return slot;
    }
    return nullptr;
}

void RqConnection::ReadSession::ReturnPublication(uint64_t id, PublicationSlot* slot) {
    butil::IOBuf released;
    released.swap(slot->source);
    slot->owner.store(nullptr, butil::memory_order_relaxed);
    butil::return_resource(SlotOfVRefId<PublicationSlot>(id));
}

int RqConnection::ReadSession::HandleReadResults(uint32_t kind, const void* data, size_t bytes) {
    if (kind != READ_DONE_IMM && kind != READ_REJECTED_IMM) {
        errno = EPROTO;
        return -1;
    }
    size_t record_size = ReadResultSize(kind);
    if (bytes == 0 || bytes % record_size != 0) {
        errno = EPROTO;
        return -1;
    }
    auto record = static_cast<const char*>(data);
    for (size_t offset = 0; offset < bytes; offset += record_size) {
        uint64_t id;
        memcpy(&id, record + offset, sizeof(id));
        uint32_t error = 0;
        if (kind == READ_REJECTED_IMM) {
            memcpy(&error, record + offset + sizeof(id), sizeof(error));
            error = butil::NetToHost32(error);
            if (error == 0 || error > INT_MAX) {
                errno = EPROTO;
                return -1;
            }
        }
        if (ReleasePublication(butil::NetToHost64(id), static_cast<int>(error)) != 0) {
            return -1;
        }
    }
    return 0;
}

int RqConnection::ReadSession::ReleasePublication(uint64_t id, int peer_error) {
    PublicationSlot* slot = FindPublication(id);
    uint32_t version = VersionOfVRefId(id);
    if (slot == nullptr || !slot->version.compare_exchange_strong(version, version + 1,
                                                                  butil::memory_order_acq_rel)) {
        errno = EPROTO;
        return -1;
    }
    _rq._socket->CancelUnwrittenBytes(slot->source.size());
    ReturnPublication(id, slot);
    if (peer_error != 0) {
        LOG_EVERY_SECOND(WARNING) << "Peer rejected RDMA READ on " << *_rq._socket
                                  << ", transfer_id=" << id << ", errno=" << peer_error
                                  << " (" << berror(peer_error) << ')';
    }
    return 0;
}

void RqConnection::ReadSession::OnAllocTimer(void* raw) {
    std::unique_ptr<std::weak_ptr<RqConnection>> arg(
        static_cast<std::weak_ptr<RqConnection>*>(raw));
    std::shared_ptr<RqConnection> rq = arg->lock();
    if (rq == nullptr || rq->_closed.load(butil::memory_order_acquire) ||
        rq->_read_session == nullptr) {
        return;
    }
    rq->_read_session->_timer_fired.store(true, butil::memory_order_release);
    rq->_read_wakeup.store(true, butil::memory_order_release);
    rq->ScheduleReadProgress();
}

int RqConnection::ReadSession::ArmAllocTimer(int64_t now_us, int64_t deadline_us) {
    if (_has_alloc_timer && !_timer_fired.load(butil::memory_order_acquire) &&
        now_us < _armed_deadline_us && _armed_deadline_us <= deadline_us) {
        return 0;
    }
    CancelAllocTimer();
    auto arg = new std::weak_ptr<RqConnection>(_rq.shared_from_this());
    _timer_fired.store(false, butil::memory_order_relaxed);
    int rc = bthread_timer_add(&_alloc_timer, butil::microseconds_to_timespec(deadline_us),
                               OnAllocTimer, arg);
    if (rc != 0) {
        delete arg;
        LOG_EVERY_SECOND(ERROR) << "Fail to add RDMA READ allocation timer: " << berror(rc);
        return rc;
    }
    _alloc_timer_arg = arg;
    _armed_deadline_us = deadline_us;
    _has_alloc_timer = true;
    return 0;
}

void RqConnection::ReadSession::CancelAllocTimer() {
    if (!_has_alloc_timer) {
        return;
    }
    // bthread_timer_del returns 0 iff unscheduled before running (we still own
    // _alloc_timer_arg); 1 or EINVAL means OnAllocTimer owns and deletes it.
    if (bthread_timer_del(_alloc_timer) == 0) {
        delete _alloc_timer_arg;
    }
    _alloc_timer_arg = nullptr;
    _has_alloc_timer = false;
    _armed_deadline_us = 0;
}

int RqConnection::ReadSession::Admit(ReadFrame* frame, bool* queued) {
    if (_allocator == nullptr) {
        return EINVAL;
    }
    if (frame->bulk_size > _local_read_max_size) {
        return EPROTO;
    }
    {
        std::lock_guard<butil::Mutex> lock(_mutex);
        if (_failure_code.load(butil::memory_order_relaxed) != 0) {
            return EPIPE;
        }
        if (_receives.seek(frame->transfer_id) != nullptr) {
            return EPROTO;
        }
    }

    std::shared_ptr<ReceiveSlot> slot = ReceiveSlot::Create();
    if (slot == nullptr) {
        return ENOMEM;
    }
    slot->transfer_id = frame->transfer_id;
    slot->inline_size = frame->inline_size;
    slot->bulk_size = frame->bulk_size;
    slot->rpc_header = frame->rpc_header;

    ReadTargetFuture future = _allocator->Allocate(slot->bulk_size, _rq._sid);
    int immediate_rc = 0;
    ReadTarget immediate_target;
    // Consume any already-resolved result (inline fast path or an async future
    // fulfilled before Allocate() returned) before checking pending-inline budget
    // so ready targets and specific allocator errors are not overridden by ENOBUFS.
    bool immediate = future.TryTake(&immediate_target, &immediate_rc);
    if (!immediate) {
        int64_t max_pending = FLAGS_rdma_read_max_pending_inline_bytes;
        if (max_pending > 0) {
            auto limit = static_cast<uint64_t>(max_pending);
            if (_pending_inline_bytes > limit ||
                frame->inline_size > limit - _pending_inline_bytes) {
                future.Cancel();
                immediate = true;
                immediate_rc = ENOBUFS;
            }
        }
    }
    if (!immediate) {
        slot->pending_alloc = std::move(future);
    }

    int publish_err = 0;
    {
        std::lock_guard<butil::Mutex> lock(_mutex);
        if (_failure_code.load(butil::memory_order_relaxed) != 0) {
            publish_err = EPIPE;
        } else if (_receives.seek(frame->transfer_id) != nullptr) {
            publish_err = EPROTO;
        } else {
            _receives[frame->transfer_id] = slot;
        }
    }
    if (publish_err != 0) {
        slot->pending_alloc.Cancel();
        return publish_err;
    }

    _current_receive = slot;
    _current_bulk_size = frame->bulk_size;
    _current_refusal_error = 0;
    _current_rpc_header = frame->rpc_header;
    _current_is_read = true;

    if (!immediate) {
        slot->remote = std::move(frame->segments);
        slot->waiting_for_alloc = true;
        const uint32_t timeout_ms = std::max<uint32_t>(1, FLAGS_rdma_read_allocation_timeout_ms);
        int64_t deadline_us = butil::gettimeofday_us() + int64_t(timeout_ms) * 1000;
        // Deadlines are monotonic because timeout_ms is not reloadable at runtime;
        // clamp against backward wall-clock jumps to preserve the list invariant.
        if (!_waiting_allocs.empty() && deadline_us < _waiting_allocs.back()->deadline_us) {
            deadline_us = _waiting_allocs.back()->deadline_us;
        }
        slot->deadline_us = deadline_us;
        _waiting_allocs.push_back(slot);
        slot->waiting_it = std::prev(_waiting_allocs.end());
        ++_pending_alloc_count;
        _pending_inline_bytes += slot->inline_size;
        *queued = true;

        std::weak_ptr<RqConnection> weak_rq = _rq.shared_from_this();
        std::weak_ptr<ReceiveSlot> weak_slot = slot;
        slot->pending_alloc.OnReady([weak_rq, weak_slot]() {
            std::shared_ptr<RqConnection> rq = weak_rq.lock();
            std::shared_ptr<ReceiveSlot> ready_slot = weak_slot.lock();
            if (rq == nullptr || ready_slot == nullptr || rq->_read_session == nullptr) {
                return;
            }
            ReadSession* session = rq->_read_session.get();
            bool pushed = false;
            {
                std::lock_guard<butil::Mutex> lock(session->_mutex);
                if (session->_failure_code.load(butil::memory_order_relaxed) == 0) {
                    session->_ready_slots.push_back(ready_slot);
                    pushed = true;
                }
            }
            if (pushed) {
                rq->_read_wakeup.store(true, butil::memory_order_release);
                rq->ScheduleReadProgress();
            } else {
                ready_slot->pending_alloc.Cancel();
            }
        });
        return 0;
    }

    if (immediate_rc == 0) {
        slot->remote = std::move(frame->segments);
    }
    return ApplyAllocationResult(slot.get(), immediate_rc,
                                 immediate_rc == 0 ? &immediate_target : nullptr, nullptr);
}

int RqConnection::ReadSession::DrainAllocations(size_t* new_bytes) {
    std::vector<std::shared_ptr<ReceiveSlot>> ready_slots;
    {
        std::lock_guard<butil::Mutex> lock(_mutex);
        if (_failure_code.load(butil::memory_order_relaxed) != 0) {
            errno = EPIPE;
            return -1;
        }
        ready_slots.swap(_ready_slots);
    }

    for (std::shared_ptr<ReceiveSlot>& slot : ready_slots) {
        if (slot == nullptr || !slot->waiting_for_alloc ||
            _failure_code.load(butil::memory_order_acquire) != 0) {
            if (slot != nullptr) {
                slot->pending_alloc.Cancel();
            }
            continue;
        }

        slot->waiting_for_alloc = false;
        _waiting_allocs.erase(slot->waiting_it);
        slot->waiting_it = std::list<std::shared_ptr<ReceiveSlot>>::iterator();
        --_pending_alloc_count;
        _pending_inline_bytes -= slot->inline_size;
        int64_t deadline_us = std::exchange(slot->deadline_us, 0);

        ReadTarget target;
        int refusal_error = slot->pending_alloc.TakeAsync(&target);
        if (refusal_error == ECANCELED &&
            _failure_code.load(butil::memory_order_acquire) != 0) {
            target.clear();
            continue;
        }
        if (butil::gettimeofday_us() >= deadline_us) {
            target.clear();
            refusal_error = ENOBUFS;
        }
        int rc = ApplyAllocationResult(slot.get(), refusal_error,
                                       refusal_error == 0 ? &target : nullptr, new_bytes);
        if (rc != 0) {
            errno = rc;
            return -1;
        }
    }

    const int64_t now_us = butil::gettimeofday_us();
    while (!_waiting_allocs.empty()) {
        std::shared_ptr<ReceiveSlot>& front = _waiting_allocs.front();
        if (now_us < front->deadline_us) {
            int trc = ArmAllocTimer(now_us, front->deadline_us);
            if (trc != 0) {
                errno = trc;
                return -1;
            }
            return 0;
        }
        std::shared_ptr<ReceiveSlot> expired = std::move(front);
        _waiting_allocs.pop_front();
        expired->waiting_for_alloc = false;
        expired->waiting_it = std::list<std::shared_ptr<ReceiveSlot>>::iterator();
        expired->deadline_us = 0;
        --_pending_alloc_count;
        _pending_inline_bytes -= expired->inline_size;
        expired->pending_alloc.Cancel();
        int rc = ApplyAllocationResult(expired.get(), ENOBUFS, nullptr, new_bytes);
        if (rc != 0) {
            errno = rc;
            return -1;
        }
    }

    // Keep an unfired timer armed across brief empty gaps so back-to-back
    // async allocations reuse it without churning TimerThread tasks.
    if (_has_alloc_timer && _timer_fired.load(butil::memory_order_acquire)) {
        CancelAllocTimer();
    }
    return 0;
}

void RqConnection::ReadSession::EraseReceive(uint64_t transfer_id) {
    std::shared_ptr<ReceiveSlot> erased;
    {
        std::lock_guard<butil::Mutex> lock(_mutex);
        _receives.erase(transfer_id, &erased);
    }
}

void RqConnection::ReadSession::FailUnpostedReceive(ReceiveSlot* slot) {
    slot->Signal(ReceiveSlot::SLOT_FAILED);
    EraseReceive(slot->transfer_id);
    if (_current_receive.get() == slot) {
        _current_receive.reset();
    }
}

int RqConnection::ReadSession::ApplyAllocationResult(
        ReceiveSlot* slot, int refusal_error, ReadTarget* target, size_t* new_bytes) {
    if (_failure_code.load(butil::memory_order_acquire) != 0) {
        return EPIPE;
    }
    if (refusal_error != 0) {
        slot->allocation_error = refusal_error;
        if (_current_receive.get() == slot) {
            _current_refusal_error = refusal_error;
        }
        _pending_read_results.push_back({slot->transfer_id, refusal_error});
        slot->Signal(ReceiveSlot::SLOT_READY);
        EraseReceive(slot->transfer_id);  // No DMA was posted.
        return 0;
    }

    if (target == nullptr || target->size() != slot->bulk_size) {
        FailUnpostedReceive(slot);
        return EINVAL;
    }
    size_t blocks = target->segment_count();
    butil::StackVector<ibv_sge, 16> local;
    if (blocks > 16) {
        local->reserve(blocks);
    }
    for (size_t i = 0; i < blocks; ++i) {
        ReadTarget::Segment seg = target->SegmentAt(i);
        if (seg.data == nullptr) {
            FailUnpostedReceive(slot);
            return EINVAL;
        }
        local->push_back({reinterpret_cast<uintptr_t>(seg.data), seg.length, seg.lkey});
    }
    target->MoveTo(&slot->target);
    if (SubmitRead(slot->transfer_id, std::move(slot->remote),
                   local->data(), local->size()) != 0) {
        return errno;
    }
    if (new_bytes != nullptr && slot->inline_dispatched) {
        *new_bytes += slot->bulk_size;
    }
    return 0;
}

int RqConnection::ReadSession::PostTransferSlice(
        uint64_t transfer_id, RemoteReadSegment* remote, size_t remote_count, size_t* remote_idx,
        ibv_sge* local, size_t local_count, size_t* local_idx, size_t* available) {
    uint32_t max_sge = _rq._resource->max_read_sge;
    butil::StackVector<ibv_send_wr, 8> wrs;
    butil::StackVector<ibv_sge, 256> sges;
    while (wrs->size() < *available && *remote_idx < remote_count) {
        RemoteReadSegment& rem = remote[*remote_idx];
        wrs->emplace_back();
        ibv_send_wr& wr = wrs->back();
        wr.wr_id = READ_BATCH_WR;
        wr.opcode = IBV_WR_RDMA_READ;
        wr.wr.rdma.remote_addr = rem.address;
        wr.wr.rdma.rkey = rem.rkey;
        uint32_t limit = std::min(rem.length, _rq._resource->max_read_message_size);
        uint32_t wr_bytes = 0;
        while (wr_bytes < limit && static_cast<uint32_t>(wr.num_sge) < max_sge &&
               *local_idx < local_count) {
            ibv_sge& loc = local[*local_idx];
            uint32_t n = std::min(limit - wr_bytes, loc.length);
            sges->push_back({loc.addr, n, loc.lkey});
            ++wr.num_sge;
            wr_bytes += n;
            loc.length -= n;
            if (loc.length == 0) {
                ++(*local_idx);
            } else {
                loc.addr += n;
            }
        }
        rem.length -= wr_bytes;
        if (rem.length == 0) {
            ++(*remote_idx);
        } else {
            rem.address += wr_bytes;
        }
    }
    ibv_sge* sg = sges->data();
    for (ibv_send_wr& wr : wrs.container()) {
        wr.sg_list = sg;
        sg += wr.num_sge;
        wr.next = &wr + 1;
    }
    wrs->back().next = nullptr;
    wrs->back().send_flags = IBV_SEND_SIGNALED;
    ibv_send_wr* bad = nullptr;
    int rc = ibv_post_send(_rq._resource->qp, wrs->data(), &bad);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    uint64_t completed = (*remote_idx == remote_count) ? transfer_id : 0;
    auto nwr = static_cast<uint32_t>(wrs->size());
    _posted_batches.push_back({completed, nwr});
    _read_inflight += nwr;
    *available -= nwr;
    return 0;
}

int RqConnection::ReadSession::SubmitRead(uint64_t transfer_id,
                                          std::vector<RemoteReadSegment> remote,
                                          ibv_sge* local, size_t local_count) {
    if (transfer_id == 0 || remote.empty() || local == nullptr || local_count == 0) {
        errno = EINVAL;
        return -1;
    }
    uint64_t remote_bytes = 0;
    uint64_t local_bytes = 0;
    for (const RemoteReadSegment& segment : remote) {
        if (segment.length == 0 || segment.length - 1 > UINT64_MAX - segment.address) {
            errno = EPROTO;
            return -1;
        }
        remote_bytes += segment.length;
    }
    for (size_t i = 0; i < local_count; ++i) {
        const ibv_sge& segment = local[i];
        if (segment.length == 0 || segment.length - 1 > UINT64_MAX - segment.addr) {
            errno = EINVAL;
            return -1;
        }
        local_bytes += segment.length;
    }
    if (remote_bytes != local_bytes) {
        errno = EPROTO;
        return -1;
    }

    size_t remote_idx = 0;
    size_t local_idx = 0;
    if (_pending_reads.empty() && _read_inflight < _rq._read_depth) {
        size_t available = _rq._read_depth - _read_inflight;
        if (PostTransferSlice(transfer_id, remote.data(), remote.size(), &remote_idx,
                              local, local_count, &local_idx, &available) != 0) {
            return -1;
        }
        if (remote_idx == remote.size()) {
            return 0;
        }
    }
    Transfer pending;
    pending.transfer_id = transfer_id;
    pending.remote = std::move(remote);
    pending.local.assign(local + local_idx, local + local_count);
    pending.remote_index = remote_idx;
    pending.local_index = 0;
    _pending_reads.push_back(std::move(pending));
    return PostPendingReads();
}

int RqConnection::ReadSession::PostPendingReads() {
    if (_pending_reads.empty() || _read_inflight >= _rq._read_depth) {
        return 0;
    }
    size_t available = _rq._read_depth - _read_inflight;
    do {
        Transfer& transfer = _pending_reads.front();
        if (PostTransferSlice(transfer.transfer_id, transfer.remote.data(), transfer.remote.size(),
                              &transfer.remote_index, transfer.local.data(), transfer.local.size(),
                              &transfer.local_index, &available) != 0) {
            return -1;
        }
        if (transfer.remote_index == transfer.remote.size()) {
            _pending_reads.pop_front();
        }
    } while (available != 0 && !_pending_reads.empty());
    return 0;
}

int RqConnection::ReadSession::CompleteReadBatch(uint64_t wr_id) {
    if (wr_id != READ_BATCH_WR || _posted_batches.empty()) {
        errno = EPROTO;
        return -1;
    }
    Batch batch = _posted_batches.front();
    _posted_batches.pop_front();
    _read_inflight -= batch.count;
    if (batch.completed_transfer_id != 0) {
        std::shared_ptr<ReceiveSlot> slot;
        {
            std::lock_guard<butil::Mutex> lock(_mutex);
            if (_receives.erase(batch.completed_transfer_id, &slot) == 0 || slot == nullptr) {
                errno = EPROTO;
                return -1;
            }
        }
        uint64_t wire_id = slot->transfer_id;
        slot->Signal(ReceiveSlot::SLOT_READY);
        _pending_read_results.push_back({wire_id, 0});
    }
    return PostPendingReads();
}

ssize_t RqConnection::ReadSession::SendReadResults(const ReadResult* results, size_t count) {
    if (count == 0 || _remote_control_credits == 0) {
        return 0;
    }
    size_t slot = 0;
    while (slot < MAX_CONTROL_SLOTS && _control_slots[slot].busy) {
        ++slot;
    }
    if (slot == MAX_CONTROL_SLOTS) {
        return 0;
    }
    bool rejected = results[0].error != 0;
    uint32_t kind = rejected ? READ_REJECTED_IMM : READ_DONE_IMM;
    size_t record_size = ReadResultSize(kind);
    size_t block_size = std::min(_rq._remote_recv_block_size, g_rdma_recv_block_size);
    size_t limit = std::min(count, block_size / record_size);
    if (limit == 0) {
        errno = EMSGSIZE;
        return -1;
    }
    size_t n = 1;
    while (n < limit && (results[n].error != 0) == rejected) {
        ++n;
    }
    uint32_t bytes = n * record_size;
    ControlSlot& payload = _control_slots[slot];
    if (payload.size() < bytes) {
        payload.clear();
        butil::IOBufAsZeroCopyOutputStream stream(&payload, bytes + IOBUF_BLOCK_HEADER_LEN);
        void* data = nullptr;
        int size = 0;
        if (!stream.Next(&data, &size)) {
            errno = ENOMEM;
            return -1;
        }
    }
    auto data = const_cast<char*>(payload.backing_block(0).data());
    for (size_t i = 0; i < n; ++i) {
        char* record = data + i * record_size;
        uint64_t id = butil::HostToNet64(results[i].id);
        memcpy(record, &id, sizeof(id));
        if (rejected) {
            uint32_t error = butil::HostToNet32(results[i].error);
            memcpy(record + sizeof(id), &error, sizeof(error));
        }
    }
    ibv_sge sge{};
    sge.addr = reinterpret_cast<uintptr_t>(data);
    sge.length = bytes;
    sge.lkey = payload.local_key();
    ibv_send_wr wr{};
    wr.sg_list = &sge;
    wr.num_sge = 1;
    wr.wr_id = READ_CONTROL_WR | slot;
    wr.opcode = IBV_WR_SEND_WITH_IMM;
    wr.imm_data = butil::HostToNet32(kind | _rq.TakeCredits());
    wr.send_flags = IBV_SEND_SOLICITED | IBV_SEND_SIGNALED;
    if (bytes <= _rq._resource->max_inline_data) {
        wr.send_flags |= IBV_SEND_INLINE;
    }
    ibv_send_wr* bad = nullptr;
    int rc = ibv_post_send(_rq._resource->qp, &wr, &bad);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    payload.busy = true;
    --_remote_control_credits;
    return n;
}

int RqConnection::ReadSession::CompleteReadControlSend(uint64_t wr_id) {
    uint64_t slot = wr_id ^ READ_CONTROL_WR;
    if (slot >= MAX_CONTROL_SLOTS || !_control_slots[slot].busy) {
        errno = EPROTO;
        return -1;
    }
    _control_slots[slot].busy = false;
    return 0;
}

int RqConnection::ReadSession::FlushReadResults() {
    size_t sent = 0;
    ssize_t n = 0;
    while (sent < _pending_read_results.size()) {
        n = SendReadResults(_pending_read_results.data() + sent,
                            _pending_read_results.size() - sent);
        if (n <= 0) {
            break;
        }
        sent += n;
    }
    _pending_read_results.erase(_pending_read_results.begin(),
                                _pending_read_results.begin() + sent);
    return n < 0 ? -1 : 0;
}

int RqConnection::ReadSession::Progress(bool allocations_ready, ReadInputBatch* batch) {
    batch->parts.clear();
    batch->new_bytes = 0;
    batch->requires_message_boundary_at_end = false;
    if (FlushReadResults() != 0) {
        return -1;
    }
    if (allocations_ready && DrainAllocations(&batch->new_bytes) != 0) {
        return -1;
    }
    bool queued = false;
    if (DecodeFrames(&_rq._received, batch, &queued) != 0 ||
        (queued && DrainAllocations(&batch->new_bytes) != 0) ||
        (!_pending_read_results.empty() && FlushReadResults() != 0)) {
        return -1;
    }
    if (!_waiting_for_control && _held_data_credits != 0) {
        _rq._new_rq_wrs.fetch_add(_held_data_credits, butil::memory_order_relaxed);
        _held_data_credits = 0;
    }
    return _rq.SendAck(0);
}

int RqConnection::ReadSession::DecodeFrames(butil::IOBuf* wire, ReadInputBatch* batch,
                                            bool* queued) {
    for (;;) {
        if (_inline_left == 0) {
            if (_waiting_for_control && _pending_read_results.size() >= MAX_PENDING_RESULTS) {
                batch->requires_message_boundary_at_end = true;
                return 0;
            }
            _waiting_for_control = false;
            ReadFrame frame;
            int rc = ParseReadFrameHeader(*wire, RDMA_READ_MAX_SEGMENTS,
                                          FLAGS_max_body_size, &frame);
            if (rc == EAGAIN) {
                return 0;
            }
            if (rc != 0) {
                errno = rc;
                return -1;
            }
            _current_is_read = false;
            if (frame.bulk_size != 0) {
                if (_pending_read_results.size() >= MAX_PENDING_RESULTS) {
                    if (FlushReadResults() != 0) {
                        return -1;
                    }
                    if (_pending_read_results.size() >= MAX_PENDING_RESULTS) {
                        _waiting_for_control = true;
                        batch->requires_message_boundary_at_end = true;
                        return 0;
                    }
                }
                rc = Admit(&frame, queued);
                if (rc != 0) {
                    errno = rc;
                    return -1;
                }
                wire->pop_front(frame.header_size);
            }
            _inline_left = frame.inline_size;
        }

        if (!_current_is_read) {
            size_t n = std::min(_inline_left, wire->size());
            if (n != 0) {
                if (batch->parts.empty() || batch->parts.back().IsRead()) {
                    batch->parts.emplace_back();
                }
                wire->cutn(&batch->parts.back().data, n);
                batch->new_bytes += n;
                _inline_left -= n;
            }
            if (_inline_left != 0) {
                return 0;
            }
            continue;
        }

        // Account newly arrived inline bytes incrementally across passes while
        // waiting for the full inline prefix before emitting the ReadInputPart.
        ReceiveSlot* live_slot = _current_receive.get();
        size_t full_inline = live_slot != nullptr ? live_slot->inline_size : _inline_left;
        size_t already_counted = full_inline - _inline_left;
        size_t available = std::min(full_inline, wire->size());
        if (available < full_inline) {
            batch->new_bytes += available - already_counted;
            _inline_left = full_inline - available;
            batch->requires_message_boundary_at_end = true;
            return 0;
        }

        batch->parts.emplace_back();
        ReadInputPart& part = batch->parts.back();
        wire->cutn(&part.data, full_inline);
        part.bulk_size = _current_bulk_size;
        part.rpc_header = _current_rpc_header;
        part.allocation_error = _current_refusal_error;
        if (live_slot != nullptr) {
            // Re-read slot->allocation_error in case an earlier DrainAllocations refused it.
            part.allocation_error = live_slot->allocation_error;
            live_slot->inline_dispatched = true;
            if (part.allocation_error == 0 && !live_slot->waiting_for_alloc) {
                batch->new_bytes += part.bulk_size;
            }
        }
        if (part.allocation_error != 0) {
            _current_receive.reset();
        } else {
            part.handle = ReadReceiveHandle(std::move(_current_receive));
        }
        batch->new_bytes += _inline_left;
        _inline_left = 0;
        _current_is_read = false;
    }
}

void RqConnection::ReadSession::Fail(int error) {
    if (error == 0) {
        error = EFAILEDSOCKET;
    }
    std::vector<std::shared_ptr<ReceiveSlot>> active;
    std::vector<std::shared_ptr<ReceiveSlot>> ready;
    {
        std::lock_guard<butil::Mutex> lock(_mutex);
        if (_failure_code.load(butil::memory_order_relaxed) != 0) {
            return;
        }
        _failure_code.store(error, butil::memory_order_release);
        active.reserve(_receives.size());
        for (ReceiveMap::iterator it = _receives.begin(); it != _receives.end(); ++it) {
            active.push_back(it->second);
        }
        ready.swap(_ready_slots);
    }
    // Wake blocked consumers, cancel queued waits, and release any unposted
    // grants immediately so a failed connection whose Close() is delayed by
    // live Socket refs cannot hold target pages or block healthy connections.
    // Wake all blocked consumers before invoking allocator OnCancel hooks so a
    // custom OnCancel callback cannot deadlock waiting for another slot's consumer.
    for (const std::shared_ptr<ReceiveSlot>& slot : active) {
        slot->Signal(ReceiveSlot::SLOT_FAILED);
    }
    for (const std::shared_ptr<ReceiveSlot>& slot : active) {
        slot->pending_alloc.Cancel();
    }
    ready.clear();
}

void RqConnection::ReadSession::CancelPendingWorkBeforeFence() {
    CancelAllocTimer();
    _current_receive.reset();

    std::list<std::shared_ptr<ReceiveSlot>> waiting;
    waiting.swap(_waiting_allocs);
    _pending_alloc_count = 0;
    _pending_inline_bytes = 0;

    std::vector<std::shared_ptr<ReceiveSlot>> to_cancel;
    std::vector<std::shared_ptr<ReceiveSlot>> ready;
    {
        std::lock_guard<butil::Mutex> lock(_mutex);
        for (std::shared_ptr<ReceiveSlot>& slot : waiting) {
            if (slot != nullptr && slot->waiting_for_alloc) {
                slot->waiting_for_alloc = false;
                slot->waiting_it = std::list<std::shared_ptr<ReceiveSlot>>::iterator();
                slot->deadline_us = 0;
                // No DMA was posted for a queued allocation, so release it before QP fence.
                _receives.erase(slot->transfer_id);
                to_cancel.push_back(std::move(slot));
            }
        }
        ready.swap(_ready_slots);
        for (std::shared_ptr<ReceiveSlot>& slot : ready) {
            if (slot != nullptr && slot->waiting_for_alloc) {
                slot->waiting_for_alloc = false;
                _receives.erase(slot->transfer_id);
                to_cancel.push_back(std::move(slot));
            }
        }
    }
    for (const std::shared_ptr<ReceiveSlot>& slot : to_cancel) {
        slot->pending_alloc.Cancel();
    }
    ready.clear();
    to_cancel.clear();
    waiting.clear();

    for (uint64_t id : _publication_ids) {
        PublicationSlot* slot = FindPublication(id);
        if (slot != nullptr) {
            _rq._socket->CancelUnwrittenBytes(slot->source.size());
        }
    }
}

void RqConnection::ReadSession::ReleaseFencedBuffers() {
    for (uint64_t id : _publication_ids) {
        PublicationSlot* slot = FindPublication(id);
        if (slot != nullptr) {
            slot->version.store(VersionOfVRefId(id) + 1, butil::memory_order_release);
            ReturnPublication(id, slot);
        }
    }
    _publication_ids.clear();

    std::vector<std::shared_ptr<ReceiveSlot>> active;
    {
        std::lock_guard<butil::Mutex> lock(_mutex);
        active.reserve(_receives.size());
        for (ReceiveMap::iterator it = _receives.begin(); it != _receives.end(); ++it) {
            active.push_back(std::move(it->second));
        }
        _receives.clear();
    }
    active.clear();
    _pending_reads.clear();
    _posted_batches.clear();
    _pending_read_results.clear();
    for (ControlSlot& slot : _control_slots) {
        slot.clear();
    }
}

}  // namespace rdma
}  // namespace brpc
#endif
