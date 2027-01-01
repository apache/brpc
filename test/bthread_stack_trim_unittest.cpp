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

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <sys/mman.h>
#include <sys/resource.h>
#include <thread>
#include <vector>
#include <gtest/gtest.h>
#include "bthread/bthread.h"
#include "bthread/butex.h"
#include "bthread/stack.h"
#include "bthread/task_group.h"
#include "butil/build_config.h"
#include "butil/memory/scope_guard.h"
#include "butil/threading/platform_thread.h"
#include "bvar/variable.h"

DECLARE_int32(stack_size_small);
DECLARE_int32(stack_size_normal);
DECLARE_int32(stack_size_large);

#if defined(BTHREAD_STACK_TRIM_SUPPORTED)
namespace bthread {
extern int (*g_stack_madvise)(void*, size_t, int);
extern int (*g_stack_munmap)(void*, size_t);
namespace internal {
size_t trim_idle_stacks_for_test(int64_t idle_us);
size_t reclaim_idle_stacks_for_test(int64_t idle_us);
size_t enforce_cache_max_for_test();
size_t evict_cache_max_batch_for_test(int cache_max);
}
}
#endif

namespace {
#if defined(BTHREAD_STACK_TRIM_SUPPORTED)

typedef bthread::StackFactory<bthread::NormalStackClass> NormalFactory;

int64_t counter(const char* name) {
    return strtoll(bvar::Variable::describe_exposed(name).c_str(), nullptr, 10);
}

void set_trim_flag(const char* name, int64_t value) {
    CHECK(!GFLAGS_NAMESPACE::SetCommandLineOption(
        name, std::to_string(value).c_str()).empty()) << name;
}

void sleep_ms(int ms) {
    butil::PlatformThread::Sleep(butil::TimeDelta::FromMilliseconds(ms));
}

void trim_all() {
    while (bthread::internal::trim_idle_stacks_for_test(0) != 0) {}
}

int64_t process_rss_kb() {
    FILE* file = fopen("/proc/self/smaps_rollup", "r");
    if (file == nullptr) { file = fopen("/proc/self/smaps", "r"); }
    if (file == nullptr) {
        ADD_FAILURE() << "Cannot read process RSS: " << strerror(errno);
        return -1;
    }
    char line[256];
    long long rss = -1;
    long long value;
    while (fgets(line, sizeof(line), file) != nullptr) {
        if (sscanf(line, "Rss: %lld kB", &value) == 1) {
            if (rss < 0) { rss = 0; }
            rss += value;
        }
    }
    fclose(file);
    EXPECT_GE(rss, 0);
    return rss;
}

// Excludes batches held by the trimmer. Use only after synchronous trimming.
template <typename StackClass>
size_t untrimmed_global_stacks() {
    typedef typename bthread::StackFactory<StackClass>::Wrapper Wrapper;
    auto* pool = butil::ObjectPool<Wrapper>::singleton();
    BAIDU_SCOPED_LOCK(pool->_free_chunks_mutex);
    size_t n = 0;
    for (auto* node = pool->_free_chunks.head();
         node != pool->_free_chunks.end(); node = node->next()) {
        auto* chunk = node->value();
        for (size_t i = 0; i < chunk->nfree; ++i) {
            n += chunk->ptrs[i]->context != nullptr;
        }
    }
    return n;
}

size_t resident_pages(bthread::ContextualStack* s) {
    std::vector<unsigned char> pages(s->storage.stacksize / getpagesize());
    if (mincore(static_cast<char*>(s->storage.bottom) - s->storage.stacksize,
                s->storage.stacksize, pages.data()) != 0) {
        ADD_FAILURE() << "mincore failed: " << strerror(errno);
        return SIZE_MAX;
    }
    return std::count_if(pages.begin(), pages.end(),
                         [](unsigned char p) { return (p & 1) != 0; });
}

void flush_stacks(bthread::StackType type = bthread::STACK_TYPE_NORMAL) {
    switch (type) {
    case bthread::STACK_TYPE_SMALL:
        butil::clear_objects<bthread::StackFactory<bthread::SmallStackClass>::Wrapper>();
        break;
    case bthread::STACK_TYPE_LARGE:
        butil::clear_objects<bthread::StackFactory<bthread::LargeStackClass>::Wrapper>();
        break;
    default:
        butil::clear_objects<NormalFactory::Wrapper>();
        break;
    }
}

void clean_cached_stacks() {
    flush_stacks(bthread::STACK_TYPE_SMALL);
    flush_stacks(bthread::STACK_TYPE_NORMAL);
    flush_stacks(bthread::STACK_TYPE_LARGE);
    while (bthread::internal::reclaim_idle_stacks_for_test(0) != 0) {}
}

std::vector<bthread::ContextualStack*> cache_stacks(
    size_t n, bthread::StackType type = bthread::STACK_TYPE_NORMAL) {
    std::vector<bthread::ContextualStack*> stacks;
    for (size_t i = 0; i < n; ++i) {
        auto* s = bthread::get_stack(type, bthread::TaskGroup::task_runner);
        EXPECT_NE(nullptr, s);
        if (!s) { break; }
        // Touch several pages; merely reserving an mmap does not consume RSS.
        memset(static_cast<char*>(s->storage.bottom) - 16384, 0x5a, 8192);
        stacks.push_back(s);
    }
    for (auto* s : stacks) { bthread::return_stack(s); }
    flush_stacks(type);
    return stacks;
}

struct Burst {
    int depth;
    std::atomic<int> ready{0};
    std::atomic<int> errors{0};
    butil::atomic<int>* gate = bthread::butex_create_checked<butil::atomic<int>>();
    explicit Burst(int stack_depth) : depth(stack_depth) { gate->store(0); }
    ~Burst() { bthread::butex_destroy(gate); }
};

NOINLINE void touch_stack(Burst* burst, int depth) {
    volatile char page[4096];
    page[0] = static_cast<char>(depth);
    if (depth != 0) {
        touch_stack(burst, depth - 1);
    } else {
        ++burst->ready;
        while (burst->gate->load() == 0) {
            bthread::butex_wait(burst->gate, 0, nullptr);
        }
        bthread_usleep(1000);
        bthread_yield();
    }
    if (page[0] != depth) { ++burst->errors; }
}

bool run_burst(size_t n, int64_t* ready_rss_kb = nullptr,
               bthread_attr_t attr = BTHREAD_ATTR_NORMAL, int depth = 16) {
    Burst burst(depth);
    std::vector<bthread_t> tids;
    for (size_t i = 0; i < n; ++i) {
        bthread_t tid;
        if (bthread_start_background(&tid, &attr,
                [](void* p) -> void* {
                    auto* burst = static_cast<Burst*>(p);
                    touch_stack(burst, burst->depth);
                    return nullptr;
                }, &burst) != 0) {
            break;
        }
        tids.push_back(tid);
    }
    int64_t deadline = butil::monotonic_time_us() + 10000000;
    while (burst.ready.load() != static_cast<int>(tids.size()) &&
           butil::monotonic_time_us() < deadline) {
        sleep_ms(1);
    }
    bool ready = burst.ready.load() == static_cast<int>(n);
    if (ready_rss_kb != nullptr) { *ready_rss_kb = process_rss_kb(); }
    burst.gate->store(1);
    bthread::butex_wake_all(burst.gate);
    for (bthread_t tid : tids) { bthread_join(tid, nullptr); }
    return ready && burst.errors.load() == 0;
}

struct MadviseOverride {
    explicit MadviseOverride(int (*fn)(void*, size_t, int))
        : old(bthread::g_stack_madvise) { bthread::g_stack_madvise = fn; }
    ~MadviseOverride() { bthread::g_stack_madvise = old; }
    int (*old)(void*, size_t, int);
};

class StackTrimTest : public ::testing::Test {
protected:
    void SetUp() override {
        set_trim_flag("bthread_stack_trim_idle_s", 0);
        set_trim_flag("bthread_stack_cache_max", 0);
        set_trim_flag("bthread_stack_unmap_idle_s", 0);
        flush_stacks();
        trim_all();
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
};

// Re-exec isolates tests that enable background reclamation.
class StackTrimDeathTest : public StackTrimTest {
    void SetUp() override {
        StackTrimTest::SetUp();
#ifdef GTEST_FLAG_SET
        GTEST_FLAG_SET(death_test_style, "threadsafe");
#else
        ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
#endif
        // Otherwise a failed CHECK only logs and the child still exits with 0.
        ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
            "crash_on_fatal_log", "true").empty());
    }
};

