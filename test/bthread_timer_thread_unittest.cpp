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

#include <gtest/gtest.h>
#include <gflags/gflags.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "bthread/sys_futex.h"
#include "bthread/timer_thread.h"
#include "bthread/bthread.h"
#include "butil/logging.h"

namespace {

constexpr std::chrono::seconds kTestTimeout(10);

// A generous deadline bounds failures, not the scheduler's response time.
// Predicates must read atomics or otherwise synchronize with the timer thread.
template <typename Predicate>
bool WaitUntil(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + kTestTimeout;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        usleep(1000);
    }
    return true;
}

long timespec_diff_us(const timespec& ts1, const timespec& ts2) {
    return (ts1.tv_sec - ts2.tv_sec) * 1000000L +
        (ts1.tv_nsec - ts2.tv_nsec) / 1000;
}

// A simple class, could keep track of the time when it is invoked.
class TimeKeeper {
public:
    TimeKeeper(timespec run_time)
        : _expect_run_time(run_time), _name(nullptr), _sleep_ms(0) {}
    TimeKeeper(timespec run_time, const char* name/*must be string constant*/)
        : _expect_run_time(run_time), _name(name), _sleep_ms(0) {}
    TimeKeeper(timespec run_time, const char* name/*must be string constant*/,
               int sleep_ms)
        : _expect_run_time(run_time), _name(name), _sleep_ms(sleep_ms) {}

    void schedule(bthread::TimerThread* timer_thread) {
        _task_id = timer_thread->schedule(
            TimeKeeper::routine, this, _expect_run_time);
    }

    void run()
    {
        timespec current_time;
        clock_gettime(CLOCK_REALTIME, &current_time);
        if (_name) {
            LOG(INFO) << "Run `" << _name << "'";
        } else {
            LOG(INFO) << "Run timer task";
        }
        _run_times.push_back(current_time);
        _started.store(true, butil::memory_order_release);
        int saved_sleep_ms = _sleep_ms.load();
        if (saved_sleep_ms > 0) {
            timespec timeout = butil::milliseconds_to_timespec(saved_sleep_ms);
            bthread::futex_wait_private(&_sleep_ms, saved_sleep_ms, &timeout);
        }
        _finished.store(true, butil::memory_order_release);
    }

    void wakeup() {
        if (_sleep_ms != 0) {
            _sleep_ms = 0;
            bthread::futex_wake_private(&_sleep_ms, 1);
        } else {
            LOG(ERROR) << "No need to wakeup "
                       << (_name ? _name : "") << " task_id=" << _task_id;
        }
    }

    // verify the first run is in specified time range.
    void expect_first_run()
    {
        expect_first_run(_expect_run_time);
    }

    void expect_first_run(timespec expect_run_time)
    {
        ASSERT_TRUE(!_run_times.empty());
        long diff = timespec_diff_us(_run_times[0], expect_run_time);
        EXPECT_GE(diff, 0);
        // Keep a generous bound to catch a stalled timer without depending on
        // narrow scheduler-latency assumptions.
        EXPECT_LT(diff, 10000000L);
    }
    
    void expect_not_run() {
        EXPECT_FALSE(_started.load(butil::memory_order_acquire));
    }

    static void routine(void *arg)
    {
        TimeKeeper* keeper = (TimeKeeper*)arg;
        keeper->run();
    }

    bool wait_finished() {
        return WaitUntil([this] {
            return _finished.load(butil::memory_order_acquire);
        });
    }

    bool wait_started() {
        return WaitUntil([this] {
            return _started.load(butil::memory_order_acquire);
        });
    }

    timespec _expect_run_time;
    bthread::TimerThread::TaskId _task_id;

private:
    const char* _name;
    butil::atomic<int> _sleep_ms;
    butil::atomic<bool> _started{false};
    butil::atomic<bool> _finished{false};
    std::vector<timespec> _run_times;
};

