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

#ifndef BRPC_RDMA_READ_ALLOCATOR_H
#define BRPC_RDMA_READ_ALLOCATOR_H

#if BRPC_WITH_RDMA

#include <functional>
#include <list>
#include <memory>
#include <pthread.h>
#include <vector>
#include "brpc/rdma/memory_allocator.h"
#include "bthread/types.h"
#include "butil/atomicops.h"
#include "butil/synchronization/condition_variable.h"
#include "butil/synchronization/lock.h"

namespace brpc {
namespace rdma {

class BuddyArena;
struct LockedBuddyArena;
struct RegisteredRegion;

// Limit a single READ bulk transfer to the body limit, wire representation,
// and the capacity available for one allocation.
uint32_t MaxReadBulkSize(uint64_t capacity);

// Only software tests override these as a pair. Production pools always use
// bRPC's REMOTE_READ registration and matching deregistration.
struct PoolRegistrationHooks {
    std::function<int(void*, size_t, MemoryRegistration*)> register_memory;
    std::function<int(void*)> deregister_memory;
};

// Shared sharded-arena storage, MR registration, and background growth thread
// used by both BuddyReadTargetAllocator and ContiguousMemoryPool.
class GrowableArenaPool {
public:
    struct Hooks {
        // Called under the growth mutex before growing; must not re-enter growth locks.
        std::function<size_t(size_t current, size_t requested)> clamp_target;
        // Called unlocked with zero on success or the growth error.
        std::function<void(int error)> on_growth;
    };

    GrowableArenaPool(ReadTargetPoolOptions options, PoolRegistrationHooks registration,
                      const char* thread_name, Hooks hooks = {});
    DISALLOW_COPY_AND_ASSIGN(GrowableArenaPool);

    ~GrowableArenaPool();

    const ReadTargetPoolOptions& options() const { return _options; }
    size_t arena_count() const { return _arena_count.load(butil::memory_order_acquire); }
    size_t requested_arenas() const;
    LockedBuddyArena* arena(size_t i) const { return _arenas[i]; }
    butil::atomic<uint64_t>& free_pages() { return _free_pages; }
    const butil::atomic<uint64_t>& free_pages() const { return _free_pages; }

    int AddArenas(size_t count);
    // Wake the background growth thread toward target_arenas. When exact_match_count
    // is true, only the first miss observing requested_arenas == current_count grows.
    void RequestGrowth(size_t current_count, size_t target_arenas, bool exact_match_count);
    void Stop();

private:
    struct Region;
    void Grow();

    const ReadTargetPoolOptions _options;
    const PoolRegistrationHooks _registration;
    // Fixed max_arena_count table; arenas are append-only and published via
    // release/acquire on _arena_count so arena(i < arena_count()) is lock-free.
    const std::unique_ptr<LockedBuddyArena*[]> _arenas;
    butil::atomic<size_t> _arena_count{0};
    // Initialized by AddArenas(); maintained on Take/Release only by BuddyReadTargetAllocator.
    butil::atomic<uint64_t> _free_pages{0};

