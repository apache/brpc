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

#include "brpc/rdma/read_allocator.h"

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>
#include <gflags/gflags.h>
#include "brpc/rdma/rdma_helper.h"
#include "bthread/bthread.h"
#include "bthread/condition_variable.h"
#include "bthread/mutex.h"
#include "butil/atomicops.h"
#include "butil/containers/stack_container.h"
#include "butil/debug/leak_annotations.h"
#include "butil/errno.h"
#include "butil/logging.h"
#include "butil/macros.h"
#include "butil/thread_local.h"
#include "butil/threading/platform_thread.h"

namespace brpc {
DECLARE_uint64(max_body_size);
namespace rdma {

DEFINE_uint32(rdma_read_pool_initial_mb, 1024,
              "Initial size of the shared READ target pool in MiB, capped at rdma_read_pool_mb");
DEFINE_uint32(rdma_read_pool_mb, 4096, "Maximum size of the shared READ target pool in MiB");
DEFINE_uint32(rdma_read_source_pool_initial_mb, 256,
              "Initial READ source pool size in MiB, capped at rdma_read_source_pool_mb");
DEFINE_uint32(rdma_read_source_pool_mb, 1024,
              "Maximum READ source pool size in MiB (zero disables the default source pool)");
DEFINE_uint32(rdma_read_source_pool_arena_mb, 64,
              "Size of each contiguous READ source arena in MiB (power of two, 1 to 2048). "
              "Initial and maximum pool sizes must be multiples of this size");

uint32_t MaxReadBulkSize(uint64_t capacity) {
    // PRPC uses a signed attachment length. FRPC limits its entire body to INT32_MAX.
    return std::min<uint64_t>({FLAGS_max_body_size, INT32_MAX, capacity});
}

namespace {

bool IsPowerOfTwo(size_t n) { return n != 0 && (n & (n - 1)) == 0; }

unsigned FloorOrder(uint32_t pages) {
    return 31u - __builtin_clz(pages);
}
unsigned CeilOrder(uint32_t pages) {
    return pages == 1 ? 0 : FloorOrder(pages - 1) + 1;
}

// BuddyArena requires a power-of-two page count; MaxReadBulkSize still caps single READs.
size_t DefaultArenaSize(size_t page_size) {
    uint32_t bytes = MaxReadBulkSize(UINT64_MAX);
    uint32_t pages = bytes == 0 ? 1 : (bytes - 1) / page_size + 1;
    return page_size << CeilOrder(pages);
}

int ConfigurePool(ReadTargetPoolOptions* options) {
    if (options->page_size == 0 || options->page_size % 4096 != 0 ||
        options->page_size > butil::IOBuf::MAX_USER_DATA_SIZE) {
        return EINVAL;
    }
    if (options->arena_size == 0) {
        options->arena_size = DefaultArenaSize(options->page_size);
    }
    size_t maximum = options->max_arena_count == 0 ? options->arena_count : options->max_arena_count;
    if (options->arena_size > butil::IOBuf::MAX_USER_DATA_SIZE ||
        options->arena_size % options->page_size != 0 ||
        !IsPowerOfTwo(options->arena_size / options->page_size) ||
        options->arena_count == 0 || maximum < options->arena_count ||
        maximum > SIZE_MAX / options->arena_size ||
        (options->memory_backend.allocate == nullptr) != (options->memory_backend.free == nullptr) ||
        (options->register_memory == nullptr) != (options->deregister_memory == nullptr)) {
        return EINVAL;
    }
    options->max_arena_count = maximum;
    if (options->register_memory == nullptr) {
        options->register_memory = [](void* base, size_t size,
                                      butil::IOBuf::MemoryRegistration* keys) {
            int error;
            *keys = RegisterMemoryForRdma(base, size, &error);
            return error;
        };
        options->deregister_memory = TryDeregisterMemoryForRdma;
    }
    return 0;
}

}  // namespace

// Page metadata is separate from the registered memory. Only heads of free
// buddy blocks have an order. Their links permit O(1) removal on coalescing.
class BuddyArena {
public:
    BuddyArena(char* data, butil::IOBuf::MemoryRegistration keys, uint32_t pages)
        : data(data), keys(keys), _pages(pages), _free_pages(pages), _nodes(pages)
        , _heads(FloorOrder(pages) + 1, -1) {
        Insert(0, FloorOrder(pages));
    }

    uint32_t total_pages() const { return _pages; }
    uint32_t free_pages() const { return _free_pages; }
    uint32_t nonempty_orders() const { return _nonempty_orders; }

    bool TakeContiguous(uint32_t pages, uint32_t* start) {
        if (pages > _free_pages) {
            return false;
        }
        uint32_t orders = _nonempty_orders & (~uint32_t{0} << CeilOrder(pages));
        return orders != 0 && TakeOrder(__builtin_ctz(orders), pages, start) != 0;
    }

    uint32_t TakeOrder(unsigned order, uint32_t remaining, uint32_t* start) {
        if (_heads[order] < 0) {
            return 0;
        }
        uint32_t capacity = uint32_t{1} << order;
        uint32_t pages = std::min(remaining, capacity);
        *start = _heads[order];
        Remove(*start, order);
        ReturnRange(*start + pages, capacity - pages);
        _free_pages -= pages;
        return pages;
    }

    void Release(uint32_t start, uint32_t pages) {
        ReturnRange(start, pages);
        _free_pages += pages;
    }

    char* const data;
    const butil::IOBuf::MemoryRegistration keys;

private:
    struct Node {
        int next{-1};
        int prev{-1};
        int order{-1};
    };

    void Insert(uint32_t start, unsigned order) {
        Node& n = _nodes[start];
        n.prev = -1;
        n.next = _heads[order];
        n.order = order;
        if (n.next >= 0) {
            _nodes[n.next].prev = start;
        } else {
            _nonempty_orders |= uint32_t{1} << order;
        }
        _heads[order] = start;
    }

    void Remove(uint32_t start, unsigned order) {
        Node& n = _nodes[start];
        if (n.next >= 0) {
            _nodes[n.next].prev = n.prev;
        }
        if (n.prev >= 0) {
            _nodes[n.prev].next = n.next;
        } else {
            _heads[order] = n.next;
            if (n.next < 0) {
                _nonempty_orders &= ~(uint32_t{1} << order);
            }
        }
        n.order = -1;
    }

    void ReturnRange(uint32_t start, uint32_t pages) {
        while (pages != 0) {
            unsigned order = FloorOrder(pages);
            if (start != 0) {
                order = std::min(order, static_cast<unsigned>(__builtin_ctz(start)));
            }
            uint32_t base = start;
            uint32_t count = uint32_t{1} << order;
            start += count;
            pages -= count;
            while (count < _pages && _nodes[base ^ count].order == static_cast<int>(order)) {
                Remove(base ^ count, order);
                base = std::min(base, base ^ count);
                count <<= 1;
                ++order;
            }
            Insert(base, order);
        }
    }