TEST(TimerThreadTest, RunTasks) {
    bthread::TimerThread timer_thread;
    ASSERT_EQ(0, timer_thread.start(nullptr));

    timespec time_20ms_later = butil::milliseconds_from_now(20);
    TimeKeeper keeper1(time_20ms_later, "keeper1");
    keeper1.schedule(&timer_thread);

    timespec time_1h_later = butil::seconds_from_now(3600);
    TimeKeeper keeper2(time_1h_later, "keeper2");
    keeper2.schedule(&timer_thread);
    
    timespec time_10ms_later = butil::milliseconds_from_now(10);
    TimeKeeper keeper3(time_10ms_later, "keeper3");
    keeper3.schedule(&timer_thread);

    TimeKeeper keeper4(time_1h_later, "keeper4");
    keeper4.schedule(&timer_thread);

    TimeKeeper keeper5(time_1h_later, "keeper5");
    keeper5.schedule(&timer_thread);
    
    ASSERT_EQ(0, timer_thread.unschedule(keeper2._task_id));
    ASSERT_EQ(0, timer_thread.unschedule(keeper4._task_id));

    timespec old_time = { 0, 0 };
    TimeKeeper keeper6(old_time, "keeper6");
    timespec keeper6_addtime = butil::seconds_from_now(0);
    keeper6.schedule(&timer_thread);

    ASSERT_TRUE(keeper1.wait_started());
    ASSERT_TRUE(keeper3.wait_started());
    ASSERT_TRUE(keeper6.wait_started());
    LOG(INFO) << "Stop timer_thread";
    butil::Timer tm;
    tm.start();
    timer_thread.stop_and_join();
    tm.stop();
    // stop_and_join() should wake the timer thread instead of waiting for the
    // tasks scheduled an hour later. Allow for CI runner scheduling delays.
    ASSERT_LT(tm.m_elapsed(), 10000);

    // verify all runs in expected time range.
    keeper1.expect_first_run();
    keeper2.expect_not_run();
    keeper3.expect_first_run();
    keeper4.expect_not_run();
    keeper5.expect_not_run();
    keeper6.expect_first_run(keeper6_addtime);
}

// If the scheduled time is before start time, then should run it
// immediately.
TEST(TimerThreadTest, start_after_schedule) {
    bthread::TimerThread timer_thread;
    timespec past_time = { 0, 0 };
    TimeKeeper keeper(past_time, "keeper1");
    keeper.schedule(&timer_thread);
    ASSERT_EQ(bthread::TimerThread::INVALID_TASK_ID, keeper._task_id);
    ASSERT_EQ(0, timer_thread.start(nullptr));
    keeper.schedule(&timer_thread);
    ASSERT_NE(bthread::TimerThread::INVALID_TASK_ID, keeper._task_id);
    timespec current_time = butil::seconds_from_now(0);
    sleep(1);  // make sure timer thread start and run
    timer_thread.stop_and_join();
    keeper.expect_first_run(current_time);
}

class TestTask {
public:
    TestTask(bthread::TimerThread* timer_thread, TimeKeeper* keeper1,
             TimeKeeper* keeper2, int expected_unschedule_result)
        : _timer_thread(timer_thread)
        , _keeper1(keeper1)
        , _keeper2(keeper2)
        , _expected_unschedule_result(expected_unschedule_result) {
    }
            
    void run()
    {
        clock_gettime(CLOCK_REALTIME, &_running_time);
        EXPECT_EQ(_expected_unschedule_result,
                  _timer_thread->unschedule(_keeper1->_task_id));
        _keeper2->schedule(_timer_thread);
    }

    static void routine(void* arg)
    {
        TestTask* task = (TestTask*)arg;
        task->run();
    }
    timespec _running_time;

private:
    bthread::TimerThread* _timer_thread;  // not owned.
    TimeKeeper* _keeper1;  // not owned.
    TimeKeeper* _keeper2;  // not owned.
    int _expected_unschedule_result;
};

