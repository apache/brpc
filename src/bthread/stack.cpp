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

// bthread - An M:N threading library to make applications more concurrent.

// Date: Sun Sep  7 22:37:39 CST 2014

#include <unistd.h>                               // getpagesize
#include <sys/mman.h>                             // mmap, munmap, mprotect, madvise
#include <algorithm>                              // std::max
#include <stdlib.h>                               // atoi, malloc, free
#include <string>
#include "butil/macros.h"                          // BAIDU_CASSERT
#include "butil/reloadable_flags.h"
#include "butil/threading/platform_thread.h"
#include "butil/third_party/dynamic_annotations/dynamic_annotations.h" // RunningOnValgrind
#include "butil/third_party/valgrind/valgrind.h"   // VALGRIND_STACK_REGISTER
#include "bvar/passive_status.h"
#include "bthread/types.h"                        // BTHREAD_STACKTYPE_*
#include "bthread/stack.h"

DEFINE_int32(stack_size_small, 32768, "size of small stacks");
DEFINE_int32(stack_size_normal, 1048576, "size of normal stacks");
DEFINE_int32(stack_size_large, 8388608, "size of large stacks");
DEFINE_int32(guard_page_size, 4096, "size of guard page, allocate stacks by malloc if it's 0(not recommended)");
DEFINE_int32(tc_stack_small, 32, "maximum small stacks cached by each thread");
DEFINE_int32(tc_stack_normal, 8, "maximum normal stacks cached by each thread");
DEFINE_int32(bthread_stack_trim_idle_s, 0,
             "Release memory of stacks idle in the global pool for this many "
             "seconds, 0 disables (Linux only, unsupported under ASan)");
BUTIL_VALIDATE_GFLAG(bthread_stack_trim_idle_s, butil::NonNegativeInteger);
DEFINE_int32(bthread_stack_trim_batch_size, 64,
             "Object budget per idle stack trimming batch; whole chunks may "
             "exceed it by up to 63 stacks (must be positive)");
BUTIL_VALIDATE_GFLAG(bthread_stack_trim_batch_size, butil::PositiveInteger);
DEFINE_int32(bthread_stack_cache_max, 0,
             "Maximum number of mapped bthread stacks including active, "
             "thread-cached and pooled ones; the background trimmer unmaps "
             "idle stacks in the global pool to get back under the limit, "
             "possibly overshooting by less than one thread-cache chunk, "
             "0 disables (Linux only, unsupported under ASan)");
BUTIL_VALIDATE_GFLAG(bthread_stack_cache_max, butil::NonNegativeInteger);
DEFINE_int32(bthread_stack_unmap_idle_s, 0,
             "Release virtual mapping of stacks idle in the global pool for "
             "this many seconds, 0 disables (Linux only, unsupported under ASan)");
BUTIL_VALIDATE_GFLAG(bthread_stack_unmap_idle_s, butil::NonNegativeInteger);