    uint32_t _pages;
    uint32_t _free_pages;
    std::vector<Node> _nodes;
    std::vector<int> _heads;
    uint32_t _nonempty_orders{0};
};

struct RegionReclaimTask {
    char* data{nullptr};
    std::unique_ptr<void, std::function<void(void*)>> allocation;
    std::function<int(void*)> deregister;

    static void RunInline(char* data,
                          std::unique_ptr<void, std::function<void(void*)>> allocation,
                          const std::function<int(void*)>& deregister) {
        int rc = deregister(data);
        if (rc != 0) {
            LOG(ERROR) << "Failed to deregister RDMA memory region at "
                       << static_cast<void*>(data) << ": " << berror(rc)
                       << "; keeping backing storage pinned";
            // Pin both the raw address and the deleter closure (which may own
            // the backing storage via a captured shared_ptr).
            auto* pinned = new decltype(allocation)(std::move(allocation));
            ANNOTATE_LEAKING_OBJECT_PTR(pinned);
        }
    }

    static void* Run(void* arg) {
        std::unique_ptr<RegionReclaimTask> task(static_cast<RegionReclaimTask*>(arg));
        RunInline(task->data, std::move(task->allocation), task->deregister);
        return nullptr;
    }
};

struct RegisteredRegion {
    RegisteredRegion() = default;
    DISALLOW_COPY_AND_ASSIGN(RegisteredRegion);

    ~RegisteredRegion() {
        if (deregister == nullptr) {
            return;
        }
        if (bthread_self() != 0) {
            // Avoid blocking a CQ bthread inside ibv_dereg_mr / free.
            auto task = new RegionReclaimTask{data, std::move(allocation), std::move(deregister)};
            bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
            bthread_t tid;
            if (bthread_start_background(&tid, &attr, RegionReclaimTask::Run, task) == 0) {
                return;
            }
            RegionReclaimTask::Run(task);
            return;
        }
        RegionReclaimTask::RunInline(data, std::move(allocation), deregister);
    }

    int Init(const ReadTargetPoolOptions& options, size_t bytes) {
        // Over-allocate enough to align `data` up to page_size (0 when posix_memalign
        // already uses page_size, page_size - 4096 for non-power-of-two multiples of
        // 4096, or page_size - 1 for an unaligned custom backend); `allocation` keeps
        // the original `base` for free() while `data` is registered with the NIC.
        bool host = options.memory_backend.allocate == nullptr;
        size_t alignment = IsPowerOfTwo(options.page_size) ? options.page_size : 4096;
        size_t padding = options.page_size - (host ? alignment : 1);
        if (bytes > SIZE_MAX - padding) {
            return EOVERFLOW;
        }
        void* base = nullptr;
        if (host) {
            allocation.get_deleter() = std::free;
            int rc = posix_memalign(&base, alignment, bytes + padding);
            if (rc != 0) {
                return rc;
            }
        } else {
            allocation.get_deleter() = options.memory_backend.free;
            base = options.memory_backend.allocate(bytes + padding);
            if (base == nullptr) {
                return ENOMEM;
            }
        }
        allocation.reset(base);
        data = static_cast<char*>(base);
        size_t remainder = reinterpret_cast<uintptr_t>(data) % options.page_size;
        if (remainder != 0) {
            data += options.page_size - remainder;
        }
        std::function<int(void*)> deregister_memory = options.deregister_memory;
        int rc = options.register_memory(data, bytes, &keys);
        if (rc == 0) {
            deregister = std::move(deregister_memory);
        }
        return rc;
    }

    char* data{nullptr};
    butil::IOBuf::MemoryRegistration keys{};

private:
    std::unique_ptr<void, std::function<void(void*)>> allocation;
    std::function<int(void*)> deregister;
};

struct BAIDU_CACHELINE_ALIGNMENT LockedBuddyArena : BuddyArena {
    using BuddyArena::BuddyArena;
    butil::Mutex mutex;
};

struct GrowableArenaPool::Region {
    std::unique_ptr<RegisteredRegion> mr;
    std::vector<std::unique_ptr<LockedBuddyArena>> arenas;
};

// Owned via std::shared_ptr by both GrowableArenaPool and the background
// growth thread so that if an on_growth_failed / on_arena_added callback
// drops the last external reference to the pool on the growth thread itself,
// Stop() detaches the thread and Grow() can still safely re-lock `mutex`,
// observe `stopping`, and exit without use-after-free.
struct GrowableArenaPool::GrowthState {
    GrowthState(GrowableArenaPool* owner, const char* name, Hooks h, size_t initial_requested)
        : pool(owner)
        , thread_name(name)
        , hooks(std::move(h))
        , requested_arenas(initial_requested) {}
    DISALLOW_COPY_AND_ASSIGN(GrowthState);

    ~GrowthState() = default;

    GrowableArenaPool* pool{nullptr};
    const char* const thread_name{nullptr};
    Hooks hooks;
    std::weak_ptr<void> owner;
    bool has_owner{false};