// Perform schedule and unschedule inside a running task
TEST(TimerThreadTest, schedule_and_unschedule_in_task) {
    bthread::TimerThread timer_thread;
    timespec past_time = { 0, 0 };
    timespec future_time = { std::numeric_limits<int>::max(), 0 };
    timespec _500ms_after = butil::milliseconds_from_now(500);

    TimeKeeper keeper1(future_time, "keeper1");
    TimeKeeper keeper2(past_time, "keeper2");
    TimeKeeper keeper3(past_time, "keeper3");
    TimeKeeper keeper4(past_time, "keeper4");
    TimeKeeper keeper5(_500ms_after, "keeper5", 60000);

    ASSERT_EQ(0, timer_thread.start(nullptr));
    keeper1.schedule(&timer_thread);  // start keeper1
    timespec keeper3_addtime = butil::seconds_from_now(0);
    keeper3.schedule(&timer_thread);  // start keeper3
    keeper5.schedule(&timer_thread);  // start keeper5
    // Preserve timer-thread cleanup even when a callback starts late.
    EXPECT_TRUE(keeper3.wait_started());
    EXPECT_TRUE(keeper5.wait_started());

    TestTask test_task1(&timer_thread, &keeper1, &keeper2, 0);
    timer_thread.schedule(TestTask::routine, &test_task1, past_time);

    TestTask test_task2(&timer_thread, &keeper3, &keeper4, -1);
    timer_thread.schedule(TestTask::routine, &test_task2, past_time);

    // test_task1/2 should be both blocked by keeper5.
    keeper2.expect_not_run();
    keeper4.expect_not_run();

    // unscheduling (running) keeper5 should have no effect and returns 1
    ASSERT_EQ(1, timer_thread.unschedule(keeper5._task_id));
    
    // wake up keeper5 to let test_task1/2 run.
    keeper5.wakeup();
    EXPECT_TRUE(keeper2.wait_started());
    EXPECT_TRUE(keeper4.wait_started());

    timer_thread.stop_and_join();
    timespec finish_time;
    clock_gettime(CLOCK_REALTIME, &finish_time);

    keeper1.expect_not_run();
    keeper2.expect_first_run(test_task1._running_time);
    keeper3.expect_first_run(keeper3_addtime);
    keeper4.expect_first_run(test_task2._running_time);
    keeper5.expect_first_run();
}

static void noop_routine(void*) {}

void count_routine(void* arg) {
    static_cast<std::atomic<int>*>(arg)->fetch_add(1,
                                                   std::memory_order_release);
}

class TimerThreadStopGuard {
public:
    explicit TimerThreadStopGuard(bthread::TimerThread* timer_thread)
        : _timer_thread(timer_thread) {}

    ~TimerThreadStopGuard() {
        _timer_thread->stop_and_join();
    }

private:
    bthread::TimerThread* _timer_thread;
};

// RAII helper: set a gflag for the duration of a test and restore its previous
// value on scope exit, so tests don't leak configuration into later tests and
// cause order-dependent failures.
class ScopedFlag {
public:
    ScopedFlag(const char* name, const char* value) : _name(name) {
        EXPECT_TRUE(GFLAGS_NAMESPACE::GetCommandLineOption(name, &_old_value));
        EXPECT_FALSE(
            GFLAGS_NAMESPACE::SetCommandLineOption(name, value).empty());
    }
    ~ScopedFlag() {
        GFLAGS_NAMESPACE::SetCommandLineOption(_name.c_str(), _old_value.c_str());
    }
private:
    std::string _name;
    std::string _old_value;
};

class TimerWaitGate {
public:
    TimerWaitGate(int first_blocking_arrival = 1,
                  int last_blocking_arrival = 2)
        : _first_blocking_arrival(first_blocking_arrival)
        , _last_blocking_arrival(last_blocking_arrival) {
    }