namespace bthread {

BAIDU_CASSERT(BTHREAD_STACKTYPE_PTHREAD == STACK_TYPE_PTHREAD, must_match);
BAIDU_CASSERT(BTHREAD_STACKTYPE_SMALL == STACK_TYPE_SMALL, must_match);
BAIDU_CASSERT(BTHREAD_STACKTYPE_NORMAL == STACK_TYPE_NORMAL, must_match);
BAIDU_CASSERT(BTHREAD_STACKTYPE_LARGE == STACK_TYPE_LARGE, must_match);
BAIDU_CASSERT(STACK_TYPE_MAIN == 0, must_be_0);

static butil::static_atomic<int64_t> s_stack_count = BUTIL_STATIC_ATOMIC_INIT(0);
static int64_t get_stack_count(void*) {
    return s_stack_count.load(butil::memory_order_relaxed);
}
static bvar::PassiveStatus<int64_t> bvar_stack_count(
    "bthread_stack_count", get_stack_count, nullptr);

int allocate_stack_storage(StackStorage* s, int stacksize_in, int guardsize_in) {
    const static int PAGESIZE = getpagesize();
    const int PAGESIZE_M1 = PAGESIZE - 1;
    const int MIN_STACKSIZE = PAGESIZE * 2;
    const int MIN_GUARDSIZE = PAGESIZE;

    // Align stacksize
    const int stacksize =
        (std::max(stacksize_in, MIN_STACKSIZE) + PAGESIZE_M1) &
        ~PAGESIZE_M1;

    if (guardsize_in <= 0) {
        void* mem = malloc(stacksize);
        if (nullptr == mem) {
            PLOG_EVERY_SECOND(ERROR) << "Fail to malloc (size="
                                     << stacksize << ")";
            return -1;
        }
        s_stack_count.fetch_add(1, butil::memory_order_relaxed);
        s->bottom = (char*)mem + stacksize;
        s->stacksize = stacksize;
        s->guardsize = 0;
        if (RunningOnValgrind()) {
            s->valgrind_stack_id = VALGRIND_STACK_REGISTER(
                s->bottom, (char*)s->bottom - stacksize);
        } else {
            s->valgrind_stack_id = 0;
        }
        return 0;
    } else {
        // Align guardsize
        const int guardsize =
            (std::max(guardsize_in, MIN_GUARDSIZE) + PAGESIZE_M1) &
            ~PAGESIZE_M1;

        const int memsize = stacksize + guardsize;
        void* const mem = mmap(nullptr, memsize, (PROT_READ | PROT_WRITE),
                               (MAP_PRIVATE | MAP_ANONYMOUS), -1, 0);

        if (MAP_FAILED == mem) {
            PLOG_EVERY_SECOND(ERROR) 
                << "Fail to mmap size=" << memsize << " stack_count="
                << s_stack_count.load(butil::memory_order_relaxed)
                << ", possibly limited by /proc/sys/vm/max_map_count";
            // may fail due to limit of max_map_count (65536 in default)
            return -1;
        }

        void* aligned_mem = (void*)(((intptr_t)mem + PAGESIZE_M1) & ~PAGESIZE_M1);
        if (aligned_mem != mem) {
            LOG_ONCE(ERROR) << "addr=" << mem << " returned by mmap is not "
                "aligned by pagesize=" << PAGESIZE;
        }
        const int offset = (char*)aligned_mem - (char*)mem;
        if (guardsize <= offset ||
            mprotect(aligned_mem, guardsize - offset, PROT_NONE) != 0) {
            munmap(mem, memsize);
            PLOG_EVERY_SECOND(ERROR) 
                << "Fail to mprotect " << (void*)aligned_mem << " length="
                << guardsize - offset; 
            return -1;
        }

        s_stack_count.fetch_add(1, butil::memory_order_relaxed);
        s->bottom = (char*)mem + memsize;
        s->stacksize = stacksize;
        s->guardsize = guardsize;
        if (RunningOnValgrind()) {
            s->valgrind_stack_id = VALGRIND_STACK_REGISTER(
                s->bottom, (char*)s->bottom - stacksize);
        } else {
            s->valgrind_stack_id = 0;
        }
        return 0;
    }
}

#if defined(UNIT_TEST)
// Replace only when no other thread is releasing stacks.
int (*g_stack_munmap)(void*, size_t) = ::munmap;
#endif

int deallocate_stack_storage(StackStorage* s) {
    const int memsize = s->stacksize + s->guardsize;
    if ((uintptr_t)s->bottom <= (uintptr_t)memsize) {
        return 0;
    }
    if (s->guardsize == 0) {
        free((char*)s->bottom - memsize);
    } else {
#if defined(UNIT_TEST)
        int rc = g_stack_munmap((char*)s->bottom - memsize, memsize);
#else
        int rc = munmap((char*)s->bottom - memsize, memsize);
#endif
        if (rc != 0) {
            PLOG_EVERY_SECOND(ERROR) << "Fail to munmap stack size=" << memsize;
            // The mapping is still alive; keep it owned and counted.
            return -1;
        }
    }
    if (RunningOnValgrind()) {
        VALGRIND_STACK_DEREGISTER(s->valgrind_stack_id);
    }
    s_stack_count.fetch_sub(1, butil::memory_order_relaxed);
    return 0;
}

int* SmallStackClass::stack_size_flag = &FLAGS_stack_size_small;
int* NormalStackClass::stack_size_flag = &FLAGS_stack_size_normal;
int* LargeStackClass::stack_size_flag = &FLAGS_stack_size_large;

#if defined(BTHREAD_STACK_TRIM_SUPPORTED)

#if defined(UNIT_TEST)
// Replace only when no other thread is trimming stacks.
int (*g_stack_madvise)(void*, size_t, int) = ::madvise;
#endif

namespace internal {

static butil::static_atomic<int64_t> s_trimmed_count = BUTIL_STATIC_ATOMIC_INIT(0);
static int64_t get_trimmed_count(void*) {
    return s_trimmed_count.load(butil::memory_order_relaxed);
}
static bvar::PassiveStatus<int64_t> bvar_trimmed_count(
    "bthread_stack_trimmed_count", get_trimmed_count, nullptr);

static butil::static_atomic<int64_t> s_evicted_count = BUTIL_STATIC_ATOMIC_INIT(0);
static int64_t get_evicted_count(void*) {
    return s_evicted_count.load(butil::memory_order_relaxed);
}
static bvar::PassiveStatus<int64_t> bvar_evicted_count(
    "bthread_stack_evicted_count", get_evicted_count, nullptr);

// Runtime updates via SetCommandLineOption hold the gflags registry lock.
// Read through the same registry, once per round, never on get/return_stack.
static int read_trim_flag(const char* name) {
    std::string value;
    CHECK(GFLAGS_NAMESPACE::GetCommandLineOption(name, &value)) << name;
    return atoi(value.c_str());  // The registry formats a validated int32.
}

template <typename StackClass>
static size_t trim_idle_stacks(int64_t idle_us, size_t batch_size) {
    typedef typename StackFactory<StackClass>::Wrapper Wrapper;
    size_t released = 0;
    int error = 0;
    auto fn = [&released, &error](Wrapper* w) noexcept {
        StackStorage& s = w->storage;
        // malloc owns unguarded stacks. Already processed stacks can return
        // to the free list when a borrowed chunk is flushed from TLS.
        if (w->context == nullptr || s.guardsize == 0) {
            return;
        }
        void* low = (char*)s.bottom - s.stacksize;
#if defined(UNIT_TEST)
        int rc = g_stack_madvise(low, s.stacksize, MADV_DONTNEED);
#else
        int rc = madvise(low, s.stacksize, MADV_DONTNEED);
#endif
        // An error can follow partial reclamation across VMAs. Never resume
        // the old continuation, even on failure; get_stack rebuilds it.
        w->context = nullptr;
        if (rc == 0) {
            ++released;
        } else {
            error = errno;
        }
    };
    size_t n = butil::process_idle_objects<Wrapper>(
        idle_us, batch_size, fn);
    if (released != 0) {
        s_trimmed_count.fetch_add(released, butil::memory_order_relaxed);
    }
    if (error != 0) {
        errno = error;
        PLOG_EVERY_SECOND(ERROR) << "Fail to madvise idle stacks";
    }
    return n;
}

struct ReclaimResult {
    size_t attempted;
    size_t released;