    butil::Mutex mutex;
    butil::ConditionVariable cv{&mutex};
    size_t requested_arenas{0};
    pthread_t thread{};
    bool started{false};
    bool stopping{false};
};

GrowableArenaPool::GrowableArenaPool(ReadTargetPoolOptions options, const char* thread_name)
    : GrowableArenaPool(std::move(options), thread_name, Hooks()) {}

GrowableArenaPool::GrowableArenaPool(ReadTargetPoolOptions options,
                                     const char* thread_name, Hooks hooks)
    : _options(std::move(options))
    , _arenas(new LockedBuddyArena*[_options.max_arena_count]())
    , _growth(std::make_shared<GrowthState>(this, thread_name, std::move(hooks),
                                            _options.arena_count)) {}

GrowableArenaPool::~GrowableArenaPool() {
    Stop();
}

void GrowableArenaPool::Stop() {
    pthread_t thread{};
    bool should_join = false;
    bool should_detach = false;
    {
        std::lock_guard<butil::Mutex> lock(_growth->mutex);
        if (!_growth->stopping) {
            _growth->stopping = true;
            _growth->pool = nullptr;
            _growth->cv.Signal();
            if (_growth->started) {
                thread = _growth->thread;
                _growth->started = false;
                if (pthread_equal(pthread_self(), thread)) {
                    should_detach = true;
                } else {
                    should_join = true;
                }
            }
        }
    }
    if (should_detach) {
        pthread_detach(thread);
    } else if (should_join) {
        pthread_join(thread, nullptr);
    }
}

int GrowableArenaPool::AddArenas(size_t count) {
    Region region{std::make_unique<RegisteredRegion>(), {}};
    region.arenas.reserve(count);
    int rc = region.mr->Init(_options, count * _options.arena_size);
    if (rc != 0) {
        return rc;
    }
    uint32_t pages = _options.arena_size / _options.page_size;
    for (size_t i = 0; i < count; ++i) {
        region.arenas.push_back(std::make_unique<LockedBuddyArena>(
            region.mr->data + i * _options.arena_size, region.mr->keys, pages));
    }

    std::lock_guard<butil::Mutex> lock(_growth->mutex);
    size_t next = _arena_count.load(butil::memory_order_relaxed);
    for (const std::unique_ptr<LockedBuddyArena>& arena : region.arenas) {
        _arenas[next++] = arena.get();
    }
    _regions.push_back(std::move(region));
    _free_pages.fetch_add(count * pages, butil::memory_order_release);
    _arena_count.store(next, butil::memory_order_release);
    return 0;
}

size_t GrowableArenaPool::requested_arenas() const {
    std::lock_guard<butil::Mutex> lock(_growth->mutex);
    return _growth->requested_arenas;
}

void GrowableArenaPool::SetOwner(std::weak_ptr<void> owner) {
    std::lock_guard<butil::Mutex> lock(_growth->mutex);
    _growth->owner = std::move(owner);
    _growth->has_owner = true;
}

void GrowableArenaPool::RequestGrowth(size_t current_count, size_t target_arenas,
                                      bool exact_match_count) {
    std::shared_ptr<GrowthState> state = _growth;
    std::unique_lock<butil::Mutex> lock(state->mutex);
    if (state->stopping || current_count >= _options.max_arena_count) {
        return;
    }
    if (exact_match_count) {
        if (state->requested_arenas != current_count) {
            return;
        }
    } else if (target_arenas <= state->requested_arenas) {
        return;
    }
    if (!state->started) {
        auto arg = new std::shared_ptr<GrowthState>(state);
        int rc = pthread_create(&state->thread, nullptr, [](void* raw) -> void* {
            std::unique_ptr<std::shared_ptr<GrowthState>> holder(
                static_cast<std::shared_ptr<GrowthState>*>(raw));
            std::shared_ptr<GrowthState> s = std::move(*holder);
            holder.reset();
            butil::PlatformThread::SetNameSimple(s->thread_name);
            Grow(std::move(s));
            return nullptr;
        }, arg);
        if (rc != 0) {
            delete arg;
            LOG_EVERY_SECOND(ERROR) << "Failed to start RDMA pool growth thread ("
                                    << state->thread_name << "): " << berror(rc);
            lock.unlock();
            if (state->hooks.on_growth_failed != nullptr) {
                state->hooks.on_growth_failed(rc);
            }
            return;
        }
        state->started = true;
    }
    state->requested_arenas = std::min(_options.max_arena_count, target_arenas);
    state->cv.Signal();
}

void GrowableArenaPool::Grow(std::shared_ptr<GrowthState> state) {
    std::unique_lock<butil::Mutex> lock(state->mutex);
    for (;;) {
        GrowableArenaPool* pool = nullptr;
        std::shared_ptr<void> owner_pin;
        size_t batch = 1;
        for (;;) {
            if (state->stopping) {
                return;
            }
            pool = state->pool;
            size_t current = pool->_arena_count.load(butil::memory_order_relaxed);
            if (state->requested_arenas > current && state->hooks.clamp_target != nullptr) {
                state->requested_arenas =
                    state->hooks.clamp_target(current, state->requested_arenas);
            }
            if (state->requested_arenas > current) {
                if (state->has_owner) {
                    owner_pin = state->owner.lock();
                    if (owner_pin == nullptr) {
                        return;
                    }
                }
                batch = std::min(state->requested_arenas - current,
                                 pool->_options.arena_count);
                break;
            }
            state->cv.Wait();
        }
        lock.unlock();
        int rc = pool->AddArenas(batch);
        if (rc != 0 && batch > 1) {
            rc = pool->AddArenas(1);
        }
        if (rc == 0) {
            lock.lock();
            bool stopped = state->stopping;
            lock.unlock();
            if (!stopped && state->hooks.on_arena_added != nullptr) {
                state->hooks.on_arena_added();
            }
        } else {
            LOG_EVERY_SECOND(ERROR) << "Failed to grow RDMA pool ("
                                    << state->thread_name << "): " << berror(rc);
            lock.lock();
            bool stopped = state->stopping;
            if (!stopped) {
                state->requested_arenas = pool->_arena_count.load(butil::memory_order_relaxed);
            }
            lock.unlock();
            if (!stopped && state->hooks.on_growth_failed != nullptr) {
                state->hooks.on_growth_failed(rc);
            }
        }
        // Release owner_pin unlocked: if a custom backend or OnReady callback
        // dropped the last external pool reference on this thread, Stop()
        // detaches this thread and sets stopping=true before we re-lock.
        owner_pin.reset();
        lock.lock();
    }
}

struct BuddyReadTargetAllocator::Span {
    Arena* arena{nullptr};
    uint32_t start{0};
    uint32_t pages{0};
};

BuddyReadTargetAllocator::BuddyReadTargetAllocator(ReadTargetPoolOptions options)
    : _max_read_size(MaxReadBulkSize(options.max_arena_count * options.arena_size))
    , _pool(std::move(options), "brpc_rdma_grow", {
          [this](size_t current, size_t requested) -> size_t {
              return std::min(requested, DesiredArenaTarget(current));
          },
          [this]() { WakeServe(); },
          [this](int rc) { OnGrowthFailed(rc); },
      }) {}

BuddyReadTargetAllocator::~BuddyReadTargetAllocator() {
    _pool.Stop();
    std::list<std::shared_ptr<WaitEntry>> remaining;
    {
        std::lock_guard<butil::Mutex> lock(_wait_mutex);
        _closed = true;
        for (std::shared_ptr<WaitEntry>& entry : _queue) {
            entry->queued = false;
        }
        remaining.swap(_queue);
        _queued_pages_total = 0;
        _waiter_count.store(0, butil::memory_order_release);
        UpdateHeadBytesLocked();
    }
    for (std::shared_ptr<WaitEntry>& entry : remaining) {
        entry->promise.SetError(ECANCELED);
    }
}

int BuddyReadTargetAllocator::Create(const ReadTargetPoolOptions& options,
                                     std::shared_ptr<BuddyReadTargetAllocator>* out) {
    if (out == nullptr) {
        return EINVAL;
    }
    ReadTargetPoolOptions config = options;
    int rc = ConfigurePool(&config);
    if (rc != 0) {
        return rc;
    }
    std::shared_ptr<BuddyReadTargetAllocator> pool(new BuddyReadTargetAllocator(std::move(config)));
    pool->_self = pool;
    pool->_pool.SetOwner(pool);
    if (pool->MaxReadSize() != 0) {
        rc = pool->_pool.AddArenas(pool->_pool.options().arena_count);
        if (rc != 0) {
            return rc;
        }
    }
    *out = std::move(pool);
    return 0;
}

size_t BuddyReadTargetAllocator::DesiredArenaTarget(size_t current) const {
    size_t head_bytes = _head_bytes.load(butil::memory_order_acquire);
    uint64_t queued_pages = _queued_pages.load(butil::memory_order_acquire);
    if (head_bytes == 0 || queued_pages == 0) {
        return current;
    }
    const ReadTargetPoolOptions& opts = _pool.options();
    uint64_t free_pages = _pool.free_pages().load(butil::memory_order_acquire);
    // Buddy pool stitches scattered pages across arenas; skip growth when
    // total free pages already satisfy all queued demand.
    if (free_pages >= queued_pages) {
        return current;
    }
    uint64_t pages_per_arena = opts.arena_size / opts.page_size;
    uint64_t deficit_pages = queued_pages - free_pages;
    uint64_t extra_arenas = (deficit_pages - 1) / pages_per_arena + 1;
    size_t max_arenas = opts.max_arena_count;
    size_t needed_for_queue = extra_arenas >= max_arenas - current
        ? max_arenas : current + static_cast<size_t>(extra_arenas);
    size_t min_for_head = (head_bytes - 1) / opts.arena_size + 1;
    return std::min(max_arenas, std::max(needed_for_queue, min_for_head));
}

void BuddyReadTargetAllocator::TriggerGrowthForWaiter(size_t /*waiter_bytes*/) {
    const ReadTargetPoolOptions& opts = _pool.options();
    size_t count = _pool.arena_count();
    if (count >= opts.max_arena_count) {
        return;
    }
    size_t target = DesiredArenaTarget(count);
    if (target > count) {
        _pool.RequestGrowth(count, target, false);
    }
}

int BuddyReadTargetAllocator::AllocateSync(size_t bytes, uint64_t affinity, ReadTarget* out) {
    if (bytes == 0 || out == nullptr) {
        return EINVAL;
    }
    if (bytes > _max_read_size) {
        return EMSGSIZE;
    }
    size_t count = _pool.arena_count();
    if (count == 0) {
        return EAGAIN;
    }
    const ReadTargetPoolOptions& opts = _pool.options();
    uint32_t pages = (bytes - 1) / opts.page_size + 1;
    if (_pool.free_pages().load(butil::memory_order_seq_cst) < pages) {
        return EAGAIN;
    }
    size_t first = affinity % count;
    const uint32_t arena_pages = opts.arena_size / opts.page_size;

    // Pass 1 (fast path): probe arenas one lock at a time for a single
    // contiguous extent, recording the first arena (preferring the affinity
    // arena) with enough scattered pages for a single-lock stitch pass.
    size_t stitch_hint = count;
    if (pages <= arena_pages) {
        for (size_t i = 0; i < count; ++i) {
            size_t idx = (first + i) % count;
            Arena* arena = _pool.arena(idx);
            uint32_t start = 0;
            bool got_contiguous = false;
            {
                std::lock_guard<butil::Mutex> lock(arena->mutex);
                if (arena->TakeContiguous(pages, &start)) {
                    _pool.free_pages().fetch_sub(pages, butil::memory_order_release);
                    got_contiguous = true;
                } else if (stitch_hint == count && arena->free_pages() >= pages) {
                    stitch_hint = idx;
                }
            }
            if (got_contiguous) {
                Span span{arena, start, pages};
                return BuildTargetFromSpans(bytes, &span, 1, out);
            }
        }
    }

    if (_pool.free_pages().load(butil::memory_order_seq_cst) < pages) {
        return EAGAIN;
    }

    // Pass 2 (single-arena stitch): when one arena has enough scattered pages,
    // gather fragments under a single arena lock without blocking unrelated arenas.
    butil::StackVector<Span, 8> spans;
    if (stitch_hint < count) {
        for (size_t i = 0; i < count; ++i) {
            Arena* arena = _pool.arena((stitch_hint + i) % count);
            {
                std::lock_guard<butil::Mutex> lock(arena->mutex);
                if (arena->free_pages() < pages) {
                    continue;
                }
                uint32_t start = 0;
                if (arena->TakeContiguous(pages, &start)) {
                    spans->push_back({arena, start, pages});
                } else {
                    uint32_t free_orders = arena->nonempty_orders();
                    CHECK_NE(0u, free_orders);
                    unsigned smallest_order = __builtin_ctz(free_orders);
                    size_t max_spans = ((pages - 1) >> smallest_order) + 1;
                    if (max_spans > 8) {
                        spans->reserve(max_spans);
                    }
                    uint32_t needed = pages;
                    while (free_orders != 0 && needed != 0) {
                        unsigned order = FloorOrder(free_orders);
                        free_orders &= ~(uint32_t{1} << order);
                        while (needed != 0) {
                            uint32_t n = arena->TakeOrder(order, needed, &start);
                            if (n == 0) {
                                break;
                            }
                            spans->push_back({arena, start, n});
                            needed -= n;
                        }
                    }
                    CHECK_EQ(0u, needed);
                }
                _pool.free_pages().fetch_sub(pages, butil::memory_order_release);
            }
            return BuildTargetFromSpans(bytes, spans->data(), spans->size(), out);
        }
        if (_pool.free_pages().load(butil::memory_order_seq_cst) < pages) {
            return EAGAIN;
        }
    }

    // Pass 3 (cross-arena slow path): lock published arenas in canonical index
    // order to stitch fragments across arenas.
    {
        butil::StackVector<std::unique_lock<butil::Mutex>, 8> locks;
        if (count > 8) {
            locks->reserve(count);
        }
        size_t total_free = 0;
        uint32_t free_orders = 0;
        for (size_t k = 0; k < count; ++k) {
            Arena* arena = _pool.arena(k);
            locks->emplace_back(arena->mutex);
            total_free += arena->free_pages();
            free_orders |= arena->nonempty_orders();
        }
        if (total_free < pages) {
            return EAGAIN;
        }
        // Re-check contiguous in case a block coalesced while acquiring locks.
        for (size_t i = 0; i < count; ++i) {
            Arena* arena = _pool.arena((first + i) % count);
            uint32_t start = 0;
            if (arena->TakeContiguous(pages, &start)) {
                spans->push_back({arena, start, pages});
                break;
            }
        }
        if (spans->empty()) {
            CHECK_NE(0u, free_orders);
            unsigned smallest_order = __builtin_ctz(free_orders);
            size_t max_spans = ((pages - 1) >> smallest_order) + 1;
            if (max_spans > 8) {
                spans->reserve(max_spans);
            }
            uint32_t needed = pages;
            while (free_orders != 0 && needed != 0) {
                unsigned order = FloorOrder(free_orders);
                free_orders &= ~(uint32_t{1} << order);
                for (size_t i = 0; i < count && needed != 0; ++i) {
                    Arena* arena = _pool.arena((first + i) % count);
                    while (needed != 0) {
                        uint32_t start = 0;
                        uint32_t n = arena->TakeOrder(order, needed, &start);
                        if (n == 0) {
                            break;
                        }
                        spans->push_back({arena, start, n});
                        needed -= n;
                    }
                }
            }
            CHECK_EQ(0u, needed);
        }
        _pool.free_pages().fetch_sub(pages, butil::memory_order_release);
    }
    return BuildTargetFromSpans(bytes, spans->data(), spans->size(), out);
}

ReadTargetFuture BuddyReadTargetAllocator::Allocate(size_t bytes, uint64_t affinity) {
    if (bytes == 0) {
        return ReadTargetFuture::Error(EINVAL);
    }
    if (bytes > _max_read_size) {
        return ReadTargetFuture::Error(EMSGSIZE);
    }
    // Fast path: approximate (anti-starvation) FIFO gate to avoid taking
    // _wait_mutex on every hit. A bounded number of in-flight threads crossing
    // this check during the 0 -> 1 queue transition may still claim pages ahead
    // of an enqueueing waiter, which is an intentional tradeoff. Once
    // _waiter_count >= 1 (held until ServeLoop fulfills and pops the head), all
    // subsequent arrivals queue behind existing waiters so the head cannot starve.
    if (_waiter_count.load(butil::memory_order_acquire) == 0) {
        ReadTarget target;
        int rc = AllocateSync(bytes, affinity, &target);
        if (rc == 0) {
            return ReadTargetFuture::Ready(std::move(target));
        }
        if (rc != EAGAIN) {
            return ReadTargetFuture::Error(rc);
        }
    }

    // Slow path: enqueue an async promise for background FIFO fulfillment.
    std::pair<ReadTargetPromise, ReadTargetFuture> pair = MakeReadTargetPromise();
    std::shared_ptr<WaitEntry> entry = std::make_shared<WaitEntry>();
    entry->bytes = bytes;
    entry->pages = (bytes - 1) / _pool.options().page_size + 1;
    entry->affinity = affinity;
    entry->tag = bthread_self_tag();
    entry->promise = std::move(pair.first);

    std::weak_ptr<BuddyReadTargetAllocator> weak_self = _self;
    std::weak_ptr<WaitEntry> weak_entry = entry;
    entry->promise.OnCancel([weak_self, weak_entry]() {
        std::shared_ptr<BuddyReadTargetAllocator> self = weak_self.lock();
        std::shared_ptr<WaitEntry> target = weak_entry.lock();
        if (self != nullptr && target != nullptr) {
            self->CancelWaiter(target);
        }
    });

    bool closed = false;
    bool should_serve = false;
    bool expand_for_tail = false;
    bthread_tag_t serve_tag = BTHREAD_TAG_DEFAULT;
    uint64_t serve_epoch = 0;
    {
        std::lock_guard<butil::Mutex> lock(_wait_mutex);
        if (_closed) {
            closed = true;
        } else {
            _queue.push_back(entry);
            entry->it = std::prev(_queue.end());
            entry->queued = true;
            _queued_pages_total += entry->pages;
            size_t prev = _waiter_count.fetch_add(1, butil::memory_order_relaxed);
            UpdateHeadBytesLocked();
            // Schedule ServeLoop when the queue transitions 0 -> 1, or when ServeLoop
            // is IDLE and the pool can still grow (e.g. after a transient growth
            // failure left a resident-sized head queued) so ServeLoop retries growth.
            // At max capacity, page releases and head cancellations wake ServeLoop.
            const bool can_grow = _pool.arena_count() < _pool.options().max_arena_count;
            if (prev == 0 || (_serve_state == ServeState::IDLE && can_grow)) {
                should_serve = ScheduleServeLocked(&serve_tag, &serve_epoch);
            }
            if (prev > 0 && can_grow) {
                expand_for_tail = true;
            }
        }
    }
    entry.reset();
    if (closed) {
        return ReadTargetFuture::Error(ECANCELED);
    }
    if (expand_for_tail) {
        TriggerGrowthForWaiter();
    }
    if (should_serve) {
        StartServe(serve_tag, serve_epoch);
    }
    return std::move(pair.second);
}

void BuddyReadTargetAllocator::CancelWaiter(const std::shared_ptr<WaitEntry>& entry) {
    ReadTargetPromise dropped;
    bool should_serve = false;
    bthread_tag_t serve_tag = BTHREAD_TAG_DEFAULT;
    uint64_t serve_epoch = 0;
    {
        std::lock_guard<butil::Mutex> lock(_wait_mutex);
        if (!entry->queued) {
            return;
        }
        const bool was_head = (entry->it == _queue.begin());
        dropped = std::move(entry->promise);
        entry->queued = false;
        _queued_pages_total -= entry->pages;
        _queue.erase(entry->it);
        _waiter_count.fetch_sub(1, butil::memory_order_release);
        UpdateHeadBytesLocked();
        if (was_head) {
            should_serve = ScheduleServeLocked(&serve_tag, &serve_epoch);
        }
    }
    if (should_serve) {
        StartServe(serve_tag, serve_epoch);
    }
}

void BuddyReadTargetAllocator::WakeServe() {
    std::shared_ptr<BuddyReadTargetAllocator> self = _self.lock();
    if (self == nullptr) {
        return;
    }
    bool should_serve = false;
    bthread_tag_t serve_tag = BTHREAD_TAG_DEFAULT;
    uint64_t serve_epoch = 0;
    {
        std::lock_guard<butil::Mutex> lock(_wait_mutex);
        should_serve = ScheduleServeLocked(&serve_tag, &serve_epoch);
    }
    if (should_serve) {
        StartServe(serve_tag, serve_epoch);
    }
}

void BuddyReadTargetAllocator::OnGrowthFailed(int error) {
    CHECK_GT(error, 0);
    std::shared_ptr<BuddyReadTargetAllocator> self = _self.lock();
    if (self == nullptr) {
        return;
    }
    std::vector<ReadTargetPromise> rejected;
    bool should_serve = false;
    bthread_tag_t serve_tag = BTHREAD_TAG_DEFAULT;
    uint64_t serve_epoch = 0;
    {
        std::lock_guard<butil::Mutex> lock(_wait_mutex);
        if (_closed || _queue.empty()) {
            return;
        }
        bool head_changed = false;
        uint64_t resident = _pool.arena_count() * _pool.options().arena_size;
        for (std::list<std::shared_ptr<WaitEntry>>::iterator it = _queue.begin();
             it != _queue.end();) {
            if ((*it)->bytes > resident) {
                if (it == _queue.begin()) {
                    head_changed = true;
                }
                (*it)->queued = false;
                _queued_pages_total -= (*it)->pages;
                rejected.push_back(std::move((*it)->promise));
                it = _queue.erase(it);
                _waiter_count.fetch_sub(1, butil::memory_order_release);
            } else {
                ++it;
            }
        }
        if (!rejected.empty()) {
            UpdateHeadBytesLocked();
            if (head_changed && !_queue.empty()) {
                should_serve = ScheduleServeLocked(&serve_tag, &serve_epoch);
            }
        }
    }
    for (ReadTargetPromise& p : rejected) {
        p.SetError(error);
    }
    if (should_serve) {
        StartServe(serve_tag, serve_epoch);
    }
}

void BuddyReadTargetAllocator::StartServe(bthread_tag_t tag, uint64_t epoch) {
    std::shared_ptr<BuddyReadTargetAllocator> self = _self.lock();
    if (self == nullptr) {
        std::lock_guard<butil::Mutex> lock(_wait_mutex);
        if (_serve_state == ServeState::SCHEDULED && _serve_epoch == epoch) {
            _serve_state = ServeState::IDLE;
        }
        return;
    }
    struct ServeTask {
        std::shared_ptr<BuddyReadTargetAllocator> pool;
        uint64_t epoch;
    };
    auto task = new ServeTask{std::move(self), epoch};
    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    attr.tag = tag;
    bthread_t tid;
    if (bthread_start_background(&tid, &attr, [](void* arg) -> void* {
            std::unique_ptr<ServeTask> holder(static_cast<ServeTask*>(arg));
            holder->pool->ServeLoop(holder->epoch);
            return nullptr;
        }, task) == 0) {
        return;
    }
    // Extreme OOM fallback: run ServeLoop synchronously to avoid missed wakeups.
    // _serve_state != IDLE ensures any nested Release() sets RETRY without recursing.
    self = std::move(task->pool);
    delete task;
    ServeLoop(epoch);
}

void BuddyReadTargetAllocator::ServeLoop(uint64_t epoch) {
    std::unique_lock<butil::Mutex> lock(_wait_mutex);
    if (_serve_state != ServeState::SCHEDULED || _serve_epoch != epoch) {
        return;
    }
    _serve_state = ServeState::RUNNING;
    for (;;) {
        // Drop already-cancelled head entries before attempting allocation.
        // IsCancelled() is a lock-free atomic load (no SharedState::mutex), and
        // popped promises are moved to `dropped` so they are destroyed outside
        // _wait_mutex.
        std::vector<ReadTargetPromise> dropped;
        while (!_queue.empty() && _queue.front()->promise.IsCancelled()) {
            _queue.front()->queued = false;
            _queued_pages_total -= _queue.front()->pages;
            dropped.push_back(std::move(_queue.front()->promise));
            _queue.pop_front();
            _waiter_count.fetch_sub(1, butil::memory_order_release);
        }
        UpdateHeadBytesLocked();
        if (_closed || _queue.empty()) {
            _serve_state = ServeState::IDLE;
            lock.unlock();
            dropped.clear();
            return;
        }
        // Snapshot the head while leaving it in _queue (keeping _waiter_count >= 1
        // so new Allocate() calls stay on the slow path), then release _wait_mutex
        // before calling AllocateSync(). Never hold _wait_mutex across arena locks:
        // Release() locks arena mutex then calls WakeServe() -> _wait_mutex.
        std::shared_ptr<WaitEntry> head = _queue.front();
        const size_t bytes = head->bytes;
        const uint64_t affinity = head->affinity;
        // Clear any RETRY latched during the previous iteration before unlocking.
        _serve_state = ServeState::RUNNING;
        lock.unlock();
        dropped.clear();

        ReadTarget candidate;
        int rc = AllocateSync(bytes, affinity, &candidate);
        if (rc != 0) {
            candidate.clear();
        }

        lock.lock();
        if (_closed || _queue.empty() || _queue.front() != head ||
            head->promise.IsCancelled()) {
            // The head changed or was cancelled while we were unlocked. Release
            // `candidate` outside _wait_mutex (its deleter calls Release() ->
            // WakeServe() -> _wait_mutex), while keeping _serve_state != IDLE
            // and looping back immediately. Because this worker stays active
            // until re-checking _queue after pages are returned, any waiter
            // already queued or arriving during candidate.clear() cannot miss a
            // wakeup.
            lock.unlock();
            head.reset();
            candidate.clear();
            lock.lock();
            continue;
        }
        if (rc == EAGAIN) {
            // If a release/growth/head-change wakeup arrived while unlocked in
            // AllocateSync(), ScheduleServeLocked() moved _serve_state to RETRY;
            // re-try before going back to IDLE.
            if (_serve_state == ServeState::RETRY) {
                continue;
            }
            _serve_state = ServeState::IDLE;
            lock.unlock();
            head.reset();
            TriggerGrowthForWaiter(bytes);
            return;
        }
        head->queued = false;
        _queued_pages_total -= head->pages;
        ReadTargetPromise promise = std::move(head->promise);
        _queue.pop_front();
        _waiter_count.fetch_sub(1, butil::memory_order_release);
        UpdateHeadBytesLocked();
        lock.unlock();
        head.reset();

        // Deliver outside _wait_mutex while _serve_state remains active. Even
        // if cancelled right before SetValue(), SetValue() returns false and
        // releases `candidate` outside locks, and the next iteration re-checks
        // _queue for any waiter that arrived concurrently.
        if (rc == 0) {
            promise.SetValue(std::move(candidate));
        } else {
            promise.SetError(rc > 0 ? rc : EINVAL);
        }
        candidate.clear();

        lock.lock();
    }
}

int BuddyReadTargetAllocator::BuildTargetFromSpans(size_t bytes, const Span* spans,
                                                   size_t span_count, ReadTarget* out) {
    ReadTarget target;
    std::shared_ptr<BuddyReadTargetAllocator> pool = shared_from_this();
    const size_t page_size = _pool.options().page_size;
    size_t remaining = bytes;
    for (size_t i = 0; i < span_count; ++i) {
        Span span = spans[i];
        char* start = span.arena->data + span.start * page_size;
        uint32_t length = std::min<size_t>(remaining, span.pages * page_size);
        int rc = target.Append(start, length, span.arena->keys,
                               [pool, span](void*) { pool->Release(span); },
                               butil::IOBuf::RdmaAccess::REMOTE_READ);
        if (rc != 0) {
            for (size_t j = i; j < span_count; ++j) {
                Release(spans[j]);
            }
            return rc;
        }
        remaining -= length;
    }
    out->swap(target);
    return 0;
}

void BuddyReadTargetAllocator::Release(Span span) {
    // seq_cst on _free_pages and _head_bytes pairs with UpdateHeadBytesLocked()
    // and AllocateSync() so fast-path releases skip _wait_mutex without lost wakeups.
    uint64_t free_after = 0;
    {
        std::lock_guard<butil::Mutex> lock(span.arena->mutex);
        span.arena->Release(span.start, span.pages);
        free_after = _pool.free_pages().fetch_add(
            span.pages, butil::memory_order_seq_cst) + span.pages;
    }
    size_t head_bytes = _head_bytes.load(butil::memory_order_seq_cst);
    if (BAIDU_UNLIKELY(head_bytes != 0) &&
        free_after * _pool.options().page_size >= head_bytes) {
        WakeServe();
    }
}

std::shared_ptr<ReadTargetAllocator> NewBuddyReadTargetAllocator(
        const ReadTargetPoolOptions& options) {
    std::shared_ptr<BuddyReadTargetAllocator> pool;
    int rc = BuddyReadTargetAllocator::Create(options, &pool);
    if (rc != 0) {
        errno = rc;
        return nullptr;
    }
    return pool;
}

namespace {
BUTIL_THREAD_LOCAL(const size_t, ContiguousPoolThreadId, butil::PlatformThread::CurrentId());

class ContiguousMemoryPool final : public RegisteredBlockProvider {
public:
    explicit ContiguousMemoryPool(ReadTargetPoolOptions options)
        : _max_block_size(MaxReadBulkSize(options.arena_size))
        , _pool(std::move(options), "brpc_rdma_reg") {}
    DISALLOW_COPY_AND_ASSIGN(ContiguousMemoryPool);