    void arrive() {
        std::unique_lock<std::mutex> lock(_mutex);
        const int arrival = ++_arrivals;
        _cv.notify_all();
        if (arrival < _first_blocking_arrival ||
            arrival > _last_blocking_arrival) {
            return;
        }
        _cv.wait(lock, [this, arrival] { return _released >= arrival; });
    }

    bool wait_for_arrivals(int target) {
        std::unique_lock<std::mutex> lock(_mutex);
        return _cv.wait_for(lock, kTestTimeout, [this, target] {
            return _arrivals >= target;
        });
    }

    void release(int arrival) {
        std::lock_guard<std::mutex> lock(_mutex);
        _released = std::max(_released, arrival);
        _cv.notify_all();
    }

    void release_all() { release(std::numeric_limits<int>::max()); }

    ~TimerWaitGate() { release_all(); }

private:
    std::mutex _mutex;
    std::condition_variable _cv;
    int _arrivals = 0;
    int _released = 0;
    const int _first_blocking_arrival;
    const int _last_blocking_arrival;
};

void block_before_timer_wait(void* arg) {
    static_cast<TimerWaitGate*>(arg)->arrive();
}

class ScopedTimerWaitHook {
public:
    ScopedTimerWaitHook(bthread::TimerThread* timer_thread,
                        void (*hook)(void*), void* arg)
        : _timer_thread(timer_thread) {
        _timer_thread->_before_wait_hook = hook;
        _timer_thread->_before_wait_hook_arg = arg;
    }

    ~ScopedTimerWaitHook() {
        _timer_thread->_before_wait_hook = nullptr;
        _timer_thread->_before_wait_hook_arg = nullptr;
    }

private:
    bthread::TimerThread* _timer_thread;
};

class ScopedTimerBucketScanHook {
public:
    ScopedTimerBucketScanHook(bthread::TimerThread* timer_thread,
                              TimerWaitGate* gate)
        : _timer_thread(timer_thread) {
        _timer_thread->_before_bucket_scan_hook = block_before_timer_wait;
        _timer_thread->_before_bucket_scan_hook_arg = gate;
    }

    ~ScopedTimerBucketScanHook() {
        _timer_thread->_before_bucket_scan_hook = nullptr;
        _timer_thread->_before_bucket_scan_hook_arg = nullptr;
    }

private:
    bthread::TimerThread* _timer_thread;
};

class TimerThreadHookStopGuard {
public:
    TimerThreadHookStopGuard(bthread::TimerThread* timer_thread,
                             TimerWaitGate* first_gate,
                             TimerWaitGate* second_gate = nullptr)
        : _timer_thread(timer_thread)
        , _first_gate(first_gate)
        , _second_gate(second_gate) {}

    ~TimerThreadHookStopGuard() {
        _first_gate->release_all();
        if (_second_gate != nullptr) {
            _second_gate->release_all();
        }
        _timer_thread->stop_and_join();
    }

private:
    bthread::TimerThread* _timer_thread;
    TimerWaitGate* _first_gate;
    TimerWaitGate* _second_gate;
};

TEST(TimerThreadTest, sparse_buckets_execute_tasks) {
    bthread::TimerThread timer_thread;
    bthread::TimerThreadOptions options;
    options.num_buckets = 1024;
    ASSERT_EQ(0, timer_thread.start(&options));

    std::atomic<int> completed(0);
    TimerThreadStopGuard stop_timer(&timer_thread);
    const int kTasks = 64;
    for (int i = 0; i < kTasks; ++i) {
        ASSERT_NE(bthread::TimerThread::INVALID_TASK_ID,
                  timer_thread.schedule(count_routine, &completed,
                                        butil::microseconds_from_now(1)));
        for (int retry = 0;
             retry < 1000 && completed.load(std::memory_order_acquire) <= i;
             ++retry) {
            bthread_usleep(1000);
        }
        ASSERT_EQ(i + 1, completed.load(std::memory_order_acquire));
    }
}