    void add(ReclaimResult other) {
        attempted += other.attempted;
        released += other.released;
    }
};

template <typename StackClass>
static ReclaimResult reclaim_idle_stacks(int64_t idle_us, size_t max_items) {
    typedef typename StackFactory<StackClass>::Wrapper Wrapper;
    size_t released = 0;
    auto fn = [&released](Wrapper* w) noexcept {
        if (w->unmap_storage()) {
            ++released;
            return true;
        }
        // Already-unmapped wrappers need no retry. A still-mapped wrapper
        // stays eligible for borrowing and for the next reclaim attempt.
        return Wrapper::is_unmapped(w);
    };
    size_t n = butil::reclaim_idle_objects<Wrapper>(idle_us, max_items, fn);
    if (released != 0) {
        s_evicted_count.fetch_add(released, butil::memory_order_relaxed);
    }
    return {n, released};
}

template <typename StackClass>
static size_t trim_one_batch(int idle_s, size_t batch_size) {
    if (idle_s <= 0) {
        return 0;
    }
    size_t n = trim_idle_stacks<StackClass>(
        static_cast<int64_t>(idle_s) * 1000000, batch_size);
    if (n != 0) {
        // Spread madvise work across batches when the idle backlog is large.
        butil::PlatformThread::Sleep(butil::TimeDelta::FromMilliseconds(10));
    }
    return n;
}

template <typename StackClass>
static size_t unmap_one_batch(int idle_s, size_t batch_size) {
    if (idle_s <= 0) {
        return 0;
    }
    ReclaimResult r = reclaim_idle_stacks<StackClass>(
        static_cast<int64_t>(idle_s) * 1000000, batch_size);
    if (r.released != 0) {
        // Spread munmap work across batches when the idle backlog is large.
        butil::PlatformThread::Sleep(butil::TimeDelta::FromMilliseconds(10));
    }
    return r.released;
}

template <typename StackClass>
static ReclaimResult evict_cache_max_batch(int cache_max, size_t batch_size) {
    if (cache_max <= 0) {
        return {};
    }
    // Shared by all stack types, so re-read before each type.
    const int64_t excess =
        s_stack_count.load(butil::memory_order_relaxed) - cache_max;
    if (excess <= 0) {
        return {};
    }
    // Only evict the excess. Whole chunks are reclaimed, so this may still
    // overshoot by less than one thread-cache chunk of this stack type.
    const size_t budget = std::min<int64_t>(excess, batch_size);
    return reclaim_idle_stacks<StackClass>(0, budget);
}

static ReclaimResult evict_cache_max_round(int cache_max, size_t batch_size) {
    ReclaimResult r = evict_cache_max_batch<SmallStackClass>(
        cache_max, batch_size);
    r.add(evict_cache_max_batch<NormalStackClass>(cache_max, batch_size));
    r.add(evict_cache_max_batch<LargeStackClass>(cache_max, batch_size));
    return r;
}

static void* stack_trim_thread(void*) {
    butil::PlatformThread::SetNameSimple("bthread_trim");
    for (;;) {
        const int cache_max = read_trim_flag("bthread_stack_cache_max");
        const int unmap_s = read_trim_flag("bthread_stack_unmap_idle_s");
        const int trim_s = read_trim_flag("bthread_stack_trim_idle_s");
        size_t progress = 0;
        if (cache_max || unmap_s || trim_s) {
            const int batch = read_trim_flag("bthread_stack_trim_batch_size");
            if (cache_max > 0) {
                progress = evict_cache_max_round(cache_max, batch).released;
                if (progress != 0) {
                    butil::PlatformThread::Sleep(
                        butil::TimeDelta::FromMilliseconds(10));
                }
            }
            progress += unmap_one_batch<SmallStackClass>(unmap_s, batch);
            progress += unmap_one_batch<NormalStackClass>(unmap_s, batch);
            progress += unmap_one_batch<LargeStackClass>(unmap_s, batch);
            progress += trim_one_batch<SmallStackClass>(trim_s, batch);
            progress += trim_one_batch<NormalStackClass>(trim_s, batch);
            progress += trim_one_batch<LargeStackClass>(trim_s, batch);
        }
        // A persistently failing munmap must not keep us on the 10ms path.
        // Failures are requeued behind older chunks, so other candidates can
        // still be reached on subsequent rounds.
        if (progress == 0) {
            butil::PlatformThread::Sleep(butil::TimeDelta::FromSeconds(1));
        }
    }
    return nullptr;
}

void init_stack_trimming() {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, [] {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_t tid;
        int rc = pthread_create(&tid, &attr, stack_trim_thread, nullptr);
        pthread_attr_destroy(&attr);
        if (rc != 0) {
            LOG(ERROR) << "Fail to start stack trimmer: " << berror(rc);
        }
    });
}

#if defined(UNIT_TEST)
// Synchronous test entries must not overlap background reclamation.
size_t trim_idle_stacks_for_test(int64_t idle_us) {
    const int batch = read_trim_flag("bthread_stack_trim_batch_size");
    size_t n = trim_idle_stacks<SmallStackClass>(idle_us, batch);
    n += trim_idle_stacks<NormalStackClass>(idle_us, batch);
    n += trim_idle_stacks<LargeStackClass>(idle_us, batch);
    return n;
}

size_t reclaim_idle_stacks_for_test(int64_t idle_us) {
    const int batch = read_trim_flag("bthread_stack_trim_batch_size");
    size_t n = reclaim_idle_stacks<SmallStackClass>(idle_us, batch).attempted;
    n += reclaim_idle_stacks<NormalStackClass>(idle_us, batch).attempted;
    n += reclaim_idle_stacks<LargeStackClass>(idle_us, batch).attempted;
    return n;
}

size_t enforce_cache_max_for_test() {
    size_t total = 0;
    for (;;) {
        const int cache_max = read_trim_flag("bthread_stack_cache_max");
        const int batch = read_trim_flag("bthread_stack_trim_batch_size");
        const ReclaimResult r = evict_cache_max_round(cache_max, batch);
        total += r.attempted;
        if (r.released == 0) {
            break;
        }
    }
    return total;
}

size_t evict_cache_max_batch_for_test(int cache_max) {
    const int batch = read_trim_flag("bthread_stack_trim_batch_size");
    return evict_cache_max_round(cache_max, batch).attempted;
}
#endif

}  // namespace internal

#endif  // BTHREAD_STACK_TRIM_SUPPORTED

}  // namespace bthread