    int Init(std::weak_ptr<void> owner) {
        _pool.SetOwner(std::move(owner));
        return _max_block_size == 0 ? 0 : _pool.AddArenas(_pool.options().arena_count);
    }

    uint64_t MaxBlockSize() const override { return _max_block_size; }

    int Allocate(size_t size, MemoryBlock* out) override {
        if (size == 0 || out == nullptr) {
            return EINVAL;
        }
        if (size > _max_block_size) {
            return EMSGSIZE;
        }
        const ReadTargetPoolOptions& opts = _pool.options();
        uint32_t pages = (size - 1) / opts.page_size + 1;
        size_t count = _pool.arena_count();
        size_t first = count <= 1 ? 0 : ContiguousPoolThreadId();
        for (size_t i = 0; i < count; ++i) {
            LockedBuddyArena* arena = _pool.arena((first + i) % count);
            uint32_t start = 0;
            {
                std::lock_guard<butil::Mutex> lock(arena->mutex);
                if (!arena->TakeContiguous(pages, &start)) {
                    continue;
                }
            }
            out->data = arena->data + start * opts.page_size;
            out->size = pages * opts.page_size;
            out->keys = arena->keys;
            out->access = butil::IOBuf::RdmaAccess::REMOTE_READ;
            return 0;
        }
        if (count < opts.max_arena_count) {
            _pool.RequestGrowth(count, count + 1, /*exact_match_count=*/true);
        }
        return EAGAIN;
    }

