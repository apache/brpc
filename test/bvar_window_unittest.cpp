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

#include <pthread.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <memory>
#include <list>
#include <iostream>
#include <sstream>
#include <thread>
#include <vector>
#include <butil/time.h>
#include <butil/macros.h>
#include <butil/logging.h>                          // logging::StringSink
#include <butil/compiler_specific.h>                // BUTIL_USE_ASAN
#include <gflags/gflags.h>
#include <gtest/gtest.h>
#include "bvar/bvar.h"
#include "bvar/window.h"

class WindowTest : public testing::Test {
protected:
    void SetUp() {}
    void TearDown() {}
};

struct BlockingSample {
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};

    void block() {
        entered.store(true, std::memory_order_release);
        while (!release.load(std::memory_order_acquire)) {
            usleep(1000);
        }
    }
};

class BlockingPerSecond : public bvar::PerSecond<bvar::Adder<int> > {
public:
    explicit BlockingPerSecond(bvar::Adder<int>* adder)
        : bvar::PerSecond<bvar::Adder<int> >(adder) {}

    int get_value(time_t window_size) const override {
        sample.block();
        return bvar::PerSecond<bvar::Adder<int> >::get_value(window_size);
    }

    mutable BlockingSample sample;
};

template <typename T>
static void check_stop_waits_for_sample(T& owner, BlockingSample& sample,
                                        std::string name) {
    const int64_t deadline = butil::cpuwide_time_us() + 5000000L;
    while (!sample.entered.load(std::memory_order_acquire) &&
           butil::cpuwide_time_us() < deadline) {
        usleep(1000);
    }
    const bool entered = sample.entered.load(std::memory_order_acquire);
    std::atomic<bool> stopped(false);
    std::thread stopper([&] {
        owner.hide_and_stop_series();
        stopped.store(true, std::memory_order_release);
    });
    // Wait until the stopper has removed the exposure before testing whether
    // it is blocked waiting for the active sample.
    const int64_t hide_deadline = butil::cpuwide_time_us() + 5000000L;
    bool hidden = false;
    do {
        std::vector<std::string> names;
        bvar::Variable::list_exposed(&names);
        hidden = std::find(names.begin(), names.end(), name) == names.end();
        if (hidden) {
            break;
        }
        usleep(1000);
    } while (butil::cpuwide_time_us() < hide_deadline);
    const int64_t stop_deadline = butil::cpuwide_time_us() + 100000L;
    while (!stopped.load(std::memory_order_acquire) &&
           butil::cpuwide_time_us() < stop_deadline) {
        usleep(1000);
    }
    const bool stopped_early = stopped.load(std::memory_order_acquire);
    sample.release.store(true, std::memory_order_release);
    stopper.join();
    EXPECT_TRUE(entered);
    EXPECT_TRUE(hidden);
    EXPECT_FALSE(stopped_early);
    EXPECT_TRUE(stopped.load(std::memory_order_acquire));
}

TEST_F(WindowTest, stop_series_waits_for_active_sample) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    bvar::FLAGS_save_series = true;
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "bvar_enable_sampling", "true").empty());
    bvar::Adder<int> adder;
    BlockingPerSecond per_second(&adder);
    ASSERT_EQ(0, per_second.expose("window_stop_active_series_test"));
    check_stop_waits_for_sample(per_second, per_second.sample, per_second.name());
}

TEST_F(WindowTest, latency_recorder_stops_all_series_before_base_teardown) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    bvar::FLAGS_save_series = true;
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "bvar_enable_sampling", "true").empty());
    BlockingSample sample;
    bvar::LatencyRecorder recorder;
    // Install the gate before expose() can schedule the percentile callback.
    recorder._latency_p1._getfn = [](void* arg) -> int64_t {
        static_cast<BlockingSample*>(arg)->block();
        return 0;
    };
    recorder._latency_p1._arg = &sample;
    const int rc = recorder.expose("recorder_stop_active_series_test");
    if (rc != 0) {
        sample.release.store(true, std::memory_order_release);
    }
    ASSERT_EQ(0, rc);

    // Check the destructor's helper while the members are still alive. Their
    // own destructors would otherwise mask a missing stop in the recorder.
    const bvar::Variable* members[] = {
        &recorder._count, &recorder._qps, &recorder._latency_p1,
        &recorder._latency_p2, &recorder._latency_p3, &recorder._latency_999,
        &recorder._latency_9999, &recorder._latency_percentiles,
        &recorder._latency_window, &recorder._max_latency_window
    };
    bvar::SeriesOptions options;
    options.test_only = true;
    std::ostringstream os;
    for (const auto* member : members) {
        EXPECT_EQ(0, member->describe_series(os, options)) << member->name();
    }
    check_stop_waits_for_sample(recorder, sample, recorder._latency_p1.name());
    for (const auto* member : members) {
        EXPECT_EQ(1, member->describe_series(os, options));
    }
    // Destruction calls the same helper again.
}

