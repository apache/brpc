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

#ifndef BRPC_RDMA_READ_SESSION_H
#define BRPC_RDMA_READ_SESSION_H

#if BRPC_WITH_RDMA
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <vector>
#include "brpc/read_handle.h"
#include "brpc/rdma/read_allocator.h"
#include "brpc/rdma/read_frame.h"
#include "brpc/rdma/rq_connection.h"
#include "bthread/types.h"
#include "butil/atomicops.h"
#include "butil/containers/flat_map.h"
#include "butil/resource_pool.h"
#include "butil/synchronization/lock.h"

namespace brpc {
namespace rdma {

// Per-transfer state owned by the dedicated RQ and the message consumer.
struct ReceiveSlot : public ReadCompletion {
    static std::shared_ptr<ReceiveSlot> Create();

    uint64_t transfer_id{0};
    size_t inline_size{0};
    uint32_t bulk_size{0};
    policy::RpcHeader rpc_header;
    std::vector<RemoteReadSegment> remote;

    // Asynchronous allocation future; never reassigned once published in
    // _receives (its SharedState synchronizes concurrent OnReady/TakeAsync/Cancel).
    ReadTargetFuture pending_alloc;

    // CQ-owned while active (also cleared in final Close() after Socket refs drain):
    int64_t deadline_us{0};
    std::list<std::shared_ptr<ReceiveSlot>>::iterator waiting_it;
    bool waiting_for_alloc{false};
    bool inline_dispatched{false};
};

class RqConnection::ReadSession {
public:
    ReadSession(RqConnection& rq, ReceiveAllocatorConfig config,
                uint32_t min_size, uint32_t max_size, uint32_t max_segments);
    DISALLOW_COPY_AND_ASSIGN(ReadSession);

    ~ReadSession();

    // WatchSocketFailure and SetupWrite return 0 or a positive errno;
    // the CQ completion/progress handlers below return 0 or -1 with errno set.
    int WatchSocketFailure();
    int SetupWrite(size_t bulk_size, butil::IOBuf* data);
    int Progress(bool allocations_ready, ReadInputBatch* batch);
    int CompleteReadBatch(uint64_t wr_id);
    int CompleteReadControlSend(uint64_t wr_id);
    int HandleReadResults(uint32_t kind, const void* data, size_t bytes);
    int ReleasePublication(uint64_t id, int peer_error);
    void Fail(int error);

    // Phase 1 teardown (before QP destroy/RESET): stop timer, cancel unposted
    // allocation waits, and deduct unwritten bytes from Socket.
    void CancelPendingWorkBeforeFence();
    // Phase 2 teardown (only after QP destroy or RESET succeeds): release all
    // remaining published sources and in-flight receive target buffers.
    void ReleaseFencedBuffers();

    void SetAllocatorForTesting(std::shared_ptr<ReadTargetAllocator> allocator) {
        _allocator = std::move(allocator);
    }
    ReadTargetAllocator* allocator() const { return _allocator.get(); }
    size_t pending_allocation_count() const { return _pending_alloc_count; }
    uint64_t pending_inline_bytes() const { return _pending_inline_bytes; }
    size_t active_receive_count() const {
        std::lock_guard<butil::Mutex> lock(_mutex);
        return _receives.size();
    }

private:
friend class RqConnection;

    struct ReadResult {
        uint64_t id{0};
        int error{0};  // Zero on READ completion, positive errno on refusal.
    };

    struct Transfer {
        uint64_t transfer_id{0};
        std::vector<RemoteReadSegment> remote;
        std::vector<ibv_sge> local;
        size_t remote_index{0};
        size_t local_index{0};
    };

    struct Batch {
        uint64_t completed_transfer_id{0};  // Zero until the final batch of a transfer.
        uint32_t count{0};
    };
    
    struct ControlSlot : public butil::IOBuf {
        bool busy{false};
        uint32_t local_key() const;
    };

    // Pooled in process-wide ResourcePool for lock-free O(1) lookup by wire
    // transfer_id. Odd `version` (release) publishes `source` and `owner`; CAS to
    // even retires the slot and rejects duplicate, stale, or cross-QP IDs.
    struct PublicationSlot {
        butil::atomic<uint32_t> version{0};
        butil::atomic<ReadSession*> owner{nullptr};
        butil::IOBuf source;
    };