    void Deallocate(void* data, size_t size) override {
        const ReadTargetPoolOptions& opts = _pool.options();
        uintptr_t address = reinterpret_cast<uintptr_t>(data);
        size_t count = _pool.arena_count();
        for (size_t i = 0; i < count; ++i) {
            LockedBuddyArena* arena = _pool.arena(i);
            uintptr_t base = reinterpret_cast<uintptr_t>(arena->data);
            if (address < base || address - base >= opts.arena_size) {
                continue;
            }
            size_t offset = address - base;
            CHECK_GT(size, 0u);
            CHECK_LE(size, opts.arena_size - offset);
            CHECK_EQ(offset % opts.page_size, 0u);
            CHECK_EQ(size % opts.page_size, 0u);
            std::lock_guard<butil::Mutex> lock(arena->mutex);
            arena->Release(offset / opts.page_size, size / opts.page_size);
            return;
        }
        LOG(FATAL) << "Address outside READ memory pool: " << data;
    }

private:
    const uint32_t _max_block_size;
    GrowableArenaPool _pool;
};

std::shared_ptr<RegisteredBlockProvider> MakeContiguousPool(ReadTargetPoolOptions options) {
    int rc = ConfigurePool(&options);
    if (rc != 0) {
        errno = rc;
        return nullptr;
    }
    std::shared_ptr<ContiguousMemoryPool> pool =
        std::make_shared<ContiguousMemoryPool>(std::move(options));
    rc = pool->Init(pool);
    if (rc != 0) {
        pool.reset();
        errno = rc;
        return nullptr;
    }
    return pool;
}
}  // namespace

uint64_t ReadTargetAllocator::MaxReadSize() const {
    return MaxReadBulkSize(UINT64_MAX);
}

class SyncReadTargetAllocator final : public ReadTargetAllocator {
public:
    explicit SyncReadTargetAllocator(std::shared_ptr<RegisteredBlockProvider> provider)
        : _max_block_size(provider->MaxBlockSize())
        , _provider(std::move(provider)) {}
    DISALLOW_COPY_AND_ASSIGN(SyncReadTargetAllocator);