    std::vector<Region> _regions;
    const char* const _thread_name;
    const Hooks _hooks;
    mutable butil::Mutex _growth_mutex;
    butil::ConditionVariable _growth_cv{&_growth_mutex};
    size_t _requested_arenas;
    pthread_t _growth_thread{};
    bool _growth_started{false};
    bool _stopping{false};
};

// Sharded multi-arena buddy allocator: fast-path allocations and block releases
// lock only one cacheline-aligned arena mutex; single-arena stitching,
// cross-arena stitching, background MR growth, and FIFO waiting run only on misses.
class BuddyReadTargetAllocator final
    : public ReadTargetAllocator
    , public std::enable_shared_from_this<BuddyReadTargetAllocator> {
public:
    static int Create(const ReadTargetPoolOptions& options,
                      std::shared_ptr<BuddyReadTargetAllocator>* out,
                      PoolRegistrationHooks registration = {});
    DISALLOW_COPY_AND_ASSIGN(BuddyReadTargetAllocator);

    ~BuddyReadTargetAllocator() override;

    uint64_t MaxReadSize() const override { return _max_read_size; }
    ReadTargetFuture Allocate(size_t bytes, uint64_t affinity) override;

private:
    using Arena = LockedBuddyArena;
    struct Span;
    struct WaitEntry {
        size_t bytes{0};
        uint64_t pages{0};
        uint64_t affinity{0};
        bthread_tag_t tag{BTHREAD_TAG_DEFAULT};
        int growth_error{0};
        ReadTargetPromise promise;
        std::list<std::shared_ptr<WaitEntry>>::iterator it;
        bool queued{false};
    };

    enum class ServeState {
        IDLE,       // No ServeLoop is scheduled or active.
        SCHEDULED,  // Marked for StartServe on `_serve_tag`/`_serve_epoch`; ServeLoop has not entered yet.
        RUNNING,    // ServeLoop is active; EAGAIN without new wakeups returns to IDLE.
        RETRY,      // ServeLoop is active and a wakeup arrived; EAGAIN must retry before exiting.
    };

    BuddyReadTargetAllocator(ReadTargetPoolOptions options, PoolRegistrationHooks registration);

    void UpdateHeadBytesLocked() {
        _queued_pages.store(_queued_pages_total, butil::memory_order_release);
        _head_bytes.store(_queue.empty() ? 0 : _queue.front()->bytes,
                          butil::memory_order_seq_cst);
    }
    bool ScheduleServeLocked(bthread_tag_t* tag, uint64_t* epoch) {
        if (_closed || _queue.empty()) {
            return false;
        }
        const bthread_tag_t head_tag = _queue.front()->tag;
        // If a scheduled ServeLoop has not started yet and the head moved to a
        // different bthread tag, bump _serve_epoch to supersede the stale bthread.
        if (_serve_state == ServeState::IDLE ||
            (_serve_state == ServeState::SCHEDULED && _serve_tag != head_tag)) {
            _serve_state = ServeState::SCHEDULED;
            _serve_tag = head_tag;
            *tag = head_tag;
            *epoch = ++_serve_epoch;
            return true;
        }
        if (_serve_state == ServeState::RUNNING) {
            _serve_state = ServeState::RETRY;
        }
        return false;
    }

    size_t DesiredArenaTarget(size_t current) const;
    int AllocateSync(size_t bytes, uint64_t affinity, ReadTarget* out);
    void CancelWaiter(const std::shared_ptr<WaitEntry>& entry);
    void TriggerGrowthForWaiter();
    void WakeServe();
    void StartServe(bthread_tag_t tag, uint64_t epoch);
    void ServeLoop(uint64_t epoch);
    void OnGrowthFailed(int error);
    int BuildTargetFromSpans(size_t bytes, const Span* spans, size_t span_count, ReadTarget* out);
    void Release(Span span);

    const uint32_t _max_read_size;
    std::weak_ptr<BuddyReadTargetAllocator> _self;

    // Protects _queue, _queued_pages_total, _has_growth_errors, _serve_*, and _closed. Never hold
    // _wait_mutex across Arena::mutex, _pool growth locks, or Promise callbacks/dtors.
    butil::Mutex _wait_mutex;
    std::list<std::shared_ptr<WaitEntry>> _queue;
    uint64_t _queued_pages_total{0};
    butil::atomic<size_t> _waiter_count{0};
    butil::atomic<size_t> _head_bytes{0};
    butil::atomic<uint64_t> _queued_pages{0};
    ServeState _serve_state{ServeState::IDLE};
    bthread_tag_t _serve_tag{BTHREAD_TAG_DEFAULT};
    uint64_t _serve_epoch{0};
    bool _has_growth_errors{false};
    bool _closed{false};

    // Declared last so its destructor joins the background growth thread first.
    GrowableArenaPool _pool;
};

// The process-wide READ source pool registers its initial arenas on first use and
// grows in the background when no arena has a large enough contiguous block.
std::shared_ptr<RegisteredBlockProvider> GetDefaultReadSourceBlockProvider();

namespace detail {
// Translate the enabled source pool's MiB budgets to whole arenas before registration.
int GetReadSourcePoolOptions(ReadTargetPoolOptions* options);

std::shared_ptr<RegisteredBlockProvider> CreateFixedBlockPool(
        const ReadTargetPoolOptions& options, PoolRegistrationHooks registration = {});
}  // namespace detail

struct ReceiveAllocatorConfig {
    std::shared_ptr<ReadTargetAllocator> allocator;
    uint32_t max_bytes{0};
};

// The first successful call selects the process-wide receive allocator.
// Initialize outside the CQ poller. Pass nullptr to prepare it at startup.
int GetReceiveAllocator(ReceiveAllocatorConfig* out);

}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_WITH_RDMA
#endif  // BRPC_RDMA_READ_ALLOCATOR_H