TEST_F(StackTrimTest, trim_and_rebuild_all_stack_types) {
    for (auto type : {bthread::STACK_TYPE_SMALL, bthread::STACK_TYPE_NORMAL,
                      bthread::STACK_TYPE_LARGE}) {
        auto stacks = cache_stacks(80, type);
        ASSERT_EQ(80u, stacks.size());
        std::vector<bthread::StackStorage> storage;
        for (auto* s : stacks) {
            ASSERT_GT(resident_pages(s), 0u);
            storage.push_back(s->storage);
        }
        int64_t before = counter("bthread_stack_count");
        int64_t released_before = counter("bthread_stack_trimmed_count");
        trim_all();
        EXPECT_EQ(before, counter("bthread_stack_count"));
        EXPECT_EQ(released_before + 80, counter("bthread_stack_trimmed_count"));
        for (size_t i = 0; i < stacks.size(); ++i) {
            auto* s = stacks[i];
            EXPECT_EQ(nullptr, s->context);
            EXPECT_EQ(storage[i].bottom, s->storage.bottom);
            EXPECT_EQ(storage[i].stacksize, s->storage.stacksize);
            EXPECT_EQ(storage[i].guardsize, s->storage.guardsize);
            EXPECT_EQ(storage[i].valgrind_stack_id, s->storage.valgrind_stack_id);
            EXPECT_EQ(0u, resident_pages(s));
        }
        // Rebuilding only touches the existing mapping, including its guard.
        std::vector<bthread::ContextualStack*> reused;
        reused.reserve(stacks.size());
        BRPC_SCOPE_EXIT {
            for (auto* s : reused) { bthread::return_stack(s); }
            flush_stacks(type);
            trim_all();
        };
        for (size_t i = 0; i < stacks.size(); ++i) {
            auto* s = bthread::get_stack(type, bthread::TaskGroup::task_runner);
            ASSERT_NE(nullptr, s);
            reused.push_back(s);
            EXPECT_NE(nullptr, s->context);
            EXPECT_GT(s->storage.guardsize, 0u);
            EXPECT_EQ(type, s->stacktype);
            auto found = std::find(stacks.begin(), stacks.end(), s);
            ASSERT_NE(stacks.end(), found);
            EXPECT_EQ(storage[found - stacks.begin()].bottom, s->storage.bottom);
        }
        EXPECT_EQ(before, counter("bthread_stack_count"));
    }
}

TEST_F(StackTrimTest, batch_size_updates_on_next_batch) {
    // LARGE stacks have one object per chunk, so the budget is exact here.
    ASSERT_EQ(256u, cache_stacks(256, bthread::STACK_TYPE_LARGE).size());
    int64_t before = counter("bthread_stack_trimmed_count");
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "bthread_stack_trim_batch_size", "1").empty());
    EXPECT_EQ(1u, bthread::internal::trim_idle_stacks_for_test(0));
    EXPECT_EQ(before + 1, counter("bthread_stack_trimmed_count"));
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "bthread_stack_trim_batch_size", "128").empty());
    EXPECT_EQ(128u, bthread::internal::trim_idle_stacks_for_test(0));
    EXPECT_EQ(before + 129, counter("bthread_stack_trimmed_count"));
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "bthread_stack_trim_batch_size", "256").empty());
    EXPECT_EQ(127u, bthread::internal::trim_idle_stacks_for_test(0));
    EXPECT_EQ(before + 256, counter("bthread_stack_trimmed_count"));
    EXPECT_EQ(0u, bthread::internal::trim_idle_stacks_for_test(0));
}