    uint64_t MaxReadSize() const override { return MaxReadBulkSize(_max_block_size); }

    ReadTargetFuture Allocate(size_t bytes, uint64_t) override {
        if (bytes == 0) {
            return ReadTargetFuture::Error(EINVAL);
        }
        if (bytes > MaxReadSize()) {
            return ReadTargetFuture::Error(EMSGSIZE);
        }
        MemoryBlock mem;
        int rc = _provider->Allocate(bytes, &mem);
        if (rc != 0) {
            if (rc < 0) {
                LOG_EVERY_SECOND(ERROR) << "Registered block provider returned invalid error " << rc;
                rc = EINVAL;
            }
            return ReadTargetFuture::Error(rc);
        }

        if (mem.data == nullptr || mem.size < bytes ||
            mem.size - 1 > UINTPTR_MAX - reinterpret_cast<uintptr_t>(mem.data)) {
            LOG_EVERY_SECOND(ERROR) << "Invalid block for " << bytes << "-byte READ target: data="
                                    << mem.data << " size=" << mem.size;
            _provider->Deallocate(mem.data, mem.size);
            return ReadTargetFuture::Error(EINVAL);
        }

        ReadTarget target;
        rc = target.Append(mem.data, bytes, mem.keys,
                           [provider = _provider, capacity = mem.size](void* data) {
                               provider->Deallocate(data, capacity);
                           }, mem.access);
        if (rc != 0) {
            _provider->Deallocate(mem.data, mem.size);
            return ReadTargetFuture::Error(rc);
        }
        return ReadTargetFuture::Ready(std::move(target));
    }

private:
    const uint64_t _max_block_size;
    std::shared_ptr<RegisteredBlockProvider> _provider;
};

std::shared_ptr<ReadTargetAllocator> MakeSyncReadTargetAllocator(
        std::shared_ptr<RegisteredBlockProvider> provider) {
    if (provider == nullptr) {
        return nullptr;
    }
    return std::make_shared<SyncReadTargetAllocator>(std::move(provider));
}

std::shared_ptr<RegisteredBlockProvider> detail::CreateFixedBlockPool(
        const ReadTargetPoolOptions& options) {
    ReadTargetPoolOptions config = options;
    config.max_arena_count = config.arena_count;
    return MakeContiguousPool(std::move(config));
}

std::shared_ptr<ReadTargetAllocator> NewContiguousReadTargetAllocator(
        const ReadTargetPoolOptions& options) {
    return MakeSyncReadTargetAllocator(detail::CreateFixedBlockPool(options));
}

int detail::GetReadSourcePoolOptions(ReadTargetPoolOptions* options) {
    uint32_t limit_mb = FLAGS_rdma_read_source_pool_mb;
    uint32_t initial_mb = std::min(FLAGS_rdma_read_source_pool_initial_mb, limit_mb);
    uint32_t arena_mb = FLAGS_rdma_read_source_pool_arena_mb;
    if (!IsPowerOfTwo(arena_mb) || arena_mb > (butil::IOBuf::MAX_USER_DATA_SIZE >> 20)) {
        LOG(WARNING) << "rdma_read_source_pool_arena_mb=" << arena_mb
                     << " must be a power of two between 1 and 2048";
        return EINVAL;
    }
    if (initial_mb == 0 || initial_mb % arena_mb != 0 || limit_mb % arena_mb != 0) {
        LOG(WARNING) << "READ source pool sizes must be positive multiples of " << arena_mb
                     << " MiB, got initial=" << initial_mb << " MiB, maximum=" << limit_mb << " MiB";
        return EINVAL;
    }
    if (size_t{limit_mb} > (SIZE_MAX >> 20)) {
        LOG(WARNING) << "rdma_read_source_pool_mb exceeds the addressable pool size";
        return EOVERFLOW;
    }
    options->arena_size = size_t{arena_mb} << 20;
    options->arena_count = initial_mb / arena_mb;
    options->max_arena_count = limit_mb / arena_mb;
    return 0;
}

namespace {
struct DefaultReadSourcePool {
    std::shared_ptr<RegisteredBlockProvider> provider;
    int error{0};
};

DefaultReadSourcePool GetDefaultReadSourcePool() {
    if (FLAGS_rdma_read_source_pool_mb == 0 || MaxReadBulkSize(UINT64_MAX) == 0) {
        return {nullptr, 0};
    }
    if (!IsRdmaAvailable()) {
        return {nullptr, ENODEV};
    }
    static const DefaultReadSourcePool pool = []() -> DefaultReadSourcePool {
        ReadTargetPoolOptions options;
        int error = detail::GetReadSourcePoolOptions(&options);
        if (error != 0) {
            return {nullptr, error};
        }
        std::shared_ptr<RegisteredBlockProvider> provider = MakeContiguousPool(options);
        error = provider != nullptr ? 0 : errno;
        PLOG_IF(WARNING, provider == nullptr)
            << "Cannot initialize the default READ source pool: " << options.arena_size
            << " bytes per arena, initial=" << options.arena_count
            << ", maximum=" << options.max_arena_count;
        return {std::move(provider), error};
    }();
    return pool;
}
}  // namespace

std::shared_ptr<RegisteredBlockProvider> GetDefaultReadSourceBlockProvider() {
    return GetDefaultReadSourcePool().provider;
}

int WarmUpDefaultReadSourcePool() {
    return GetDefaultReadSourcePool().error;
}

namespace {
struct ReadTargetAllocatorConfig {
    enum State { CONFIGURABLE, INITIALIZING, READY };