TEST(TimerThreadTest, later_empty_bucket_publication_survives_stale_hint) {
    // Sweep the two cancelled heap entries when the cleanup task arrives.
    ScopedFlag sweep_flag("brpc_timer_heap_sweep_min_size", "3");
    ScopedFlag wakeup_flag("brpc_timer_max_wakeup_interval_ms", "50");
    bthread::TimerThread timer_thread;
    bthread::TimerThreadOptions options;
    options.num_buckets = 1;
    TimerWaitGate wait_gate;
    // The first two scans run freely. The third scan is the exact
    // snapshot-to-scan interval under test.
    TimerWaitGate scan_gate(3, 3);
    ScopedTimerWaitHook wait_hook(&timer_thread, block_before_timer_wait,
                                  &wait_gate);
    ScopedTimerBucketScanHook scan_hook(&timer_thread, &scan_gate);
    // Construct this last: its destructor releases the hook gate and joins
    // the timer before the hook or gate can be destroyed.
    TimerThreadHookStopGuard stop_timer(&timer_thread, &wait_gate, &scan_gate);
    ASSERT_EQ(0, timer_thread.start(&options));

    // Wake the initial empty wait with an anchor. The second wait is reached
    // only after that anchor has moved into the private heap.
    ASSERT_TRUE(wait_gate.wait_for_arrivals(1));
    const auto anchor = timer_thread.schedule(noop_routine, nullptr,
                                              butil::seconds_from_now(3600));
    ASSERT_NE(bthread::TimerThread::INVALID_TASK_ID, anchor);
    wait_gate.release(1);
    ASSERT_TRUE(wait_gate.wait_for_arrivals(2));

    // Let this wait time out once. Then the third iteration is blocked after
    // its signal snapshot and before it scans the now-empty bucket. Disable
    // future periodic wakeups so a misplaced snapshot cannot be rescued.
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
                     "brpc_timer_max_wakeup_interval_ms", "0").empty());
    wait_gate.release(2);
    ASSERT_TRUE(scan_gate.wait_for_arrivals(3));

    // The empty-to-nonempty publication races with this scan. A stale false
    // is legal. With snapshot-before-scan, futex_wait sees the sequence change
    // and the next loop drains this task. With snapshot-after-scan, it accepts
    // the new value and sleeps until the one-hour anchor.
    const auto late = timer_thread.schedule(noop_routine, nullptr,
                                            butil::seconds_from_now(3601));
    ASSERT_NE(bthread::TimerThread::INVALID_TASK_ID, late);
    timer_thread.force_empty_bucket_hint_once_for_test(0);
    scan_gate.release(3);

    ASSERT_TRUE(WaitUntil([&timer_thread] {
        return timer_thread._npending.load(butil::memory_order_relaxed) == 2;
    }));
    ASSERT_EQ(0, timer_thread.unschedule(anchor));
    ASSERT_EQ(0, timer_thread.unschedule(late));
    ASSERT_NE(bthread::TimerThread::INVALID_TASK_ID,
              timer_thread.schedule(noop_routine, nullptr, butil::seconds_from_now(0)));
    ASSERT_TRUE(WaitUntil([&] { return timer_thread._npending.load() == 0; }));
}