TEST_F(WindowTest, latency_recorder_destructor_stops_series_before_members) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    bvar::FLAGS_save_series = true;
    bool stopped_before_p1_destructor = false;
    {
        bvar::LatencyRecorder recorder;
        auto* p1 = &recorder._latency_p1;
        ASSERT_EQ(0, p1->expose("recorder_destructor_series_test"));
        ASSERT_NE(nullptr, p1->_series_sampler);

        // _latency_percentiles is the first base member destroyed. Its unused
        // exposure handle gives us a checkpoint while p1 is still alive and
        // before ~PassiveStatus() can mask a missing stop in ~LatencyRecorder().
        recorder._latency_percentiles._ref = bvar::Variable::SharedExposedRef(
            nullptr, [p1, &stopped_before_p1_destructor](std::nullptr_t) {
                stopped_before_p1_destructor = (p1->_series_sampler == nullptr);
            });
    }
    EXPECT_TRUE(stopped_before_p1_destructor);
}

TEST_F(WindowTest, window) {
    const int window_size = 2;
    // test bvar::Adder
    bvar::Adder<int> adder;
    bvar::Window<bvar::Adder<int> > window_adder(&adder, window_size);
    bvar::PerSecond<bvar::Adder<int> > per_second_adder(&adder, window_size);
    bvar::WindowEx<bvar::Adder<int>, 2> window_ex_adder("window_ex_adder");
    bvar::PerSecondEx<bvar::Adder<int>, window_size> per_second_ex_adder("per_second_ex_adder");

    // test bvar::Maxer
    bvar::Maxer<int> maxer;
    bvar::Window<bvar::Maxer<int> > window_maxer(&maxer, window_size);
    bvar::WindowEx<bvar::Maxer<int>, window_size> window_ex_maxer;

    // test bvar::Miner
    bvar::Miner<int> miner;
    bvar::Window<bvar::Miner<int> > window_miner(&miner, window_size);
    bvar::WindowEx<bvar::Miner<int>, window_size> window_ex_miner;

    // test bvar::IntRecorder
    bvar::IntRecorder recorder;
    bvar::Window<bvar::IntRecorder> window_int_recorder(&recorder, window_size);
    bvar::WindowEx<bvar::IntRecorder, window_size> window_ex_int_recorder("window_ex_int_recorder");

    adder << 10;
    window_ex_adder << 10;
    per_second_ex_adder << 10;

    maxer << 10;
    window_ex_maxer << 10;
    miner << 10;
    window_ex_miner << 10;

    recorder << 10;
    window_ex_int_recorder << 10;

    sleep(1);
    adder << 2;
    window_ex_adder << 2;
    per_second_ex_adder << 2;

    maxer << 2;
    window_ex_maxer << 2;
    miner << 2;
    window_ex_miner << 2;

    recorder << 2;
    window_ex_int_recorder << 2;
    sleep(1);

    ASSERT_EQ(window_adder.get_value(), window_ex_adder.get_value());
    ASSERT_EQ(per_second_adder.get_value(), per_second_ex_adder.get_value());

    ASSERT_EQ(window_maxer.get_value(), window_ex_maxer.get_value());
    ASSERT_EQ(window_miner.get_value(), window_ex_miner.get_value());

    bvar::Stat recorder_stat = window_int_recorder.get_value();
    bvar::Stat window_ex_recorder_stat = window_ex_int_recorder.get_value();
    ASSERT_EQ(recorder_stat.get_average_int(), window_ex_recorder_stat.get_average_int());
    ASSERT_DOUBLE_EQ(recorder_stat.get_average_double(), window_ex_recorder_stat.get_average_double());
}

// A Window/PerSecond outliving the bvar it references violates the contract
// documented in bvar/window.h. Before this was handled, the Window was left with
// a dangling sampler pointer (the sampling thread had already deleted it), which
// silently became a use-after-free. Now:
//   - Sampler::destroy() notices it is still borrowed, reports the misuse and
//     marks the sampler so that the sampling thread leaks it instead of deleting
//     it, keeping the borrower's pointer valid (edge A);
//   - the series sampler holds a COPY of the var's operator, so appending to the
//     series never dereferences the destructed var (edge B).
//
// NOTE: this test leaks the sampler ON PURPOSE, hence it is skipped under ASan
// (which bundles LeakSanitizer) that would (correctly) report that leak.
#ifndef BUTIL_USE_ASAN
TEST_F(WindowTest, window_outliving_referenced_var) {
    bvar::PerSecond<bvar::Adder<int64_t> >* ps = nullptr;
    {
        // Named so that the diagnostic below can identify the offending bvar.
        bvar::Adder<int64_t> a("window_outliving_referenced_var_adder");
        a << 10;
        ps = new bvar::PerSecond<bvar::Adder<int64_t> >(&a, 1);
        // Expose it so that a series sampler is created as well, covering the
        // path where the series operator would touch the var (edge B).
        ASSERT_EQ(0, ps->expose("window_outliving_referenced_var"));
        sleep(1);
    }
    // `a' is destructed while `ps' still borrows its sampler. Give the sampling
    // thread a chance to walk the destroy branch.
    sleep(2);
    // Used to be a use-after-free; the sampler memory is still valid now, `ps'
    // merely stops receiving new samples.
    (void)ps->get_value();
    std::ostringstream os;
    ps->describe(os, false);
    // remove_borrower() on the leaked sampler is safe too.
    delete ps;
}
#endif // BUTIL_USE_ASAN