    int Initialize(ReceiveAllocatorConfig* selected);

    bthread::Mutex mutex;
    bthread::ConditionVariable changed;
    std::shared_ptr<ReadTargetAllocator> allocator;
    butil::atomic<State> state{CONFIGURABLE};
};

ReadTargetAllocatorConfig& GetAllocatorConfig() {
    static ReadTargetAllocatorConfig config;
    return config;
}
}  // namespace

int SetReadTargetAllocator(std::shared_ptr<ReadTargetAllocator> allocator) {
    if (allocator == nullptr) {
        return EINVAL;
    }
    ReadTargetAllocatorConfig& config = GetAllocatorConfig();
    std::lock_guard<bthread::Mutex> lock(config.mutex);
    if (config.state.load(butil::memory_order_relaxed) != ReadTargetAllocatorConfig::CONFIGURABLE) {
        return EBUSY;
    }
    config.allocator.swap(allocator);
    return 0;
}

static int CreateDefaultReceivePool(std::shared_ptr<ReadTargetAllocator>* out) {
    if (FLAGS_rdma_read_pool_initial_mb == 0 || FLAGS_rdma_read_pool_mb == 0) {
        LOG(ERROR) << "rdma_read_pool_initial_mb and rdma_read_pool_mb must be positive";
        return EINVAL;
    }
    ReadTargetPoolOptions options;
    uint32_t initial_mb = std::min(FLAGS_rdma_read_pool_initial_mb, FLAGS_rdma_read_pool_mb);
    if (size_t{FLAGS_rdma_read_pool_mb} > (SIZE_MAX >> 20)) {
        LOG(ERROR) << "rdma_read_pool_mb exceeds the addressable pool size";
        return EOVERFLOW;
    }
    size_t limit_bytes = size_t{FLAGS_rdma_read_pool_mb} << 20;
    size_t initial_bytes = size_t{initial_mb} << 20;
    options.arena_size = DefaultArenaSize(options.page_size);
    // Both sizes are multiples of 1 MiB and arena_size is a power of two >= 64 KiB.
    while (initial_bytes % options.arena_size != 0 || limit_bytes % options.arena_size != 0) {
        options.arena_size /= 2;
    }
    options.arena_count = initial_bytes / options.arena_size;
    options.max_arena_count = limit_bytes / options.arena_size;
    std::shared_ptr<BuddyReadTargetAllocator> pool;
    int rc = BuddyReadTargetAllocator::Create(options, &pool);
    if (rc == 0) {
        *out = std::move(pool);
    }
    return rc;
}

int ReadTargetAllocatorConfig::Initialize(ReceiveAllocatorConfig* selected) {
    std::unique_lock<bthread::Mutex> lock(mutex);
    while (state.load(butil::memory_order_relaxed) == INITIALIZING) {
        changed.wait(lock);
    }
    if (state.load(butil::memory_order_relaxed) == READY) {
        return 0;
    }
    state.store(INITIALIZING, butil::memory_order_relaxed);
    std::shared_ptr<ReadTargetAllocator> candidate = std::move(allocator);
    lock.unlock();

    int rc = candidate != nullptr ? 0 : CreateDefaultReceivePool(&candidate);
    if (rc == 0) {
        selected->max_bytes = MaxReadBulkSize(candidate->MaxReadSize());
        selected->allocator = std::move(candidate);
    } else {
        LOG(ERROR) << "Failed to create RDMA READ target pool: " << berror(rc);
    }
    lock.lock();
    state.store(rc == 0 ? READY : CONFIGURABLE, butil::memory_order_release);
    lock.unlock();
    changed.notify_all();
    return rc;
}

int GetReceiveAllocator(ReceiveAllocatorConfig* out) {
    if (!IsRdmaAvailable()) {
        return ENODEV;
    }
    ReadTargetAllocatorConfig& config = GetAllocatorConfig();
    static ReceiveAllocatorConfig selected;
    if (config.state.load(butil::memory_order_acquire) != ReadTargetAllocatorConfig::READY) {
        int rc = config.Initialize(&selected);
        if (rc != 0) {
            return rc;
        }
    }
    if (out != nullptr) {
        *out = selected;
    }
    return 0;
}

}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_WITH_RDMA