TEST(TimerThreadTest, later_task_in_empty_bucket_wakes_waiter) {
    ScopedFlag wakeup_flag("brpc_timer_max_wakeup_interval_ms", "0");
    // A producer can legally beat the consumer into futex_wait. Retry that
    // interleaving with a fresh timer; only a wake returning 1 counts.
    for (int attempt = 0; attempt < 8; ++attempt) {
        bthread::TimerThread timer;
        timer._reclaim_pending_on_stop_for_test = true;
        TimerWaitGate gate;
        ScopedTimerWaitHook hook(&timer, block_before_timer_wait, &gate);
        TimerThreadHookStopGuard guard(&timer, &gate);
        ASSERT_EQ(0, timer.start(nullptr));
        ASSERT_TRUE(gate.wait_for_arrivals(1));
        const auto anchor = timer.schedule(noop_routine, nullptr,
                                           butil::seconds_from_now(3600));
        ASSERT_NE(bthread::TimerThread::INVALID_TASK_ID, anchor);
        gate.release(1);
        ASSERT_TRUE(gate.wait_for_arrivals(2));
        ASSERT_EQ(1, timer._npending.load());
        const int before = timer._nsignals;
        const auto wakeups = timer._schedule_wakeups_for_test.load();
        gate.release(2);
        // Give the consumer time to park. The syscall result below is the
        // evidence that it actually did so.
        std::this_thread::sleep_for(std::chrono::milliseconds(1 << attempt));
        const auto late = timer.schedule(noop_routine, nullptr,
                                         butil::seconds_from_now(3601));
        ASSERT_NE(bthread::TimerThread::INVALID_TASK_ID, late);
        EXPECT_EQ(before + 1, timer._nsignals);
        const bool woke_waiter = timer._schedule_wakeups_for_test.load() == wakeups + 1;
        // No other producer, periodic timeout, or cleanup wake can help late.
        ASSERT_TRUE(WaitUntil([&] { return timer._npending.load() == 2; }));

        if (woke_waiter) {
            return;
        }
    }
    GTEST_SKIP() << "All late tasks reached the heap, but no attempt observed a parked waiter";
}