TEST_F(StackTrimDeathTest, malloc_stacks_are_not_trimmed) {
    ASSERT_EXIT({
        FLAGS_guard_page_size = 0;
        auto stacks = cache_stacks(80);
        CHECK_EQ(80u, stacks.size());
        std::vector<bthread_fcontext_t> contexts;
        for (auto* s : stacks) { contexts.push_back(s->context); }
        int64_t before = counter("bthread_stack_count");
        trim_all();
        CHECK_EQ(before, counter("bthread_stack_count"));
        CHECK_EQ(0, counter("bthread_stack_trimmed_count"));
        for (size_t i = 0; i < stacks.size(); ++i) {
            CHECK_EQ(0u, stacks[i]->storage.guardsize);
            CHECK_EQ(contexts[i], stacks[i]->context);
            CHECK_EQ(0x5a, *(static_cast<unsigned char*>(
                stacks[i]->storage.bottom) - 16384));
        }
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

void check_failed_trim(bool partial) {
    auto stacks = cache_stacks(256);
    std::vector<bthread::StackStorage> storage;
    std::vector<size_t> resident;
    for (auto* s : stacks) {
        storage.push_back(s->storage);
        resident.push_back(resident_pages(s));
    }
    int64_t before = counter("bthread_stack_count");
    int64_t released_before = counter("bthread_stack_trimmed_count");
    {
        auto fail = [](void*, size_t, int) { errno = EINVAL; return -1; };
        auto partial_fail = [](void* low, size_t size, int advice) {
            // Discard the page containing the saved context, then report an
            // error. An error alone cannot prove that the old context is safe.
            size_t page = getpagesize();
            if (madvise(static_cast<char*>(low) + size - page, page, advice) != 0) {
                return -1;
            }
            errno = EINVAL;
            return -1;
        };
        MadviseOverride hook(partial ? +partial_fail : +fail);
        trim_all();
    }
    EXPECT_EQ(before, counter("bthread_stack_count"));
    EXPECT_EQ(released_before, counter("bthread_stack_trimmed_count"));
    for (size_t i = 0; i < stacks.size(); ++i) {
        EXPECT_EQ(nullptr, stacks[i]->context);
        EXPECT_EQ(storage[i].bottom, stacks[i]->storage.bottom);
        EXPECT_EQ(storage[i].stacksize, stacks[i]->storage.stacksize);
        EXPECT_EQ(storage[i].guardsize, stacks[i]->storage.guardsize);
        EXPECT_EQ(storage[i].valgrind_stack_id, stacks[i]->storage.valgrind_stack_id);
        EXPECT_EQ(resident[i] - (partial ? 1 : 0), resident_pages(stacks[i]));
    }
    EXPECT_EQ(0u, bthread::internal::trim_idle_stacks_for_test(0));
    ASSERT_EQ(0, bthread_setconcurrency(8));
    ASSERT_TRUE(run_burst(256));  // Must rebuild even when madvise failed.
    int64_t deadline = butil::monotonic_time_us() + 2000000;
    do {
        trim_all();
        if (counter("bthread_stack_trimmed_count") > released_before) { break; }
        sleep_ms(1);
    } while (butil::monotonic_time_us() < deadline);
    EXPECT_GT(counter("bthread_stack_trimmed_count"), released_before);
}

TEST_F(StackTrimTest, failed_trim_rebuilds_context_and_retries_after_reuse) {
    check_failed_trim(false);
}

TEST_F(StackTrimTest, partial_failure_rebuilds_context_and_retries_after_reuse) {
    check_failed_trim(true);
}

TEST_F(StackTrimTest, burst_reclaim_and_second_burst) {
    const char* stress_count = getenv("BRPC_STACK_TRIM_TEST_BURST");
    size_t n = stress_count ? strtoul(stress_count, nullptr, 10) : 2048;
    const char* stress_workers = getenv("BRPC_STACK_TRIM_TEST_WORKERS");
    int workers = stress_workers ? strtol(stress_workers, nullptr, 10) : 8;
    const char* stress_type = getenv("BRPC_STACK_TRIM_TEST_TYPE");
    std::string type = stress_type ? stress_type : "normal";
    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    int depth = 16;
    int stack_size = FLAGS_stack_size_normal;
    int cached_per_worker = FLAGS_tc_stack_normal;
    auto count_untrimmed = untrimmed_global_stacks<bthread::NormalStackClass>;
    if (type == "small") {
        attr = BTHREAD_ATTR_SMALL;
        depth = 3;
        stack_size = FLAGS_stack_size_small;
        cached_per_worker = FLAGS_tc_stack_small;
        count_untrimmed = untrimmed_global_stacks<bthread::SmallStackClass>;
    } else if (type == "large") {
        attr = BTHREAD_ATTR_LARGE;
        depth = 64;
        stack_size = FLAGS_stack_size_large;
        cached_per_worker = 1;
        count_untrimmed = untrimmed_global_stacks<bthread::LargeStackClass>;
    } else {
        ASSERT_EQ("normal", type);
    }
    ASSERT_GE(n, 256u);
    ASSERT_EQ(0, bthread_setconcurrency(workers));
    int64_t released_before = counter("bthread_stack_trimmed_count");
    int64_t baseline_rss_kb = process_rss_kb();
    int64_t ready_rss_kb = 0;
    ASSERT_TRUE(run_burst(n, &ready_rss_kb, attr, depth));
    ASSERT_EQ(workers, counter("bthread_worker_count"));
    int64_t peak = counter("bthread_stack_count");
    EXPECT_GE(peak, static_cast<int64_t>(n));
    int64_t before_trim_rss_kb = process_rss_kb();
    int64_t trim_start_us = butil::monotonic_time_us();
    int64_t deadline = trim_start_us + 3000000;
    do {
        trim_all();
        if (counter("bthread_stack_trimmed_count") - released_before >=
                static_cast<int64_t>(n) - workers * cached_per_worker &&
            count_untrimmed() == 0) { break; }
        sleep_ms(1);
    } while (butil::monotonic_time_us() < deadline);
    EXPECT_GE(counter("bthread_stack_trimmed_count") - released_before,
              static_cast<int64_t>(n) - workers * cached_per_worker);
    EXPECT_EQ(0u, count_untrimmed());
    EXPECT_EQ(peak, counter("bthread_stack_count"));
    int64_t trim_elapsed_us = butil::monotonic_time_us() - trim_start_us;
    int64_t after_trim_rss_kb = process_rss_kb();
    RecordProperty("stack_type", type);
    RecordProperty("worker_count", std::to_string(workers));
    RecordProperty("stack_size_kb", std::to_string(stack_size / 1024));
    RecordProperty("touched_stack_kb", std::to_string((depth + 1) * 4));
    RecordProperty("peak_stacks", std::to_string(peak));
    RecordProperty("trimmed_stacks", std::to_string(
        counter("bthread_stack_trimmed_count") - released_before));
    RecordProperty("baseline_rss_kb", std::to_string(baseline_rss_kb));
    RecordProperty("ready_rss_kb", std::to_string(ready_rss_kb));
    RecordProperty("before_trim_rss_kb", std::to_string(before_trim_rss_kb));
    RecordProperty("after_trim_rss_kb", std::to_string(after_trim_rss_kb));
    RecordProperty("trim_elapsed_us", std::to_string(trim_elapsed_us));
    ASSERT_TRUE(run_burst(n, nullptr, attr, depth));
    EXPECT_GE(counter("bthread_stack_count"), static_cast<int64_t>(n));
}

// Exact counts need a subprocess: in this process, workers of earlier bursts
// may return their stacks after bthread_join() returns.
TEST_F(StackTrimDeathTest, reclaim_releases_mapping_and_rebuilds) {
    ASSERT_EXIT({
        for (auto type : {bthread::STACK_TYPE_SMALL, bthread::STACK_TYPE_NORMAL,
                          bthread::STACK_TYPE_LARGE}) {
            clean_cached_stacks();
            int64_t before_cache = counter("bthread_stack_count");
            auto stacks = cache_stacks(80, type);
            CHECK_EQ(80u, stacks.size());
            int64_t after_cache = counter("bthread_stack_count");
            CHECK_EQ(before_cache + 80, after_cache);
            int64_t evicted_before = counter("bthread_stack_evicted_count");

            size_t n = 0;
            for (;;) {
                size_t batch = bthread::internal::reclaim_idle_stacks_for_test(0);
                if (batch == 0) {
                    break;
                }
                n += batch;
            }
            CHECK_EQ(80u, n);
            for (auto* s : stacks) {
                CHECK(s->storage.bottom == nullptr);
                CHECK(s->context == nullptr);
            }
            int64_t after_reclaim = counter("bthread_stack_count");
            CHECK_EQ(after_cache - 80, after_reclaim);
            CHECK_EQ(80, counter("bthread_stack_evicted_count") - evicted_before);

            auto* reused = bthread::get_stack(type, bthread::TaskGroup::task_runner);
            CHECK(reused != nullptr);
            CHECK(reused->storage.bottom != nullptr);
            CHECK(reused->context != nullptr);
            CHECK_EQ(after_reclaim + 1, counter("bthread_stack_count"));
            // Remapped stack is writable.
            memset(static_cast<char*>(reused->storage.bottom) - 16384, 0x3c, 8192);
            bthread::return_stack(reused);
            flush_stacks(type);
        }
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimDeathTest, cache_max_evicts_oldest_idle_stacks) {
    ASSERT_EXIT({
        clean_cached_stacks();
        int64_t base = counter("bthread_stack_count");
        auto stacks = cache_stacks(80);
        CHECK_EQ(80u, stacks.size());
        CHECK_EQ(base + 80, counter("bthread_stack_count"));
        int64_t evicted_before = counter("bthread_stack_evicted_count");

        set_trim_flag("bthread_stack_cache_max", base + 16);
        size_t n = bthread::internal::enforce_cache_max_for_test();
        CHECK_GE(n, 64u);
        CHECK_EQ(base + 16, counter("bthread_stack_count"));
        CHECK_EQ(counter("bthread_stack_evicted_count") - evicted_before, 64);

        // The oldest 64 stacks are unmapped; the newest 16 stay mapped.
        for (size_t i = 0; i < 64; ++i) {
            CHECK(stacks[i]->storage.bottom == nullptr);
        }
        for (size_t i = 64; i < 80; ++i) {
            CHECK(stacks[i]->storage.bottom != nullptr);
        }
        // Runtime disabling stops further cache-max eviction.
        set_trim_flag("bthread_stack_cache_max", 0);
        CHECK_EQ(0u, bthread::internal::enforce_cache_max_for_test());
        flush_stacks();
        trim_all();
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimDeathTest, cache_max_evicts_only_the_excess) {
    ASSERT_EXIT({
        // Normal stacks are reclaimed in thread-cache chunks, so exceeding
        // the limit by one evicts exactly one (the oldest) chunk.
        clean_cached_stacks();
        const int64_t chunk = FLAGS_tc_stack_normal;
        CHECK_GT(chunk, 1);
        int64_t base = counter("bthread_stack_count");
        auto stacks = cache_stacks(80);
        CHECK_EQ(80u, stacks.size());
        int64_t evicted_before = counter("bthread_stack_evicted_count");
        set_trim_flag("bthread_stack_cache_max", base + 79);
        CHECK_EQ(static_cast<size_t>(chunk),
                 bthread::internal::enforce_cache_max_for_test());
        CHECK_EQ(base + 80 - chunk, counter("bthread_stack_count"));
        CHECK_EQ(chunk, counter("bthread_stack_evicted_count") - evicted_before);
        for (size_t i = 0; i < stacks.size(); ++i) {
            CHECK_EQ(i < static_cast<size_t>(chunk),
                     stacks[i]->storage.bottom == nullptr) << "i=" << i;
        }

        // Large stacks are cached one per chunk: evict exactly one stack.
        set_trim_flag("bthread_stack_cache_max", 0);
        clean_cached_stacks();
        base = counter("bthread_stack_count");
        auto large = cache_stacks(4, bthread::STACK_TYPE_LARGE);
        CHECK_EQ(4u, large.size());
        evicted_before = counter("bthread_stack_evicted_count");
        set_trim_flag("bthread_stack_cache_max", base + 3);
        CHECK_EQ(1u, bthread::internal::enforce_cache_max_for_test());
        CHECK_EQ(base + 3, counter("bthread_stack_count"));
        CHECK_EQ(1, counter("bthread_stack_evicted_count") - evicted_before);
        CHECK(large[0]->storage.bottom == nullptr);
        for (size_t i = 1; i < large.size(); ++i) {
            CHECK(large[i]->storage.bottom != nullptr) << "i=" << i;
        }
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

int64_t vm_size_kb() {
    FILE* file = fopen("/proc/self/status", "r");
    CHECK(file != nullptr);
    char line[256];
    long long value = -1;
    while (fgets(line, sizeof(line), file) != nullptr) {
        if (sscanf(line, "VmSize: %lld kB", &value) == 1) {
            break;
        }
    }
    fclose(file);
    CHECK_GT(value, 0);
    return value;
}

TEST_F(StackTrimDeathTest, failed_remap_does_not_shadow_mapped_stacks) {
    ASSERT_EXIT({
        clean_cached_stacks();
        // A mapped stack that another thread will return later.
        auto* mapped = NormalFactory::get_stack(bthread::TaskGroup::task_runner);
        CHECK(mapped != nullptr && mapped->storage.bottom != nullptr);
        auto stacks = cache_stacks(2 * FLAGS_tc_stack_normal);
        while (bthread::internal::reclaim_idle_stacks_for_test(0) != 0) {}
        for (auto* s : stacks) { CHECK(s->storage.bottom == nullptr); }

        std::atomic<int> step(0);
        std::thread other([&] {
            // Create the thread-local pool and malloc arena before the limit.
            free(malloc(64));
            butil::local_pool_free_empty<NormalFactory::Wrapper>();
            step = 1;
            while (step.load() != 2) { std::this_thread::yield(); }
            NormalFactory::return_stack(mapped);
            flush_stacks();  // Publish it to the global pool.
            step = 3;
        });
        while (step.load() != 1) { std::this_thread::yield(); }

        // Make mmap of a new stack fail, like hitting vm.max_map_count.
        struct rlimit old_limit;
        CHECK_EQ(0, getrlimit(RLIMIT_AS, &old_limit));
        struct rlimit limit = old_limit;
        limit.rlim_cur = (vm_size_kb() + 256) * 1024;
        CHECK_EQ(0, setrlimit(RLIMIT_AS, &limit));
        int64_t count = counter("bthread_stack_count");
        CHECK(NormalFactory::get_stack(bthread::TaskGroup::task_runner) == nullptr);
        CHECK_EQ(count, counter("bthread_stack_count"));
        // The failed stack and the other unmapped stacks borrowed with it are
        // no longer cached by this thread.
        CHECK(butil::local_pool_free_empty<NormalFactory::Wrapper>());

        step = 2;
        while (step.load() != 3) { std::this_thread::yield(); }
        // The mapped stack returned by the other thread is used, without mmap.
        auto* s = NormalFactory::get_stack(bthread::TaskGroup::task_runner);
        CHECK_EQ(static_cast<bthread::ContextualStack*>(mapped), s);
        CHECK(s->context != nullptr);
        CHECK_EQ(0, setrlimit(RLIMIT_AS, &old_limit));
        other.join();
        NormalFactory::return_stack(s);
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

int fail_munmap(void*, size_t) {
    errno = ENOMEM;
    return -1;
}

// Used in isolated children. The watched address is set before the trimmer
// starts. The timestamps are written once, before publishing the attempt count.
struct MunmapProbe {
    void* addr = nullptr;
    std::atomic<bool> fail{true};
    std::atomic<int> failures{0};
    std::atomic<int> successes{0};
    int64_t second_failure_us = 0;
    int64_t third_failure_us = 0;
} g_probe;

void watch_mapping(bthread::ContextualStack* s) {
    g_probe.addr = static_cast<char*>(s->storage.bottom) -
                   s->storage.stacksize - s->storage.guardsize;
}

int probe_munmap(void* addr, size_t len) {
    if (addr != g_probe.addr) {
        return ::munmap(addr, len);
    }
    if (g_probe.fail.load()) {
        const int failures = g_probe.failures.load();
        if (failures == 1) {
            g_probe.second_failure_us = butil::monotonic_time_us();
        } else if (failures == 2) {
            g_probe.third_failure_us = butil::monotonic_time_us();
        }
        ++g_probe.failures;
        return fail_munmap(addr, len);
    }
    const int rc = ::munmap(addr, len);
    if (rc == 0) { ++g_probe.successes; }
    return rc;
}

TEST_F(StackTrimDeathTest, failed_unmap_chunk_is_retried) {
    ASSERT_EXIT({
        clean_cached_stacks();
        auto stacks = cache_stacks(FLAGS_tc_stack_normal);
        CHECK_EQ(static_cast<size_t>(FLAGS_tc_stack_normal), stacks.size());
        int64_t count = counter("bthread_stack_count");
        int64_t evicted = counter("bthread_stack_evicted_count");
        auto old = bthread::g_stack_munmap;
        bthread::g_stack_munmap = fail_munmap;
        CHECK_EQ(stacks.size(),
                 bthread::internal::reclaim_idle_stacks_for_test(0));
        CHECK_EQ(count, counter("bthread_stack_count"));
        CHECK_EQ(evicted, counter("bthread_stack_evicted_count"));
        for (auto* s : stacks) {
            CHECK(s->storage.bottom != nullptr);
            CHECK(s->context == nullptr);
        }
        // Still eligible: the next batch retries instead of parking the chunk
        // in dormant.
        CHECK_EQ(stacks.size(),
                 bthread::internal::reclaim_idle_stacks_for_test(0));
        CHECK_EQ(count, counter("bthread_stack_count"));
        bthread::g_stack_munmap = old;
        while (bthread::internal::reclaim_idle_stacks_for_test(0) != 0) {}
        CHECK_EQ(count - static_cast<int64_t>(stacks.size()),
                 counter("bthread_stack_count"));
        CHECK_EQ(evicted + static_cast<int64_t>(stacks.size()),
                 counter("bthread_stack_evicted_count"));
        for (auto* s : stacks) {
            CHECK(s->storage.bottom == nullptr);
            CHECK(s->context == nullptr);
        }
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimDeathTest, cache_max_retries_failed_unmap) {
    ASSERT_EXIT({
        clean_cached_stacks();
        // LARGE stacks are cached one per chunk, so the budget is exact.
        auto stacks = cache_stacks(8, bthread::STACK_TYPE_LARGE);
        CHECK_EQ(8u, stacks.size());
        int64_t base = counter("bthread_stack_count") - 8;
        int64_t evicted = counter("bthread_stack_evicted_count");
        auto old = bthread::g_stack_munmap;
        bthread::g_stack_munmap = fail_munmap;
        CHECK_EQ(6u, bthread::internal::evict_cache_max_batch_for_test(
                         static_cast<int>(base + 2)));
        CHECK_EQ(base + 8, counter("bthread_stack_count"));
        CHECK_EQ(evicted, counter("bthread_stack_evicted_count"));
        for (auto* s : stacks) { CHECK(s->storage.bottom != nullptr); }
        bthread::g_stack_munmap = old;
        // The failed chunks remain eligible, so enforcing the limit succeeds
        // without waiting for the wrappers to be borrowed and returned.
        set_trim_flag("bthread_stack_cache_max", base + 2);
        CHECK_EQ(6u, bthread::internal::enforce_cache_max_for_test());
        CHECK_EQ(base + 2, counter("bthread_stack_count"));
        CHECK_EQ(evicted + 6, counter("bthread_stack_evicted_count"));
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimDeathTest, background_trimmer_retries_failed_unmap) {
    ASSERT_EXIT({
        clean_cached_stacks();
        auto* warm = NormalFactory::get_stack(bthread::TaskGroup::task_runner);
        CHECK(warm != nullptr);  // Keeps the target limit positive.
        const int64_t base = counter("bthread_stack_count");
        const int64_t evicted = counter("bthread_stack_evicted_count");
        // One LARGE stack per chunk. Fail only the oldest mapping and use a
        // budget of one so its first (entirely failed) batch cannot do useful
        // work. The next round must still reach the other two chunks.
        auto stacks = cache_stacks(3, bthread::STACK_TYPE_LARGE);
        CHECK_EQ(3u, stacks.size());
        watch_mapping(stacks.front());
        bthread::g_stack_munmap = probe_munmap;
        set_trim_flag("bthread_stack_trim_batch_size", 1);
        bthread::internal::init_stack_trimming();
        set_trim_flag("bthread_stack_cache_max", base);

        int64_t deadline = butil::monotonic_time_us() + 15000000;
        while (g_probe.failures.load() < 3 &&
               butil::monotonic_time_us() < deadline) {
            sleep_ms(10);
        }
        CHECK_GE(g_probe.failures.load(), 3);
        // With only the failing chunk left, retries use the idle (1s) wait,
        // not the normal 10ms backlog throttle. Use timestamps from the hook
        // so a late wakeup of this test thread does not affect the check.
        CHECK_GE(g_probe.third_failure_us - g_probe.second_failure_us, 500000);
        CHECK_EQ(evicted + 2, counter("bthread_stack_evicted_count"));
        CHECK_EQ(base + 1, counter("bthread_stack_count"));
        CHECK_EQ(0, g_probe.successes.load());
        g_probe.fail = false;
        deadline = butil::monotonic_time_us() + 15000000;
        while (counter("bthread_stack_evicted_count") < evicted + 3 &&
               butil::monotonic_time_us() < deadline) {
            sleep_ms(10);
        }
        CHECK_EQ(1, g_probe.successes.load());  // The very same mapping.
        CHECK_EQ(evicted + 3, counter("bthread_stack_evicted_count"));
        CHECK_EQ(base, counter("bthread_stack_count"));
        NormalFactory::return_stack(warm);
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimDeathTest, mixed_unmap_reuses_still_mapped_stack_first) {
    ASSERT_EXIT({
        clean_cached_stacks();
        auto stacks = cache_stacks(FLAGS_tc_stack_normal);
        CHECK_EQ(static_cast<size_t>(FLAGS_tc_stack_normal), stacks.size());
        CHECK_GT(stacks.size(), 1u);
        // The first wrapper is not the one a mixed LIFO chunk would hand out.
        auto* mapped = stacks.front();
        void* const bottom = mapped->storage.bottom;
        watch_mapping(mapped);
        auto old = bthread::g_stack_munmap;
        bthread::g_stack_munmap = probe_munmap;
        const int64_t count = counter("bthread_stack_count");
        const int64_t evicted = counter("bthread_stack_evicted_count");
        CHECK_EQ(stacks.size(),
                 bthread::internal::reclaim_idle_stacks_for_test(0));
        bthread::g_stack_munmap = old;
        const int64_t released = static_cast<int64_t>(stacks.size()) - 1;
        CHECK_EQ(1, g_probe.failures.load());
        CHECK_EQ(evicted + released, counter("bthread_stack_evicted_count"));
        CHECK_EQ(count - released, counter("bthread_stack_count"));
        for (auto* s : stacks) {
            CHECK_EQ(s == mapped, s->storage.bottom != nullptr);
            CHECK(s->context == nullptr);
        }
        auto* s = NormalFactory::get_stack(bthread::TaskGroup::task_runner);
        CHECK_EQ(mapped, s);
        CHECK_EQ(bottom, s->storage.bottom);
        CHECK(s->context != nullptr);
        CHECK_EQ(count - released, counter("bthread_stack_count"));
        NormalFactory::return_stack(s);
        flush_stacks();
        CHECK_EQ(1u, bthread::internal::reclaim_idle_stacks_for_test(0));
        CHECK_EQ(evicted + released + 1, counter("bthread_stack_evicted_count"));
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimDeathTest, failed_remap_preserves_all_dormant_wrappers) {
    ASSERT_EXIT({
        clean_cached_stacks();
        auto stacks = cache_stacks(FLAGS_tc_stack_normal);
        CHECK_EQ(static_cast<size_t>(FLAGS_tc_stack_normal), stacks.size());
        while (bthread::internal::reclaim_idle_stacks_for_test(0) != 0) {}
        for (auto* s : stacks) { CHECK(s->storage.bottom == nullptr); }
        const size_t wrappers =
            butil::describe_objects<NormalFactory::Wrapper>().item_num;
        const int64_t count = counter("bthread_stack_count");
        struct rlimit old_limit;
        CHECK_EQ(0, getrlimit(RLIMIT_AS, &old_limit));
        struct rlimit limit = old_limit;
        limit.rlim_cur = (vm_size_kb() + 256) * 1024;
        CHECK_EQ(0, setrlimit(RLIMIT_AS, &limit));
        for (int i = 0; i < 3; ++i) {
            CHECK(NormalFactory::get_stack(bthread::TaskGroup::task_runner) ==
                  nullptr);
            CHECK(butil::local_pool_free_empty<NormalFactory::Wrapper>());
        }
        CHECK_EQ(count, counter("bthread_stack_count"));
        CHECK_EQ(0, setrlimit(RLIMIT_AS, &old_limit));
        // Borrow the whole chunk without returning anything: every original
        // wrapper, not just another newly allocated wrapper, must reappear.
        std::vector<bthread::ContextualStack*> recovered;
        while (!stacks.empty()) {
            auto* s = NormalFactory::get_stack(bthread::TaskGroup::task_runner);
            CHECK(s != nullptr && s->storage.bottom != nullptr && s->context);
            const auto it = std::find(stacks.begin(), stacks.end(), s);
            CHECK(it != stacks.end());
            stacks.erase(it);
            recovered.push_back(s);
        }
        CHECK_EQ(wrappers,
                 butil::describe_objects<NormalFactory::Wrapper>().item_num);
        CHECK_EQ(count + static_cast<int64_t>(recovered.size()),
                 counter("bthread_stack_count"));
        for (auto* s : recovered) { NormalFactory::return_stack(s); }
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimDeathTest, failed_unmap_keeps_mapping_and_count) {
    ASSERT_EXIT({
        clean_cached_stacks();
        auto stacks = cache_stacks(FLAGS_tc_stack_normal);
        CHECK_EQ(static_cast<size_t>(FLAGS_tc_stack_normal), stacks.size());
        std::vector<void*> bottoms;
        for (auto* s : stacks) { bottoms.push_back(s->storage.bottom); }
        int64_t count = counter("bthread_stack_count");
        int64_t evicted = counter("bthread_stack_evicted_count");
        {
            auto old = bthread::g_stack_munmap;
            bthread::g_stack_munmap = fail_munmap;
            CHECK_EQ(stacks.size(),
                     bthread::internal::reclaim_idle_stacks_for_test(0));
            bthread::g_stack_munmap = old;
        }
        CHECK_EQ(count, counter("bthread_stack_count"));
        CHECK_EQ(evicted, counter("bthread_stack_evicted_count"));
        for (size_t i = 0; i < stacks.size(); ++i) {
            // Still owned, but never resumed from the old continuation.
            CHECK_EQ(bottoms[i], stacks[i]->storage.bottom);
            CHECK(stacks[i]->context == nullptr);
        }
        // Reuse needs no new mapping and rebuilds the context.
        auto* s = NormalFactory::get_stack(bthread::TaskGroup::task_runner);
        CHECK(s != nullptr && s->context != nullptr);
        CHECK(std::find(bottoms.begin(), bottoms.end(), s->storage.bottom) !=
              bottoms.end());
        CHECK_EQ(count, counter("bthread_stack_count"));
        memset(static_cast<char*>(s->storage.bottom) - 16384, 0x3c, 8192);
        NormalFactory::return_stack(s);
        // A later successful unmap still releases them.
        flush_stacks();
        while (bthread::internal::reclaim_idle_stacks_for_test(0) != 0) {}
        CHECK_EQ(count - static_cast<int64_t>(stacks.size()),
                 counter("bthread_stack_count"));
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimDeathTest, unmapped_stack_guard_is_protected_after_remap) {
    ASSERT_EXIT({
        auto stacks = cache_stacks(1);
        CHECK_EQ(1u, stacks.size());
        while (bthread::internal::reclaim_idle_stacks_for_test(0) != 0) {}
        CHECK(stacks[0]->storage.bottom == nullptr);
        auto* s = bthread::get_stack(bthread::STACK_TYPE_NORMAL,
                                     bthread::TaskGroup::task_runner);
        CHECK(s && s->storage.bottom && s->storage.guardsize != 0);
        *static_cast<volatile char*>(
            static_cast<void*>(static_cast<char*>(s->storage.bottom) -
                               s->storage.stacksize - 1)) = 1;
        _exit(0);
    }, ::testing::KilledBySignal(SIGSEGV), "");
}

TEST_F(StackTrimTest, reject_invalid_reclaim_flags) {
    EXPECT_TRUE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "bthread_stack_cache_max", "-1").empty());
    EXPECT_TRUE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "bthread_stack_unmap_idle_s", "-1").empty());
}

TEST_F(StackTrimTest, reclaim_while_a_second_burst_is_running) {
    cache_stacks(2048);
    ASSERT_EQ(0, bthread_setconcurrency(8));
    std::atomic<bool> stop(false);
    std::thread trimmer([&] {
        while (!stop.load()) {
            bthread::internal::trim_idle_stacks_for_test(0);
            std::this_thread::yield();
        }
    });
    bool ok = run_burst(2048);
    stop = true;
    trimmer.join();
    ASSERT_TRUE(ok);
}

TEST_F(StackTrimDeathTest, rebuilt_stack_guard_is_protected) {
    ASSERT_EXIT({
        auto stacks = cache_stacks(1);
        CHECK_EQ(1u, stacks.size());
        trim_all();
        CHECK(stacks[0]->context == nullptr);
        auto* s = NormalFactory::get_stack(bthread::TaskGroup::task_runner);
        CHECK(s && s->storage.guardsize != 0);
        *static_cast<volatile char*>(
            static_cast<void*>(static_cast<char*>(s->storage.bottom) -
                               s->storage.stacksize - 1)) = 1;
        _exit(0);
    }, ::testing::KilledBySignal(SIGSEGV), "");
}

TEST_F(StackTrimTest, destructor_releases_mapping_without_context) {
    int64_t before = counter("bthread_stack_count");
    {
        NormalFactory::Wrapper stack(bthread::TaskGroup::task_runner);
        ASSERT_NE(nullptr, stack.context);
        ASSERT_EQ(0, madvise(static_cast<char*>(stack.storage.bottom) -
                             stack.storage.stacksize,
                             stack.storage.stacksize, MADV_DONTNEED));
        stack.context = nullptr;
        EXPECT_EQ(before + 1, counter("bthread_stack_count"));
    }
    EXPECT_EQ(before, counter("bthread_stack_count"));
}

void check_background(bool runtime_enable) {
    // This thread keeps exactly one warm stack in TLS. A producer puts a known
    // number of other stacks in the global pool; no bthread borrows them.
    auto* warm = NormalFactory::get_stack(bthread::TaskGroup::task_runner);
    CHECK(warm != nullptr);
    bthread_fcontext_t warm_context = warm->context;
    NormalFactory::return_stack(warm);
    if (!runtime_enable) {
        CHECK(!GFLAGS_NAMESPACE::SetCommandLineOption(
            "bthread_stack_trim_idle_s", "1").empty());
    }
    std::thread producer([] { CHECK_EQ(256u, cache_stacks(256).size()); });
    producer.join();
    int64_t before = counter("bthread_stack_count");
    sleep_ms(1200);
    CHECK_EQ(0, counter("bthread_stack_trimmed_count"));  // Not initialized yet.

    CHECK_EQ(0, bthread_setconcurrency(8));
    bthread_t tid;
    CHECK_EQ(0, bthread_start_background(&tid, &BTHREAD_ATTR_PTHREAD,
        [](void*) -> void* { return nullptr; }, nullptr));
    CHECK_EQ(0, bthread_join(tid, nullptr));
    if (runtime_enable) {
        sleep_ms(1200);
        CHECK_EQ(before, counter("bthread_stack_count"));
        CHECK_EQ(0, counter("bthread_stack_trimmed_count"));
        // No validator callback: the thread must already exist after init.
        set_trim_flag("bthread_stack_trim_idle_s", 1);
    }
    int64_t deadline = butil::monotonic_time_us() + 10000000;
    // The counter is published after a batch completes. Waiting for all 256
    // stacks also accounts for batches already removed from the global list.
    while (counter("bthread_stack_trimmed_count") < 256 &&
           butil::monotonic_time_us() < deadline) {
        sleep_ms(20);
    }
    CHECK_EQ(256, counter("bthread_stack_trimmed_count"));
    CHECK_EQ(before, counter("bthread_stack_count"));
    // Repeated TLS use stays warm across several idle periods.
    for (int i = 0; i < 120; ++i) {
        auto* s = NormalFactory::get_stack(bthread::TaskGroup::task_runner);
        CHECK_EQ(warm, s);
        CHECK_EQ(warm_context, s->context);
        NormalFactory::return_stack(s);
        sleep_ms(20);
    }
    CHECK_EQ(256, counter("bthread_stack_trimmed_count"));
}

TEST_F(StackTrimDeathTest, startup_enable_waits_for_bthread_initialization) {
    ASSERT_EXIT({ check_background(false); _exit(0); },
                ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimDeathTest, runtime_enable_uses_existing_thread) {
    ASSERT_EXIT({ check_background(true); _exit(0); },
                ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimTest, reject_negative_idle_timeout) {
    EXPECT_TRUE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "bthread_stack_trim_idle_s", "-1").empty());
}

TEST_F(StackTrimTest, reject_nonpositive_batch_size) {
    std::string before;
    ASSERT_TRUE(GFLAGS_NAMESPACE::GetCommandLineOption(
        "bthread_stack_trim_batch_size", &before));
    EXPECT_TRUE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "bthread_stack_trim_batch_size", "0").empty());
    EXPECT_TRUE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "bthread_stack_trim_batch_size", "-1").empty());
    std::string after;
    ASSERT_TRUE(GFLAGS_NAMESPACE::GetCommandLineOption(
        "bthread_stack_trim_batch_size", &after));
    EXPECT_EQ(before, after);
}

void check_stack_mapping(const bthread::StackStorage& storage, bool mapped) {
    CHECK(storage.bottom != nullptr);
    CHECK_GT(storage.stacksize, 0u);
    CHECK_GT(storage.guardsize, 0u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(storage.bottom);
    const size_t page_size = getpagesize();
    // A single mincore call on the whole range would also return ENOMEM for
    // a partial unmap. Probe every page, including the guard, without touching it.
    for (uintptr_t addr = end - storage.stacksize - storage.guardsize;
         addr < end; addr += page_size) {
        unsigned char residency;
        void* page = reinterpret_cast<void*>(addr);
        const int error = mincore(page, page_size, &residency) == 0 ? 0 : errno;
        CHECK_EQ(mapped ? 0 : ENOMEM, error) << "mincore at " << page;
    }
}

TEST_F(StackTrimDeathTest, reclaim_reduces_vma_count) {
    ASSERT_EXIT({
        clean_cached_stacks();
        auto stacks = cache_stacks(80);
        CHECK_EQ(80u, stacks.size());
        std::vector<bthread::StackStorage> original;
        for (auto* s : stacks) {
            check_stack_mapping(s->storage, true);
            original.push_back(s->storage);
        }
        while (bthread::internal::reclaim_idle_stacks_for_test(0) != 0) {}
        for (const auto& storage : original) {
            check_stack_mapping(storage, false);
        }
        // A reused wrapper may receive a different address.
        auto* s = bthread::get_stack(bthread::STACK_TYPE_NORMAL,
                                     bthread::TaskGroup::task_runner);
        CHECK(s != nullptr);
        check_stack_mapping(s->storage, true);
        bthread::return_stack(s);
        flush_stacks();
        trim_all();
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimDeathTest, reclaim_respects_idle_timeout) {
    ASSERT_EXIT({
        clean_cached_stacks();
        auto stacks = cache_stacks(80);
        CHECK_EQ(80u, stacks.size());
        int64_t before = counter("bthread_stack_count");
        int64_t evicted_before = counter("bthread_stack_evicted_count");
        CHECK_EQ(0u, bthread::internal::reclaim_idle_stacks_for_test(INT64_MAX));
        CHECK_EQ(before, counter("bthread_stack_count"));
        CHECK_EQ(evicted_before, counter("bthread_stack_evicted_count"));
        for (auto* s : stacks) { CHECK(s->storage.bottom != nullptr); }
        // Age the cached chunks without depending on when this thread wakes up.
        const int64_t idle_us = 1000000;
        auto* pool = butil::ObjectPool<NormalFactory::Wrapper>::singleton();
        {
            BAIDU_SCOPED_LOCK(pool->_free_chunks_mutex);
            for (auto* node = pool->_free_chunks.head();
                 node != pool->_free_chunks.end(); node = node->next()) {
                node->value()->push_us -= idle_us;
            }
        }
        size_t n = 0;
        while (size_t batch =
                   bthread::internal::reclaim_idle_stacks_for_test(idle_us)) {
            n += batch;
        }
        CHECK_EQ(80u, n);
        CHECK_EQ(before - 80, counter("bthread_stack_count"));
        CHECK_EQ(evicted_before + 80, counter("bthread_stack_evicted_count"));
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimDeathTest, reclaim_batch_size_updates_on_next_batch) {
    ASSERT_EXIT({
        clean_cached_stacks();
        // LARGE stacks have one object per chunk, so the budget is exact.
        CHECK_EQ(256u, cache_stacks(256, bthread::STACK_TYPE_LARGE).size());
        int64_t before = counter("bthread_stack_evicted_count");
        CHECK(!GFLAGS_NAMESPACE::SetCommandLineOption(
            "bthread_stack_trim_batch_size", "1").empty());
        CHECK_EQ(1u, bthread::internal::reclaim_idle_stacks_for_test(0));
        CHECK_EQ(before + 1, counter("bthread_stack_evicted_count"));
        CHECK(!GFLAGS_NAMESPACE::SetCommandLineOption(
            "bthread_stack_trim_batch_size", "128").empty());
        CHECK_EQ(128u, bthread::internal::reclaim_idle_stacks_for_test(0));
        CHECK_EQ(before + 129, counter("bthread_stack_evicted_count"));
        CHECK(!GFLAGS_NAMESPACE::SetCommandLineOption(
            "bthread_stack_trim_batch_size", "256").empty());
        CHECK_EQ(127u, bthread::internal::reclaim_idle_stacks_for_test(0));
        CHECK_EQ(before + 256, counter("bthread_stack_evicted_count"));
        CHECK_EQ(0u, bthread::internal::reclaim_idle_stacks_for_test(0));
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimDeathTest, trimmer_does_not_reclaim_malloc_stacks) {
    ASSERT_EXIT({
        FLAGS_guard_page_size = 0;
        auto stacks = cache_stacks(80);
        CHECK_EQ(80u, stacks.size());
        for (auto* s : stacks) {
            CHECK_EQ(0u, s->storage.guardsize);
        }
        int64_t before = counter("bthread_stack_count");
        int64_t evicted = counter("bthread_stack_evicted_count");
        // Background trimming must leave malloc-backed stacks untouched.
        set_trim_flag("bthread_stack_trim_idle_s", 1);
        CHECK_EQ(0, bthread_setconcurrency(8));
        bthread_t tid;
        CHECK_EQ(0, bthread_start_background(&tid, &BTHREAD_ATTR_PTHREAD,
            [](void*) -> void* { return nullptr; }, nullptr));
        CHECK_EQ(0, bthread_join(tid, nullptr));
        sleep_ms(1500);
        CHECK_EQ(0, counter("bthread_stack_trimmed_count"));
        CHECK_EQ(evicted, counter("bthread_stack_evicted_count"));
        CHECK_EQ(before, counter("bthread_stack_count"));
        for (auto* s : stacks) {
            CHECK(s->storage.bottom != nullptr);
            CHECK(s->context != nullptr);
            CHECK_EQ(0x5a, *(static_cast<unsigned char*>(
                s->storage.bottom) - 16384));
        }
        // Explicit reclamation still frees malloc storage and keeps the
        // wrapper reusable: the stack is reallocated on next use.
        set_trim_flag("bthread_stack_trim_idle_s", 0);
        while (bthread::internal::reclaim_idle_stacks_for_test(0) != 0) {}
        CHECK_EQ(before - 80, counter("bthread_stack_count"));
        CHECK_EQ(evicted + 80, counter("bthread_stack_evicted_count"));
        for (auto* s : stacks) {
            CHECK(s->storage.bottom == nullptr);
        }
        auto* reused = NormalFactory::get_stack(bthread::TaskGroup::task_runner);
        CHECK(reused != nullptr && reused->storage.bottom != nullptr);
        CHECK(reused->context != nullptr);
        CHECK_EQ(before - 79, counter("bthread_stack_count"));
        memset(static_cast<char*>(reused->storage.bottom) - 16384, 0x3c, 8192);
        NormalFactory::return_stack(reused);
        flush_stacks();
        trim_all();
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimDeathTest, cache_max_skips_tls_and_active_stacks) {
    ASSERT_EXIT({
        clean_cached_stacks();
        // Keep the warm stack in this thread's TLS cache for the whole test.
        auto* warm = NormalFactory::get_stack(bthread::TaskGroup::task_runner);
        CHECK(warm != nullptr);
        auto stacks = cache_stacks(80);
        CHECK_EQ(80u, stacks.size());
        // A bthread that is blocked on a butex owns a mapped stack.
        Burst burst(1);
        bthread_t active;
        CHECK_EQ(0, bthread_start_background(&active, &BTHREAD_ATTR_NORMAL,
            [](void* p) -> void* {
                auto* burst = static_cast<Burst*>(p);
                touch_stack(burst, burst->depth);
                return nullptr;
            }, &burst));
        int64_t deadline = butil::monotonic_time_us() + 5000000;
        while (burst.ready.load() != 1 &&
               butil::monotonic_time_us() < deadline) {
            sleep_ms(1);
        }
        CHECK_EQ(1, burst.ready.load());
        int64_t mapped = counter("bthread_stack_count");
        int64_t evicted = counter("bthread_stack_evicted_count");
        // The limit is below active + TLS stacks, so only the global pool is
        // reclaimed and the limit may be overshot by whole chunks.
        set_trim_flag("bthread_stack_cache_max", 1);
        bthread::internal::enforce_cache_max_for_test();
        CHECK_EQ(0u, untrimmed_global_stacks<bthread::NormalStackClass>());
        // Only warm and active are still mapped here; the worker running the
        // active bthread may hold one chunk in its own TLS cache.
        CHECK_GE(counter("bthread_stack_count"), 2);
        CHECK_LE(counter("bthread_stack_count"), 2 + FLAGS_tc_stack_normal);
        CHECK_EQ(mapped - counter("bthread_stack_count"),
                 counter("bthread_stack_evicted_count") - evicted);
        CHECK(warm->storage.bottom != nullptr);
        // cache_stacks() leaves the newest chunk (up to one chunk) in the
        // producer thread's TLS cache; everything else was in the global pool.
        for (size_t i = 0; i + FLAGS_tc_stack_normal < stacks.size(); ++i) {
            CHECK(stacks[i]->storage.bottom == nullptr) << "i=" << i;
        }
        burst.gate->store(1);
        bthread::butex_wake_all(burst.gate);
        CHECK_EQ(0, bthread_join(active, nullptr));
        CHECK_EQ(0, burst.errors.load());
        set_trim_flag("bthread_stack_cache_max", 0);
        flush_stacks();
        trim_all();
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimTest, cache_max_without_pooled_stacks_is_noop) {
    clean_cached_stacks();
    // The only stack is in this thread's TLS cache, which is never evicted.
    auto* warm = NormalFactory::get_stack(bthread::TaskGroup::task_runner);
    ASSERT_NE(nullptr, warm);
    int64_t before = counter("bthread_stack_count");
    int64_t evicted = counter("bthread_stack_evicted_count");
    set_trim_flag("bthread_stack_cache_max", 1);
    EXPECT_EQ(0u, bthread::internal::enforce_cache_max_for_test());
    EXPECT_EQ(before, counter("bthread_stack_count"));
    EXPECT_EQ(evicted, counter("bthread_stack_evicted_count"));
    EXPECT_NE(nullptr, warm->storage.bottom);
    NormalFactory::return_stack(warm);
    set_trim_flag("bthread_stack_cache_max", 0);
    flush_stacks();
    trim_all();
}

TEST_F(StackTrimTest, concurrent_trim_and_reclaim) {
    clean_cached_stacks();
    auto small = cache_stacks(80, bthread::STACK_TYPE_SMALL);
    auto normal = cache_stacks(80);
    auto large = cache_stacks(80, bthread::STACK_TYPE_LARGE);
    ASSERT_EQ(240u, small.size() + normal.size() + large.size());
    int64_t base = counter("bthread_stack_count");
    int64_t evicted = counter("bthread_stack_evicted_count");
    std::atomic<bool> start(false);
    std::thread trimmer([&] {
        while (!start.load()) { std::this_thread::yield(); }
        for (int i = 0; i < 1000; ++i) {
            bthread::internal::trim_idle_stacks_for_test(0);
        }
    });
    std::thread reclaimer([&] {
        while (!start.load()) { std::this_thread::yield(); }
        for (int i = 0; i < 1000; ++i) {
            bthread::internal::reclaim_idle_stacks_for_test(0);
        }
    });
    start = true;
    trimmer.join();
    reclaimer.join();
    trim_all();
    while (bthread::internal::reclaim_idle_stacks_for_test(0) != 0) {}
    // Every stack is released exactly once, whichever path handled it first.
    EXPECT_EQ(evicted + 240, counter("bthread_stack_evicted_count"));
    EXPECT_EQ(base - 240, counter("bthread_stack_count"));
    for (auto* s : small) { EXPECT_EQ(nullptr, s->storage.bottom); }
    for (auto* s : normal) { EXPECT_EQ(nullptr, s->storage.bottom); }
    for (auto* s : large) { EXPECT_EQ(nullptr, s->storage.bottom); }
    // Reclaimed wrappers are reusable afterwards.
    ASSERT_EQ(0, bthread_setconcurrency(8));
    ASSERT_TRUE(run_burst(128));
    flush_stacks();
    trim_all();
    while (bthread::internal::reclaim_idle_stacks_for_test(0) != 0) {}
}

TEST_F(StackTrimTest, cache_max_concurrent_with_active_bursts) {
    clean_cached_stacks();
    ASSERT_EQ(0, bthread_setconcurrency(8));
    const int64_t base = counter("bthread_stack_count");
    int64_t evicted_before = counter("bthread_stack_evicted_count");
    // Below active + TLS stacks: every stack reaching the global pool is in
    // excess, so eviction runs during the bursts and drains the pool after.
    set_trim_flag("bthread_stack_cache_max", 1);
    std::atomic<bool> stop(false);
    std::thread evictor([&] {
        while (!stop.load()) {
            bthread::internal::enforce_cache_max_for_test();
            std::this_thread::yield();
        }
    });
    // Worker threads keep up to one chunk each in TLS, which cache_max never
    // evicts.
    const int64_t tls_allowance = 9 * FLAGS_tc_stack_normal;
    const int rounds = 4;
    int round = 0;
    for (; round < rounds; ++round) {
        if (!run_burst(512)) {
            break;
        }
        // An evictor may have detached a batch but not yet unmapped its stacks.
        const int64_t deadline = butil::monotonic_time_us() + 3000000;
        while (butil::monotonic_time_us() < deadline &&
               (untrimmed_global_stacks<bthread::NormalStackClass>() != 0 ||
                counter("bthread_stack_count") > base + tls_allowance)) {
            bthread::internal::enforce_cache_max_for_test();
            sleep_ms(1);
        }
        EXPECT_EQ(0u, untrimmed_global_stacks<bthread::NormalStackClass>())
            << "round=" << round;
        EXPECT_LE(counter("bthread_stack_count"), base + tls_allowance)
            << "round=" << round;
    }
    stop = true;
    evictor.join();
    const int64_t evicted_after = counter("bthread_stack_evicted_count");
    set_trim_flag("bthread_stack_cache_max", 0);
    flush_stacks();
    trim_all();
    ASSERT_EQ(rounds, round) << "run_burst(512) failed at round=" << round;
    EXPECT_GT(evicted_after, evicted_before);
}

TEST_F(StackTrimDeathTest, concurrent_reclaimers_release_each_stack_once) {
    ASSERT_EXIT({
        clean_cached_stacks();
        int64_t base = counter("bthread_stack_count");
        auto stacks = cache_stacks(256);
        CHECK_EQ(256u, stacks.size());
        int64_t evicted_before = counter("bthread_stack_evicted_count");
        std::atomic<size_t> total(0);
        std::vector<std::thread> reclaimers;
        for (int i = 0; i < 4; ++i) {
            reclaimers.emplace_back([&total] {
                for (;;) {
                    size_t n =
                        bthread::internal::reclaim_idle_stacks_for_test(0);
                    if (n == 0) {
                        break;
                    }
                    total += n;
                }
            });
        }
        for (std::thread& t : reclaimers) { t.join(); }
        CHECK_EQ(256u, total.load());
        CHECK_EQ(base, counter("bthread_stack_count"));
        CHECK_EQ(evicted_before + 256,
                 counter("bthread_stack_evicted_count"));
        for (auto* s : stacks) {
            CHECK(s->storage.bottom == nullptr);
        }
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimDeathTest, cache_max_eviction_batch_size_is_bounded) {
    ASSERT_EXIT({
        clean_cached_stacks();
        // LARGE stacks have one object per chunk, so the budget is exact.
        CHECK_EQ(256u, cache_stacks(256, bthread::STACK_TYPE_LARGE).size());
        int64_t base = counter("bthread_stack_count") - 256;
        CHECK(!GFLAGS_NAMESPACE::SetCommandLineOption(
            "bthread_stack_trim_batch_size", "8").empty());
        int64_t evicted_before = counter("bthread_stack_evicted_count");
        // Each batch evicts at most the batch size, even far above the limit.
        CHECK_EQ(8u, bthread::internal::evict_cache_max_batch_for_test(
                         static_cast<int>(base + 248)));
        CHECK_EQ(base + 248, counter("bthread_stack_count"));
        CHECK_EQ(evicted_before + 8, counter("bthread_stack_evicted_count"));
        CHECK_EQ(8u, bthread::internal::evict_cache_max_batch_for_test(
                         static_cast<int>(base + 240)));
        CHECK_EQ(base + 240, counter("bthread_stack_count"));
        // Budget is min(excess, batch size).
        CHECK_EQ(4u, bthread::internal::evict_cache_max_batch_for_test(
                         static_cast<int>(base + 236)));
        CHECK_EQ(base + 236, counter("bthread_stack_count"));
        CHECK_EQ(0u, bthread::internal::evict_cache_max_batch_for_test(
                         static_cast<int>(base + 236)));
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimDeathTest, background_trimmer_handles_cache_max_and_unmap) {
    ASSERT_EXIT({
        clean_cached_stacks();
        CHECK_EQ(0, bthread_setconcurrency(8));
        bthread_t tid;
        CHECK_EQ(0, bthread_start_background(&tid, &BTHREAD_ATTR_PTHREAD,
            [](void*) -> void* { return nullptr; }, nullptr));
        CHECK_EQ(0, bthread_join(tid, nullptr));
        // Warm TLS stack is never reclaimed.
        auto* warm = NormalFactory::get_stack(bthread::TaskGroup::task_runner);
        CHECK(warm != nullptr);
        NormalFactory::return_stack(warm);
        int64_t base = counter("bthread_stack_count");
        int64_t evicted = counter("bthread_stack_evicted_count");
        int64_t trimmed = counter("bthread_stack_trimmed_count");
        {
            std::thread producer([] {
                CHECK_EQ(256u, cache_stacks(256).size());
            });
            producer.join();
        }
        CHECK_EQ(base + 256, counter("bthread_stack_count"));
        // cache_max leaves 16 mapped stacks that unmap_idle_s then releases.
        set_trim_flag("bthread_stack_cache_max", base + 16);
        set_trim_flag("bthread_stack_unmap_idle_s", 1);
        int64_t deadline = butil::monotonic_time_us() + 15000000;
        while (counter("bthread_stack_evicted_count") < evicted + 256 &&
               butil::monotonic_time_us() < deadline) {
            sleep_ms(20);
        }
        CHECK_EQ(evicted + 256, counter("bthread_stack_evicted_count"));
        CHECK_EQ(base, counter("bthread_stack_count"));
        // Trim and unmap never count the same stack twice.
        CHECK_EQ(trimmed, counter("bthread_stack_trimmed_count"));
        CHECK_EQ(base, counter("bthread_stack_count"));
        CHECK(warm->storage.bottom != nullptr);
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimDeathTest, background_trimmer_unmap_only) {
    ASSERT_EXIT({
        clean_cached_stacks();
        CHECK_EQ(0, bthread_setconcurrency(8));
        bthread_t tid;
        CHECK_EQ(0, bthread_start_background(&tid, &BTHREAD_ATTR_PTHREAD,
            [](void*) -> void* { return nullptr; }, nullptr));
        CHECK_EQ(0, bthread_join(tid, nullptr));
        auto* warm = NormalFactory::get_stack(bthread::TaskGroup::task_runner);
        CHECK(warm != nullptr);
        NormalFactory::return_stack(warm);
        int64_t base = counter("bthread_stack_count");
        int64_t evicted = counter("bthread_stack_evicted_count");
        {
            std::thread producer([] {
                CHECK_EQ(256u, cache_stacks(256).size());
            });
            producer.join();
        }
        CHECK_EQ(base + 256, counter("bthread_stack_count"));
        set_trim_flag("bthread_stack_unmap_idle_s", 1);
        int64_t deadline = butil::monotonic_time_us() + 15000000;
        while (counter("bthread_stack_evicted_count") < evicted + 256 &&
               butil::monotonic_time_us() < deadline) {
            sleep_ms(20);
        }
        CHECK_EQ(evicted + 256, counter("bthread_stack_evicted_count"));
        CHECK_EQ(base, counter("bthread_stack_count"));
        CHECK_EQ(0, counter("bthread_stack_trimmed_count"));
        // Disabling again stops further unmapping.
        set_trim_flag("bthread_stack_unmap_idle_s", 0);
        {
            std::thread producer([] {
                CHECK_EQ(64u, cache_stacks(64).size());
            });
            producer.join();
        }
        int64_t cached = counter("bthread_stack_count");
        CHECK_EQ(base + 64, cached);
        sleep_ms(1500);
        CHECK_EQ(cached, counter("bthread_stack_count"));
        CHECK_EQ(evicted + 256, counter("bthread_stack_evicted_count"));
        // Re-enabling reclaims the new stacks; these are still released only
        // once and are remapped on demand by a real burst.
        set_trim_flag("bthread_stack_unmap_idle_s", 1);
        int64_t deadline2 = butil::monotonic_time_us() + 10000000;
        while (counter("bthread_stack_evicted_count") < evicted + 320 &&
               butil::monotonic_time_us() < deadline2) {
            sleep_ms(20);
        }
        CHECK_EQ(evicted + 320, counter("bthread_stack_evicted_count"));
        CHECK_EQ(base, counter("bthread_stack_count"));
        CHECK(warm->storage.bottom != nullptr);
        CHECK(run_burst(256));
        CHECK_EQ(0, counter("bthread_stack_trimmed_count"));
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimDeathTest, runtime_cache_max_evicts_existing_stacks) {
    ASSERT_EXIT({
        clean_cached_stacks();
        CHECK_EQ(0, bthread_setconcurrency(8));
        bthread_t tid;
        CHECK_EQ(0, bthread_start_background(&tid, &BTHREAD_ATTR_PTHREAD,
            [](void*) -> void* { return nullptr; }, nullptr));
        CHECK_EQ(0, bthread_join(tid, nullptr));
        auto* warm = NormalFactory::get_stack(bthread::TaskGroup::task_runner);
        CHECK(warm != nullptr);
        NormalFactory::return_stack(warm);
        int64_t base = counter("bthread_stack_count");
        int64_t evicted = counter("bthread_stack_evicted_count");
        {
            std::thread producer([] {
                CHECK_EQ(256u, cache_stacks(256).size());
            });
            producer.join();
        }
        // Trimmer already runs but the limit is disabled.
        sleep_ms(1200);
        CHECK_EQ(evicted, counter("bthread_stack_evicted_count"));
        CHECK_EQ(base + 256, counter("bthread_stack_count"));
        set_trim_flag("bthread_stack_cache_max", base);
        int64_t deadline = butil::monotonic_time_us() + 10000000;
        while (counter("bthread_stack_evicted_count") < evicted + 256 &&
               butil::monotonic_time_us() < deadline) {
            sleep_ms(20);
        }
        CHECK_EQ(evicted + 256, counter("bthread_stack_evicted_count"));
        CHECK_EQ(base, counter("bthread_stack_count"));
        // Disabling again stops further eviction.
        set_trim_flag("bthread_stack_cache_max", 0);
        {
            std::thread producer([] {
                CHECK_EQ(64u, cache_stacks(64).size());
            });
            producer.join();
        }
        int64_t cached = counter("bthread_stack_count");
        CHECK_EQ(base + 64, cached);
        sleep_ms(1500);
        CHECK_EQ(cached, counter("bthread_stack_count"));
        CHECK_EQ(evicted + 256, counter("bthread_stack_evicted_count"));
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimDeathTest, background_trimmer_runs_during_bursts) {
    ASSERT_EXIT({
        clean_cached_stacks();
        CHECK_EQ(0, bthread_setconcurrency(8));
        bthread_t tid;
        CHECK_EQ(0, bthread_start_background(&tid, &BTHREAD_ATTR_PTHREAD,
            [](void*) -> void* { return nullptr; }, nullptr));
        CHECK_EQ(0, bthread_join(tid, nullptr));
        auto* warm = NormalFactory::get_stack(bthread::TaskGroup::task_runner);
        CHECK(warm != nullptr);
        NormalFactory::return_stack(warm);
        int64_t base = counter("bthread_stack_count");
        int64_t evicted = counter("bthread_stack_evicted_count");
        // The limit is below active + TLS stacks, so the background thread
        // must be evicting while bursts are borrowing and returning stacks.
        set_trim_flag("bthread_stack_cache_max", 1);
        set_trim_flag("bthread_stack_unmap_idle_s", 1);
        set_trim_flag("bthread_stack_trim_idle_s", 1);
        const int64_t tls_allowance = 9 * FLAGS_tc_stack_normal;
        for (int round = 0; round < 3; ++round) {
            CHECK(run_burst(1024));
            int64_t deadline = butil::monotonic_time_us() + 15000000;
            while (butil::monotonic_time_us() < deadline &&
                   (untrimmed_global_stacks<bthread::NormalStackClass>() != 0 ||
                    counter("bthread_stack_count") > base + tls_allowance)) {
                sleep_ms(20);
            }
            CHECK_EQ(0u, untrimmed_global_stacks<bthread::NormalStackClass>())
                << "round=" << round;
            CHECK_LE(counter("bthread_stack_count"), base + tls_allowance)
                << "round=" << round;
        }
        CHECK_GT(counter("bthread_stack_evicted_count"), evicted);
        CHECK(warm->storage.bottom != nullptr);
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(StackTrimTest, reclaim_races_with_bursts) {
    cache_stacks(2048);
    ASSERT_EQ(0, bthread_setconcurrency(8));
    std::atomic<bool> stop(false);
    std::thread reclaimer([&] {
        while (!stop.load()) {
            bthread::internal::reclaim_idle_stacks_for_test(0);
            std::this_thread::yield();
        }
    });
    bool ok = true;
    for (int round = 0; round < 4 && ok; ++round) {
        ok = run_burst(1024);
    }
    stop = true;
    reclaimer.join();
    ASSERT_TRUE(ok);
}

#endif // BTHREAD_STACK_TRIM_SUPPORTED
}  // namespace