    // One-sided READ `imm_data` layout (host order before HostToNet32):
    //   [31:28] kind: 0x0 = data/pure-ACK, 0x8 = READ_DONE, 0x9 = READ_REJECTED
    //   [27:16] returned READ control-slot credits
    //   [15:0]  returned data RQ credits
    // Control SEND payloads pack big-endian [id:u64] (READ_DONE_IMM) or
    // [id:u64][errno:u32] (READ_REJECTED_IMM) records.
    // SQ wr_id tags: bit 62 | slot = control SEND; bit 63 = READ batch (in .cpp);
    // 0 and 1..window belong to RqConnection pure ACKs and data SENDs.
    static constexpr uint16_t MAX_CONTROL_SLOTS{4};
    static constexpr size_t MAX_PENDING_RESULTS{2 * MAX_CONTROL_SLOTS};
    static constexpr uint32_t READ_DONE_IMM{0x80000000u};
    static constexpr uint32_t READ_REJECTED_IMM{0x90000000u};
    static constexpr uint32_t READ_KIND_MASK{0xf0000000u};
    static constexpr uint32_t READ_CONTROL_CREDIT_MASK{0x0fff0000u};
    static constexpr uint64_t READ_CONTROL_WR{UINT64_C(1) << 62};

    static constexpr size_t ReadResultSize(uint32_t kind) {
        return sizeof(uint64_t) + (kind == READ_REJECTED_IMM ? sizeof(uint32_t) : 0);
    }

    PublicationSlot* FindPublication(uint64_t id) const;
    static void ReturnPublication(uint64_t id, PublicationSlot* slot);

    static void OnAllocTimer(void* arg);

    using ReceiveMap = butil::FlatMap<uint64_t, std::shared_ptr<ReceiveSlot>>;

    int DecodeFrames(butil::IOBuf* wire, ReadInputBatch* batch, bool* queued);
    int Admit(ReadFrame* frame, bool* queued);
    int DrainAllocations(size_t* new_bytes);
    void EraseReceive(uint64_t transfer_id);
    void FailUnpostedReceive(ReceiveSlot* slot);
    int ApplyAllocationResult(ReceiveSlot* slot, int refusal_error,
                              ReadTarget* target, size_t* new_bytes);
    int SubmitRead(uint64_t transfer_id, std::vector<RemoteReadSegment> remote,
                   ibv_sge* local, size_t local_count);
    int PostTransferSlice(uint64_t transfer_id, RemoteReadSegment* remote, size_t remote_count,
                          size_t* remote_idx, ibv_sge* local, size_t local_count,
                          size_t* local_idx, size_t* available);
    int PostPendingReads();
    int FlushReadResults();
    ssize_t SendReadResults(const ReadResult* results, size_t count);
    int ArmAllocTimer(int64_t now_us, int64_t deadline_us);
    void CancelAllocTimer();

    RqConnection& _rq;
    std::shared_ptr<ReadTargetAllocator> _allocator;
    uint32_t _local_read_max_size{0};
    uint32_t _remote_read_min_size{0};
    uint32_t _remote_read_max_size{0};
    uint32_t _remote_max_read_segments{0};

    bthread_id_t _failure_id{INVALID_BTHREAD_ID};

    // Protects _failure_code mutations, _receives, and _ready_slots.
    mutable butil::Mutex _mutex;
    butil::atomic<int> _failure_code{0};
    // Live wire transfer_id -> ReceiveSlot (keeps DMA target pinned until complete or QP fence).
    ReceiveMap _receives;
    std::vector<std::shared_ptr<ReceiveSlot>> _ready_slots;

    // Writer-exclusive publication tracking with amortized O(1) 2-step cursor GC.
    std::vector<uint64_t> _publication_ids;
    size_t _pub_gc_cursor{0};

    // CQ-owned monotonic FIFO allocation wait list & single timer.
    std::list<std::shared_ptr<ReceiveSlot>> _waiting_allocs;
    size_t _pending_alloc_count{0};
    uint64_t _pending_inline_bytes{0};
    bthread_timer_t _alloc_timer{0};
    int64_t _armed_deadline_us{0};
    std::weak_ptr<RqConnection>* _alloc_timer_arg{nullptr};
    bool _has_alloc_timer{false};
    butil::atomic<bool> _timer_fired{false};

    // Current frame's inline tail state on PollCq.
    size_t _inline_left{0};
    std::shared_ptr<ReceiveSlot> _current_receive;
    uint32_t _current_bulk_size{0};
    int _current_refusal_error{0};
    policy::RpcHeader _current_rpc_header;
    bool _current_is_read{false};

    // DMA submission and completion, in QP order (CQ-owned).
    std::deque<Transfer> _pending_reads;
    std::deque<Batch> _posted_batches;
    uint16_t _read_inflight{0};

    // Control sends and flow control (CQ-owned, _control_credits_to_return shared with writer).
    std::vector<ReadResult> _pending_read_results;
    ControlSlot _control_slots[MAX_CONTROL_SLOTS];
    uint16_t _remote_control_credits{MAX_CONTROL_SLOTS};
    butil::atomic<uint16_t> _control_credits_to_return{0};
    // When _pending_read_results reaches MAX_PENDING_RESULTS, pause READ admission
    // and withhold data RQ credits in _held_data_credits until control credits return.
    bool _waiting_for_control{false};
    uint16_t _held_data_credits{0};
};

}  // namespace rdma
}  // namespace brpc
#endif  // BRPC_WITH_RDMA
#endif  // BRPC_RDMA_READ_SESSION_H