// All producers use one bucket so Bucket::schedule() overlaps the timer
// thread's consume_tasks(). This is primarily a TSAN regression for the
// bucket-head publication race; the completion count also keeps it a normal
// concurrent scheduling test.
TEST(TimerThreadTest, concurrent_schedule_single_bucket) {
    bthread::TimerThread timer_thread;
    bthread::TimerThreadOptions options;
    options.num_buckets = 1;
    ASSERT_EQ(0, timer_thread.start(&options));

    const int kProducers = 4;
    const int kTasksPerProducer = 100000;
    const int kTotal = kProducers * kTasksPerProducer;
    std::atomic<bool> start(false);
    std::atomic<int> scheduled(0);
    std::atomic<int> completed(0);
    TimerThreadStopGuard stop_timer(&timer_thread);
    std::vector<std::thread> producers;
    producers.reserve(kProducers);
    for (int i = 0; i < kProducers; ++i) {
        producers.emplace_back([&] {
            while (!start.load(std::memory_order_acquire)) {
            }
            for (int j = 0; j < kTasksPerProducer; ++j) {
                if (timer_thread.schedule(count_routine, &completed,
                                          butil::microseconds_from_now(1)) !=
                    bthread::TimerThread::INVALID_TASK_ID) {
                    scheduled.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    start.store(true, std::memory_order_release);
    for (auto& producer : producers) {
        producer.join();
    }

    ASSERT_EQ(kTotal, scheduled.load(std::memory_order_relaxed));
    ASSERT_TRUE(WaitUntil([&completed] {
        return completed.load(std::memory_order_acquire) == kTotal;
    }));
    // join waits for the final callback to return and for run_and_delete() to
    // return its Task to ResourcePool before the test can finish.
    timer_thread.stop_and_join();
}

// Tasks that are unscheduled after being pulled into the timer thread's
// internal heap must not stay there (occupying a pooled Task slot) until
// their run_time. With large timeouts that would let memory grow ~ qps *
// timeout. The timer thread should sweep them out and keep the heap bounded.
TEST(TimerThreadTest, sweep_unscheduled_tasks_in_heap) {
    // Lower the sweep threshold so the test doesn't need a huge heap.
    ScopedFlag sweep_flag("brpc_timer_heap_sweep_min_size", "512");

    bthread::TimerThread timer_thread;
    ASSERT_EQ(0, timer_thread.start(nullptr));

    // Run far enough in the future that these tasks never fire on their own.
    timespec far = butil::seconds_from_now(100000);
    size_t kBatch = 2000;
    size_t kRounds = 20;

    int64_t max_pending = 0;
    for (size_t r = 0; r < kRounds; ++r) {
        std::vector<bthread::TimerThread::TaskId> ids;
        ids.reserve(kBatch);
        for (size_t i = 0; i < kBatch; ++i) {
            ids.push_back(timer_thread.schedule(noop_routine, nullptr, far));
        }
        // A near-term task forces the timer thread to wake up and consume the
        // buckets, so the far tasks above land in the heap (alive).
        timer_thread.schedule(noop_routine, nullptr,
                              butil::milliseconds_from_now(1));
        ASSERT_TRUE(WaitUntil([&] {
            return timer_thread._npending.load(butil::memory_order_relaxed) >=
                   static_cast<int64_t>(kBatch);
        }));

        // Now unschedule the far tasks: they become dead-in-heap, exactly the
        // case that used to linger until run_time.
        for (size_t i = 0; i < ids.size(); ++i) {
            timer_thread.unschedule(ids[i]);
        }
        // Another near-term task wakes the timer thread again, triggering the
        // sweep that reclaims the dead tasks.
        timer_thread.schedule(noop_routine, nullptr,
                              butil::milliseconds_from_now(1));
        // A callback acknowledgement ensures a timer pass completed. Heap
        // reclamation is checked across rounds below (sweeps are amortized).
        TimeKeeper consumed(butil::seconds_from_now(0));
        consumed.schedule(&timer_thread);
        if (!consumed.wait_finished()) {
            timer_thread.stop_and_join();
            FAIL() << "Timer did not consume the wakeup task";
        }

        // Read the internal heap size directly (brpc tests are built with
        // -fno-access-control, so no public accessor is needed).
        int64_t pending =
            timer_thread._npending.load(butil::memory_order_relaxed);
        LOG(INFO) << "round=" << r << " pending=" << pending;
        max_pending = std::max(max_pending, pending);
    }

    // Without the sweep, pending would grow to ~ kBatch * kRounds (40000).
    // With it, the heap is bounded by roughly a couple of sweep thresholds.
    EXPECT_LT(max_pending, (int64_t)(kBatch * kRounds) / 4)
        << "dead tasks are not being reclaimed from the heap";

    timer_thread.stop_and_join();
}

// A far heap deadline must produce an actual bounded timeout. This observes
// ETIMEDOUT directly, so an unrelated producer wakeup cannot satisfy it.
TEST(TimerThreadTest, periodic_wakeup_rechecks_wait_loop) {
    ScopedFlag sweep_flag("brpc_timer_heap_sweep_min_size", "2");
    ScopedFlag wakeup_flag("brpc_timer_max_wakeup_interval_ms", "50");

    bthread::TimerThread timer_thread;
    TimerThreadStopGuard stop_timer(&timer_thread);
    ASSERT_EQ(0, timer_thread.start(nullptr));

    const auto anchor = timer_thread.schedule(noop_routine, nullptr,
                                              butil::seconds_from_now(3600));
    ASSERT_NE(bthread::TimerThread::INVALID_TASK_ID, anchor);
    int64_t timeout_ns = -1;
    EXPECT_TRUE(WaitUntil([&] {
        timeout_ns = timer_thread._last_timed_out_wait_ns_for_test.load(
            butil::memory_order_relaxed);
        return timeout_ns >= 0;
    }));
    EXPECT_EQ(std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::milliseconds(50)).count(), timeout_ns);
    ASSERT_EQ(0, timer_thread.unschedule(anchor));
    ASSERT_NE(bthread::TimerThread::INVALID_TASK_ID,
              timer_thread.schedule(noop_routine, nullptr, butil::seconds_from_now(0)));
    ASSERT_TRUE(WaitUntil([&] { return timer_thread._npending.load() == 0; }));
}

} // end namespace
