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

#include <errno.h>
#include <stdint.h>
#include <unistd.h>
#include <atomic>
#include <functional>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <gflags/gflags.h>
#include <gtest/gtest.h>
#include "bthread/bthread.h"
#include "bthread/task_group.h"
#include "bthread/unstable.h"
#include "butil/build_config.h"
#include "butil/memory/scope_guard.h"
#include "butil/resource_pool.h"
#include "butil/scoped_lock.h"
#include "butil/time.h"
#include "bvar/variable.h"

DECLARE_int32(event_dispatcher_num);
DECLARE_int32(task_group_runqueue_capacity);
DECLARE_string(cpu_set);

namespace bthread {
DECLARE_bool(enable_bthread_priority_queue);
DECLARE_bool(show_bthread_creation_in_vars);
DECLARE_int32(bthread_concurrency);
DECLARE_int32(bthread_concurrency_by_tag);
DECLARE_int32(bthread_current_tag);
DECLARE_int32(bthread_min_concurrency);
DECLARE_int32(bthread_parking_lot_of_each_tag);
extern TaskControl* g_task_control;
extern pthread_mutex_t g_task_control_mutex;
#if defined(UNIT_TEST)
extern decltype(&pthread_create) g_worker_pthread_create;
#endif
}

namespace {

using bthread::g_task_control;
using bthread::TaskGroup;

// Re-exec even when other tests have started workers. Neither the scheduler
// configuration nor reserved worker slots can be reset between iterations.
void run_isolated(void (*check)()) {
#ifdef GTEST_FLAG_SET
    GTEST_FLAG_SET(death_test_style, "threadsafe");
#else
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
#endif
    ASSERT_EXIT({
        alarm(20);  // Bound joins as well as the explicit waits below.
        check();
        // Google Test suppresses its normal assertion output in a death
        // test child. Forward failures to the parent's captured stderr.
        const auto* result =
            ::testing::UnitTest::GetInstance()->current_test_info()->result();
        for (int i = 0; i < result->total_part_count(); ++i) {
            const auto& part = result->GetTestPartResult(i);
            if (part.failed()) {
                std::cerr << part;
            }
        }
        _exit(result->Failed() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

template <typename Predicate>
bool wait_until(Predicate done) {
    int64_t deadline = butil::monotonic_time_ms() + 5000;
    while (!done()) {
        if (butil::monotonic_time_ms() >= deadline) {
            return false;
        }
        // Avoid adding bthread signals or switches to the observed counters.
        ::usleep(50);
    }
    return true;
}

size_t group_count() {
    size_t count = 0;
    for (const auto& n : g_task_control->_tagged_ngroup) {
        count += n.load(butil::memory_order_acquire);
    }
    return count;
}

bool set_min_concurrency(int num) {
    return !GFLAGS_NAMESPACE::SetCommandLineOption(
        "bthread_min_concurrency", std::to_string(num).c_str()).empty();
}

void init_scheduler(int ntags = 4) {
    ASSERT_EQ(nullptr, g_task_control);
    ASSERT_TRUE(set_min_concurrency(0));
    ASSERT_EQ(0, bthread_setconcurrency(4));
    FLAGS_task_group_ntags = ntags;
    // Initialize without scheduling a task. Leave tag 0 with a single
    // worker unless the test requests two tags for migration.
    ASSERT_EQ(0, bthread_add_reserved_concurrency_by_tag(1, ntags - 1));
    ASSERT_TRUE(wait_until([] { return group_count() == 5; }));
}

template <typename Fn>
void run_on_worker(Fn fn, bthread_tag_t tag = BTHREAD_TAG_DEFAULT) {
    // A worker may dequeue the task before the caller finishes signaling
    // the parking lots. Take the test's baseline after submission returns.
    std::atomic<bool> submitted{false};
    auto invoke = [&] {
        ASSERT_TRUE(wait_until([&] { return submitted.load(); }));
        fn();
    };
    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    attr.tag = tag;
    bthread_t tid;
    ASSERT_EQ(0, bthread_start_background(&tid, &attr, [](void* arg) -> void* {
        (*static_cast<decltype(invoke)*>(arg))();
        return nullptr;
    }, &invoke));
    submitted = true;
    ASSERT_EQ(0, bthread_join(tid, nullptr));
}

void* noop(void*) {
    return nullptr;
}

TEST(TaskControlTest, rejects_tag_count_changes_before_init) {
    run_isolated([] {
        for (int original : {0, 1, 2}) {
            FLAGS_task_group_ntags = original;
            bthread::TaskControl control;
            FLAGS_task_group_ntags = original == 1 ? 2 : 1;
            ASSERT_EQ(-1, control.init(2));
            EXPECT_FALSE(control._init_started);
            EXPECT_TRUE(control._workers.empty());
            EXPECT_EQ(static_cast<size_t>(original), control.tag_count());
            // Destruction must also use the original dimensions.
        }
    });
}

bool set_current_tag(bthread_tag_t tag) {
    auto result = GFLAGS_NAMESPACE::SetCommandLineOption(
        "bthread_current_tag", std::to_string(tag).c_str());
    return !result.empty();
}

TEST(TaskControlTest, invalid_tag_arguments_do_not_start_scheduler) {
    run_isolated([] {
        FLAGS_task_group_ntags = 2;
        ASSERT_EQ(nullptr, g_task_control);
        for (bthread_tag_t tag : {-2, 2}) {
            EXPECT_EQ(EINVAL, bthread_setconcurrency_by_tag(
                                  BTHREAD_MIN_CONCURRENCY, tag));
            EXPECT_EQ(EINVAL, bthread_add_reserved_concurrency_by_tag(1, tag));
            EXPECT_FALSE(set_current_tag(tag));
            ASSERT_EQ(nullptr, g_task_control);
        }
        EXPECT_EQ(EINVAL, bthread_setconcurrency_by_tag(0, 1));
        EXPECT_EQ(EINVAL, bthread_add_reserved_concurrency_by_tag(0, 1));
        EXPECT_TRUE(set_current_tag(1));
        EXPECT_EQ(nullptr, g_task_control);
    });
}

TEST(TaskControlTest, tag_apis_use_initialized_tag_count) {
    run_isolated([] {
        ASSERT_NO_FATAL_FAILURE(init_scheduler(2));
        int target = BTHREAD_MIN_CONCURRENCY;
        for (int ntags : {1, 3}) {
            SCOPED_TRACE(ntags);
            FLAGS_task_group_ntags = ntags;
            int reserved = g_task_control->reserved_concurrency(1);
            EXPECT_EQ(0, bthread_setconcurrency_by_tag(target, 1));
            EXPECT_EQ(target, bthread_getconcurrency_by_tag(1));
            EXPECT_EQ(0, bthread_add_reserved_concurrency_by_tag(1, 1));
            EXPECT_EQ(reserved + 1, g_task_control->reserved_concurrency(1));
            EXPECT_TRUE(set_current_tag(1));
            EXPECT_EQ(target, bthread::FLAGS_bthread_concurrency_by_tag);

            EXPECT_EQ(EINVAL, bthread_setconcurrency_by_tag(target, 2));
            EXPECT_EQ(EINVAL, bthread_add_reserved_concurrency_by_tag(1, 2));
            EXPECT_FALSE(set_current_tag(2));
            EXPECT_EQ(1, bthread::FLAGS_bthread_current_tag);
            ++target;
        }
    });
}

TEST(TaskControlTest, validates_cached_parking_lots_and_priority_queues) {
    run_isolated([] {
        FLAGS_task_group_ntags = 2;
        bthread::FLAGS_enable_bthread_priority_queue = true;
        FLAGS_event_dispatcher_num = 2;
        bthread::FLAGS_bthread_parking_lot_of_each_tag = BTHREAD_MIN_PARKINGLOT;
        bthread::TaskControl control;
        EXPECT_TRUE(control._ed_priority_queues.empty());
        for (int count : {0, BTHREAD_MIN_PARKINGLOT - 1,
                          BTHREAD_MAX_PARKINGLOT + 1}) {
            bthread::FLAGS_bthread_parking_lot_of_each_tag = count;
            EXPECT_FALSE(bthread::TaskControl::validate_startup_config(2));
            EXPECT_EQ(-1, control.init(2));
        }
        bthread::FLAGS_bthread_parking_lot_of_each_tag = BTHREAD_MAX_PARKINGLOT;
        EXPECT_TRUE(bthread::TaskControl::validate_startup_config(2));
        EXPECT_EQ(-1, control.init(2));
        bthread::FLAGS_bthread_parking_lot_of_each_tag = BTHREAD_MIN_PARKINGLOT;
        for (int count : {-1, 0, 1, 3}) {
            FLAGS_event_dispatcher_num = count;
            EXPECT_EQ(count > 0, bthread::TaskControl::validate_startup_config(2));
            EXPECT_EQ(-1, control.init(2));
        }
        FLAGS_event_dispatcher_num = 2;
        bthread::FLAGS_enable_bthread_priority_queue = false;
        EXPECT_EQ(-1, control.init(2));
        EXPECT_TRUE(control._ed_priority_queues.empty());
        bthread::FLAGS_enable_bthread_priority_queue = true;
        ASSERT_EQ(0, control.init(2));
        ASSERT_EQ(4u, control._ed_priority_queues.size());
        EXPECT_EQ(static_cast<size_t>(BTHREAD_MAX_CONCURRENCY),
                  control.ed_priority_queue(1, 1).capacity());
    });
}

TEST(TaskControlTest, disabled_priority_queues_ignore_dispatcher_count) {
    run_isolated([] {
        FLAGS_task_group_ntags = 1;
        FLAGS_event_dispatcher_num = -1;
        bthread::FLAGS_enable_bthread_priority_queue = false;
        bthread::TaskControl control;
        ASSERT_EQ(0, control.init(1));
        EXPECT_TRUE(control._ed_priority_queues.empty());
    });
}

TEST(TaskControlTest, cpu_set_parse_is_transactional) {
    run_isolated([] {
        FLAGS_task_group_ntags = 2;
        bthread::TaskControl control;
        ASSERT_EQ(0, control.parse_cpuset("0"));
        auto original = control._tag_cpus;
        ASSERT_EQ(-1, control.parse_cpuset("4294967295:0"));
        ASSERT_EQ(-1, control.parse_cpuset("4294967295"));
        ASSERT_EQ(-1, control.parse_cpuset("0:0;1:4294967294-4294967295"));
        EXPECT_EQ(original, control._tag_cpus);
        ASSERT_EQ(0, control.parse_cpuset("1:0"));
        EXPECT_TRUE(control._tag_cpus[0].empty());
        EXPECT_EQ(std::vector<unsigned>{0}, control._tag_cpus[1]);
    });
}

TEST(TaskControlTest, invalid_cpu_set_allows_init_retry) {
    run_isolated([] {
        FLAGS_task_group_ntags = 2;
        bthread::TaskControl control;
        FLAGS_cpu_set = "0:0;bad";
        ASSERT_EQ(-1, control.init(2));
        EXPECT_FALSE(control._init_started);
        EXPECT_TRUE(control._tag_cpus[0].empty());
        FLAGS_cpu_set.clear();
        ASSERT_EQ(0, control.init(2));
        EXPECT_TRUE(control._tag_cpus[0].empty());
        EXPECT_TRUE(control._tag_cpus[1].empty());
    });
}

TEST(TaskControlTest, caches_runqueue_capacity_across_runtime_growth) {
    run_isolated([] {
        FLAGS_task_group_ntags = 1;
        FLAGS_task_group_runqueue_capacity = 4;
        bthread::TaskControl control;
        FLAGS_task_group_runqueue_capacity = 3;
        ASSERT_EQ(-1, control.init(1));
        EXPECT_FALSE(control._init_started);
        FLAGS_task_group_runqueue_capacity = 8;
        ASSERT_EQ(0, control.init(1));
        FLAGS_task_group_runqueue_capacity = 3;
        ASSERT_EQ(1, control.add_workers(1, 0, false));
        ASSERT_TRUE(wait_until([&] {
            return control.tag_ngroup(0).load() == 2;
        }));
        for (size_t i = 0; i < 2; ++i) {
            auto* group = control.tag_group(0)[i];
            ASSERT_NE(nullptr, group);
            EXPECT_EQ(8u, group->_rq.capacity());
            EXPECT_EQ(4u, group->_remote_rq.capacity());
        }
    });
}

TEST(TaskControlTest, task_group_init_failure_aborts_by_default) {
#ifdef GTEST_FLAG_SET
    GTEST_FLAG_SET(death_test_style, "threadsafe");
#else
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
#endif
    ASSERT_EXIT({
        bthread::TaskControl control;
        TaskGroup group(&control);
        group.init(3);
    }, ::testing::KilledBySignal(SIGABRT), "");
}

TEST(TaskControlTest, remote_submission_validates_tags) {
    run_isolated([] {
        ASSERT_NO_FATAL_FAILURE(init_scheduler(2));
        for (bthread_attr_t base : {BTHREAD_ATTR_NORMAL,
                                    BTHREAD_ATTR_NORMAL | BTHREAD_NOSIGNAL}) {
            for (bthread_tag_t bad : {-2, 2, 99}) {
                bthread_attr_t attr = base;
                attr.tag = bad;
                bthread_t tid = 0;
                EXPECT_EQ(EINVAL, bthread_start_background(&tid, &attr, noop, nullptr));
                EXPECT_EQ(EINVAL, bthread_start_urgent(&tid, &attr, noop, nullptr));
            }
        }
        bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
        attr.tag = BTHREAD_TAG_INVALID;
        bthread_t tid = 0;
        ASSERT_EQ(0, bthread_start_background(&tid, &attr, noop, nullptr));
        EXPECT_EQ(0, bthread_join(tid, nullptr));
    });
}

#if defined(UNIT_TEST)
// Only the creating thread touches these in each isolated process.
std::vector<pthread_t> created_workers;
int fail_create_at = 0;
int concurrency_at_failure = 0;
std::function<void()> before_create_failure;

int record_worker_create(pthread_t* tid, const pthread_attr_t* attr,
                         void* (*fn)(void*), void* arg) noexcept {
    static int attempts = 0;
    if (++attempts == fail_create_at) {
        concurrency_at_failure = bthread_getconcurrency();
        if (before_create_failure) {
            before_create_failure();
        }
        return EAGAIN;
    }
    int rc = pthread_create(tid, attr, fn, arg);
    if (rc == 0) {
        created_workers.push_back(*tid);
    }
    return rc;
}

TEST(TaskControlTest, pthread_create_failure_during_init) {
    run_isolated([] {
        FLAGS_task_group_ntags = 2;
        bthread::g_worker_pthread_create = record_worker_create;
        fail_create_at = 3;
        bthread::TaskControl control;
        ASSERT_EQ(-1, control.init(5));
        ASSERT_EQ(2u, created_workers.size());
        EXPECT_EQ(created_workers, control._workers);
        EXPECT_EQ(2, control.normal_concurrency());
        EXPECT_EQ(1, control.normal_concurrency(0));
        EXPECT_EQ(1, control.normal_concurrency(1));
        EXPECT_EQ(0, control.reserved_concurrency());
    });
}

void check_init_rollback(bool explicit_stop) {
    FLAGS_task_group_ntags = 2;
    bthread::g_worker_pthread_create = record_worker_create;
    fail_create_at = 3;
    auto control = std::make_unique<bthread::TaskControl>();
    std::vector<bthread_t> main_tids;
    before_create_failure = [&] {
        ASSERT_TRUE(wait_until([&] {
            return control->tag_ngroup(0).load() == 1 &&
                   control->tag_ngroup(1).load() == 1;
        }));
        for (int tag : {0, 1}) {
            auto tid = control->tag_group(tag)[0]->main_tid();
            ASSERT_NE(nullptr, TaskGroup::address_meta(tid)->stack);
            main_tids.push_back(tid);
        }
    };
    ASSERT_EQ(-1, control->init(5));
    before_create_failure = nullptr;
    ASSERT_EQ(2u, main_tids.size());
    if (explicit_stop) {
        control->stop_and_join();
        EXPECT_TRUE(control->_workers.empty());
        for (int tag : {0, 1}) {
            EXPECT_EQ(0u, control->tag_ngroup(tag).load());
            EXPECT_EQ(nullptr, control->tag_group(tag)[0]);
        }
    } else {
        control.reset();
    }

    // Main tasks keep their version. Check both stack release and reuse of
    // the two slots returned to this thread's resource pool.
    for (auto tid : main_tids) {
        EXPECT_EQ(nullptr, TaskGroup::address_meta(tid)->stack);
    }
    butil::ResourceId<bthread::TaskMeta> slots[2];
    for (auto& slot : slots) {
        ASSERT_NE(nullptr, butil::get_resource(&slot));
    }
    for (auto tid : main_tids) {
        auto slot = bthread::get_slot(tid);
        EXPECT_TRUE(slot == slots[0] || slot == slots[1]);
    }
    for (auto slot : slots) {
        EXPECT_EQ(0, butil::return_resource(slot));
    }
}

TEST(TaskControlTest, failed_init_reclaims_groups_on_stop_then_destruction) {
    run_isolated([] { check_init_rollback(true); });
}

TEST(TaskControlTest, failed_init_reclaims_groups_on_destruction) {
    run_isolated([] { check_init_rollback(false); });
}

TEST(TaskControlTest, first_pthread_create_failure_blocks_reinitialization) {
    run_isolated([] {
        FLAGS_task_group_ntags = 2;
        bthread::g_worker_pthread_create = record_worker_create;
        fail_create_at = 1;
        bthread::TaskControl control;
        ASSERT_EQ(-1, control.init(4));
        EXPECT_TRUE(control._workers.empty());
        EXPECT_EQ(0, control.normal_concurrency());
        EXPECT_TRUE(control._init_started);
        ASSERT_EQ(-1, control.init(4));
        EXPECT_TRUE(control._workers.empty());
        EXPECT_EQ(2u, control._tagged_nworkers.size());
        EXPECT_FALSE(control._init.load());
    });
}

TEST(TaskControlTest, pthread_create_failure_during_growth) {
    run_isolated([] {
        FLAGS_task_group_ntags = 2;
        bthread::g_worker_pthread_create = record_worker_create;
        bthread::TaskControl control;
        ASSERT_EQ(0, control.init(4));
        fail_create_at = 6;
        ASSERT_EQ(1, control.add_reserved_workers(3, 1));
        ASSERT_EQ(5u, created_workers.size());
        EXPECT_EQ(created_workers, control._workers);
        EXPECT_EQ(4, control.normal_concurrency());
        EXPECT_EQ(2, control.normal_concurrency(1));
        EXPECT_EQ(1, control.reserved_concurrency());
        EXPECT_EQ(1, control.reserved_concurrency(1));
        ASSERT_EQ(1, control.add_reserved_workers(1, 1));
        EXPECT_EQ(2, control.reserved_concurrency(1));
        EXPECT_EQ(created_workers, control._workers);
    });
}

TEST(TaskControlTest, retry_partial_lazy_growth_by_tag) {
    run_isolated([] {
        FLAGS_task_group_ntags = 1;
        ASSERT_EQ(0, bthread_setconcurrency(6));
        ASSERT_TRUE(set_min_concurrency(4));
        ASSERT_EQ(0, bthread_setconcurrency_by_tag(4, 0));

        // Three workers start before the failure. Two fit the existing limit.
        bthread::g_worker_pthread_create = record_worker_create;
        fail_create_at = 4;
        ASSERT_EQ(EPERM, bthread_setconcurrency_by_tag(9, 0));
        EXPECT_EQ(7, g_task_control->normal_concurrency());
        EXPECT_EQ(7, bthread_getconcurrency());
        EXPECT_EQ(7, g_task_control->lazy_concurrency_limit());

        ASSERT_EQ(0, bthread_setconcurrency_by_tag(9, 0));
        EXPECT_EQ(9, g_task_control->normal_concurrency());
        EXPECT_EQ(9, bthread_getconcurrency());
        EXPECT_EQ(9, g_task_control->lazy_concurrency_limit());
    });
}

TEST(TaskControlTest, retry_disabling_lazy_growth) {
    run_isolated([] {
        ASSERT_NO_FATAL_FAILURE(init_scheduler(2));
        ASSERT_TRUE(set_min_concurrency(4));
        ASSERT_EQ(0, bthread_setconcurrency(7));
        bthread::g_worker_pthread_create = record_worker_create;
        // Stop at the failure on tag 1, even though tag 0 still has room.
        fail_create_at = 2;
        ASSERT_FALSE(set_min_concurrency(0));
        EXPECT_EQ(4, bthread::FLAGS_bthread_min_concurrency);
        EXPECT_EQ(5, g_task_control->normal_concurrency());
        EXPECT_EQ(7, bthread_getconcurrency());
        EXPECT_EQ(7, g_task_control->lazy_concurrency_limit());

        ASSERT_TRUE(set_min_concurrency(0));
        EXPECT_EQ(7, g_task_control->normal_concurrency());
        EXPECT_EQ(0, g_task_control->lazy_concurrency_limit());
    });
}

TEST(TaskControlTest, getconcurrency_after_worker_creation_failure) {
    run_isolated([] {
        bthread::g_worker_pthread_create = record_worker_create;
        fail_create_at = 1;
        ASSERT_EQ(ENOMEM, bthread_setconcurrency_by_tag(4, 0));
        bthread::FLAGS_bthread_concurrency = 4;
        EXPECT_EQ(4, bthread_getconcurrency());
    });
    // TaskTracer installs a process-global signal handler before starting
    // workers, so run the post-init partial growth check in a fresh process.
    run_isolated([] {
        bthread::g_worker_pthread_create = record_worker_create;
        bthread::FLAGS_bthread_concurrency = 4;
        ASSERT_EQ(0, bthread_setconcurrency_by_tag(4, 0));
        fail_create_at = 6;  // Only the first of three new workers starts.
        ASSERT_EQ(EPERM, bthread_setconcurrency(7));
        EXPECT_EQ(4, concurrency_at_failure);
        EXPECT_EQ(5, bthread_getconcurrency());
        EXPECT_EQ(5, g_task_control->normal_concurrency());
    });
}
#endif

TEST(TaskControlTest, pending_time_survives_until_workers_exit) {
    run_isolated([] {
        FLAGS_task_group_ntags = 1;
        bthread::FLAGS_show_bthread_creation_in_vars = true;
        auto creation_count = [] {
            return bvar::Variable::describe_exposed("bthread_creation_count");
        };
        {
            bthread::TaskControl control;
            ASSERT_EQ(0, control.init(1));
            auto run = [](void*) -> void* {
                auto* group = bthread::tls_task_group();
                // Read the original sample while the destructor is joining us.
                EXPECT_TRUE(wait_until([&] {
                    return group->_pl->get_state().stopped();
                }));
                EXPECT_EQ(1, group->control()->exposed_pending_time().count());
                return nullptr;
            };
            bthread_t tid;
            ASSERT_EQ(0, control.choose_one_group(0)->start_background<true>(
                             &tid, &BTHREAD_ATTR_PTHREAD, run, nullptr));
            ASSERT_TRUE(wait_until([&] { return creation_count() == "1"; }));
        }
        EXPECT_EQ("", creation_count());
    });
}

TEST(TaskControlTest, counters_cross_int32_max) {
    run_isolated([] {
        ASSERT_NO_FATAL_FAILURE(init_scheduler());
        run_on_worker([] {
            // Seed the counters on their owning worker with remote writers
            // excluded. Test builds use -fno-access-control.
            auto* group = bthread::tls_task_group();
            BAIDU_SCOPED_LOCK(group->_remote_rq._mutex);
            auto order = butil::memory_order_relaxed;
            int64_t local = group->_nsignaled.load(order);
            int64_t remote = group->_remote_nsignaled.load(order);
            int64_t switches = group->_nswitch.load(order);
            BRPC_SCOPE_EXIT {
                group->_nsignaled.store(local, order);
                group->_remote_nsignaled.store(remote, order);
                group->_nswitch.store(switches, order);
            };
            int64_t other_signals =
                g_task_control->get_cumulated_signal_count() - local - remote;
            int64_t other_switches =
                g_task_control->get_cumulated_switch_count() - switches;

            // Both operands fit in int32_t, but their sum does not.
            int64_t limit = INT32_MAX;
            group->_nsignaled.store(limit - 1, order);
            group->_remote_nsignaled.store(2, order);
            EXPECT_EQ(other_signals + limit + 1,
                      g_task_control->get_cumulated_signal_count());

            group->add_to_counter(group->_nsignaled, 2);
            group->add_to_counter(group->_remote_nsignaled, limit);
            EXPECT_EQ(other_signals + 2 * limit + 3,
                      g_task_control->get_cumulated_signal_count());
            for (int64_t boundary : {limit, int64_t{UINT32_MAX}}) {
                group->_nswitch.store(boundary, order);
                group->add_to_counter(group->_nswitch, 1);
                EXPECT_EQ(other_switches + boundary + 1,
                          g_task_control->get_cumulated_switch_count());
            }
        });
    });
}

void check_nosignal_batch(bthread_tag_t tag, int64_t limit, bool flush) {
    bool remote = tag != bthread_self_tag();
    SCOPED_TRACE(::testing::Message() << "remote=" << remote
                                     << " limit=" << limit << " flush=" << flush);
    auto* group = g_task_control->choose_one_group(tag);
    auto& pending = remote ? group->_remote_num_nosignal : group->_num_nosignal;
    auto& signals = remote ? group->_remote_nsignaled : group->_nsignaled;
    int64_t before = signals.load(butil::memory_order_relaxed);
    // A truncated hint could skip the wakeup despite correct statistics.
    // The sole worker's parking lot advances even when it isn't waiting.
    int state = group->_pl->get_state().val;
    {
        BAIDU_SCOPED_LOCK(group->_remote_rq._mutex);
        ASSERT_EQ(0, pending);
        pending = limit;
    }
    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    attr.tag = tag;
    if (flush) {
        attr.flags |= BTHREAD_NOSIGNAL;
    }
    bthread_t tid;
    ASSERT_EQ(0, bthread_start_background(&tid, &attr, noop, nullptr));
    if (flush) {
        {
            BAIDU_SCOPED_LOCK(group->_remote_rq._mutex);
            EXPECT_EQ(limit + 1, pending);
        }
        EXPECT_EQ(before, signals.load(butil::memory_order_relaxed));
        EXPECT_EQ(state, group->_pl->get_state().val);
        bthread_flush();
    }
    {
        BAIDU_SCOPED_LOCK(group->_remote_rq._mutex);
        EXPECT_EQ(0, pending);
    }
    EXPECT_EQ(before + limit + 1, signals.load(butil::memory_order_relaxed));
    EXPECT_GT(group->_pl->get_state().val, state);
    EXPECT_EQ(0, bthread_join(tid, nullptr));
}

TEST(TaskControlTest, nosignal_batches_cross_int32_max) {
    run_isolated([] {
        ASSERT_NO_FATAL_FAILURE(init_scheduler());
        run_on_worker([] {
            for (bthread_tag_t tag : {0, 1}) {
                for (int64_t limit : {int64_t{INT32_MAX}, int64_t{UINT32_MAX}}) {
                    check_nosignal_batch(tag, limit, false);
                    check_nosignal_batch(tag, limit, true);
                }
            }
        });
    });
}

TEST(TaskControlTest, sample_counters_during_scheduling) {
    run_isolated([] {
        ASSERT_NO_FATAL_FAILURE(init_scheduler());
        constexpr int kRounds = 100;
        struct Gate {
            std::atomic<bool> paused{false};
            std::atomic<bool> resume{false};
        } gate;
        auto run = [](void* arg) -> void* {
            auto* gate = static_cast<Gate*>(arg);
            for (int i = 0; i < kRounds; ++i) {
                bthread_yield();
                EXPECT_EQ(0, bthread_usleep(50));
                if (i + 1 == kRounds / 2) {
                    gate->paused = true;
                    EXPECT_TRUE(wait_until([&] { return gate->resume.load(); }));
                }
            }
            return nullptr;
        };
        int64_t initial_signals = g_task_control->get_cumulated_signal_count();
        int64_t initial_switches = g_task_control->get_cumulated_switch_count();
        bthread_t tid;
        ASSERT_EQ(0, bthread_start_background(&tid, nullptr, run, &gate));

        int64_t signals = 0;
        int64_t switches = 0;
        auto sample = [&] {
            int64_t s =
                g_task_control->get_cumulated_signal_count() - initial_signals;
            int64_t n =
                g_task_control->get_cumulated_switch_count() - initial_switches;
            EXPECT_GE(s, signals);
            EXPECT_GE(n, switches);
            signals = s;
            switches = n;
        };
        EXPECT_TRUE(wait_until([&] {
            bool paused = gate.paused.load();
            sample();
            return paused;
        }));
        // One initial dispatch. Yield and timer wake each signal once
        // and switch to the main task and back on this single worker.
        EXPECT_EQ(1 + kRounds, signals);
        EXPECT_EQ(1 + 2 * kRounds, switches);
        gate.resume = true;
        EXPECT_TRUE(wait_until([&] {
            sample();
            return !TaskGroup::exists(tid);
        }));
        ASSERT_EQ(0, bthread_join(tid, nullptr));
        // join observes the version bump before the final switch to main.
        EXPECT_TRUE(wait_until([&] {
            sample();
            return switches >= 2 + 4 * kRounds;
        }));
        EXPECT_EQ(1 + 2 * kRounds, signals);
        EXPECT_EQ(2 + 4 * kRounds, switches);
    });
}

std::string queue_sizes(bthread::TaskControl* control) {
    std::ostringstream os;
    control->print_rq_sizes(os);
    return os.str();
}

std::string group_status() {
    return bvar::Variable::describe_exposed("bthread_group_status");
}

TEST(TaskControlTest, group_status_during_worker_growth) {
    run_isolated([] {
        ASSERT_NO_FATAL_FAILURE(init_scheduler());
        constexpr bthread_tag_t kGrowthTag = 1;
        constexpr int kBatch = 2;
        size_t initial = group_count();
        size_t middle = initial + kBatch;
        size_t target = middle + kBatch;
        std::string expected;
        for (size_t i = 0; i < target; ++i) {
            expected += "0 ";
        }

        std::atomic<int> rc{0};
        std::atomic<bool> resume{false};
        std::atomic<bool> stop{false};
        std::thread grow([&] {
            rc = bthread_add_reserved_concurrency_by_tag(kBatch, kGrowthTag);
            if (rc != 0) {
                return;
            }
            if (!wait_until([&] { return resume || stop; })) {
                rc = ETIMEDOUT;
                return;
            }
            if (!stop) {
                rc = bthread_add_reserved_concurrency_by_tag(kBatch, kGrowthTag);
            }
        });
        BRPC_SCOPE_EXIT {
            stop = true;
            grow.join();
            EXPECT_EQ(0, rc.load());
        };

        // Registration is asynchronous. Each snapshot must fit between
        // the group counts observed immediately before and after it.
        auto check = [&](size_t before, const std::string& snapshot) {
            EXPECT_GE(snapshot.size(), 2 * before);
            EXPECT_LE(snapshot.size(), 2 * group_count());
            EXPECT_EQ(0u, snapshot.size() % 2);
            EXPECT_EQ(expected.substr(0, snapshot.size()), snapshot);
        };
        for (size_t goal : {middle, target}) {
            ASSERT_TRUE(wait_until([&] {
                if (rc != 0) {
                    return true;
                }
                size_t before = group_count();
                check(before, queue_sizes(g_task_control));
                before = group_count();
                check(before, group_status());
                return group_count() == goal;
            })) << "registered=" << group_count() << " expected=" << goal;
            ASSERT_EQ(0, rc.load());
            EXPECT_EQ(expected.substr(0, 2 * goal), queue_sizes(g_task_control));
            EXPECT_EQ(expected.substr(0, 2 * goal), group_status());
            resume = true;
        }
    });
}

TEST(TaskControlTest, group_status_beyond_inline_capacity) {
    run_isolated([] {
        // Register queue-only groups without starting a pthread per slot.
        // Keep them alive until the control has stopped its samplers.
        FLAGS_task_group_ntags = 1;
        std::vector<std::unique_ptr<TaskGroup>> groups;
        bthread::TaskControl control;
        control.tag_ngroup(0).store(0, butil::memory_order_relaxed);
        std::string expected;
        for (size_t i = 0; i < 129; ++i) {
            groups.emplace_back(new TaskGroup(&control));
            auto* group = groups.back().get();
            ASSERT_EQ(0, group->_rq.init(16));
            size_t length = i % 13;
            for (size_t j = 0; j < length; ++j) {
                ASSERT_TRUE(group->_rq.push(j + 1));
            }
            expected += std::to_string(length) + " ";
            ASSERT_EQ(0, control._add_group(group, 0));
        }
        control._init.store(true, butil::memory_order_release);
        ASSERT_EQ(0, control._status.expose("bthread_group_status"));
        EXPECT_EQ(expected, queue_sizes(&control));
        EXPECT_EQ(expected, group_status());
    });
}

TEST(TaskControlTest, group_status_with_nonempty_local_queue) {
    run_isolated([] {
        ASSERT_NO_FATAL_FAILURE(init_scheduler());
        run_on_worker([] {
            // Tag 1's only worker is executing this task, so no one can
            // drain the local queue until after both snapshots.
            bthread_attr_t attr = BTHREAD_ATTR_NORMAL | BTHREAD_NOSIGNAL;
            bthread_t children[12];
            for (auto& tid : children) {
                ASSERT_EQ(0, bthread_start_background(&tid, &attr, noop, nullptr));
            }
            EXPECT_EQ("0 12 0 0 0 ", queue_sizes(g_task_control));
            EXPECT_EQ("0 12 0 0 0 ", group_status());
            bthread_flush();
            for (auto tid : children) {
                EXPECT_EQ(0, bthread_join(tid, nullptr));
            }
        }, 1);
    });
}

void check_span_migration(bool urgent) {
    ASSERT_NO_FATAL_FAILURE(init_scheduler(2));
    // The span hook takes no argument. Each child process installs it once.
    struct Migration {
        std::atomic<bool> entered{false};
        std::atomic<bool> release{false};
        bthread_t blocker = 0;
        TaskGroup* from = nullptr;
        TaskGroup* to = nullptr;
        int64_t old_count = 0;
        int64_t new_count = 0;
    };
    static Migration migration;
    auto create = bthread::g_create_bthread_span;
    auto destroy = bthread::g_rpcz_parent_span_dtor;
    auto end = bthread::g_end_bthread_span;
    BRPC_SCOPE_EXIT { bthread_set_span_funcs(create, destroy, end); };

    auto migrate = []() -> void* {
        migration.from = bthread::tls_task_group();
        // Run a blocking task immediately on this worker. The other worker
        // of the same tag must steal the parent to resume this callback.
        auto block = [](void*) -> void* {
            migration.entered = true;
            EXPECT_TRUE(wait_until([] { return migration.release.load(); }));
            return nullptr;
        };
        int rc = bthread_start_urgent(
            &migration.blocker, &BTHREAD_ATTR_PTHREAD, block, nullptr);
        EXPECT_EQ(0, rc);
        if (rc != 0) {
            return nullptr;
        }
        // The parent may be stolen before its requeue increments _nsignaled.
        EXPECT_TRUE(wait_until([] { return migration.entered.load(); }));
        migration.to = bthread::tls_task_group();
        EXPECT_NE(migration.from, migration.to);
        EXPECT_EQ(migration.from->tag(), migration.to->tag());
        migration.old_count =
            migration.from->_nsignaled.load(butil::memory_order_relaxed);
        migration.new_count =
            migration.to->_nsignaled.load(butil::memory_order_relaxed);
        return nullptr;
    };
    ASSERT_EQ(0, bthread_set_span_funcs(migrate, [](void*) {}, [] {}));
    bthread_t child = 0;
    run_on_worker([&] {
        auto start = urgent ? bthread_start_urgent : bthread_start_background;
        bthread_attr_t attr = BTHREAD_ATTR_NORMAL | BTHREAD_INHERIT_SPAN;
        ASSERT_EQ(0, start(&child, &attr, noop, nullptr));
        ASSERT_NE(nullptr, migration.to);
        EXPECT_EQ(migration.to, bthread::tls_task_group());
        EXPECT_EQ(migration.old_count,
                  migration.from->_nsignaled.load(butil::memory_order_relaxed));
        EXPECT_EQ(migration.new_count + 1,
                  migration.to->_nsignaled.load(butil::memory_order_relaxed));
    });
    migration.release = true;
    if (child) {
        EXPECT_EQ(0, bthread_join(child, nullptr));
    }
    if (migration.blocker) {
        EXPECT_EQ(0, bthread_join(migration.blocker, nullptr));
    }
}

TEST(TaskControlTest, background_span_migration) {
    run_isolated([] { check_span_migration(false); });
}

TEST(TaskControlTest, foreground_span_migration) {
    run_isolated([] { check_span_migration(true); });
}

TEST(TaskControlTest, sleep_interruption_preserves_tag) {
    run_isolated([] {
        ASSERT_NO_FATAL_FAILURE(init_scheduler());
        auto sleep = [](void*) -> void* {
            int rc = bthread_usleep(60 * 1000 * 1000);
            int error = errno;
            EXPECT_EQ(-1, rc);
            EXPECT_EQ(EINTR, error);
            EXPECT_EQ(BTHREAD_TAG_DEFAULT, bthread_self_tag());
            return nullptr;
        };
        bthread_t sleeper;
        ASSERT_EQ(0, bthread_start_background(&sleeper, nullptr, sleep, nullptr));
        auto* meta = TaskGroup::address_meta(sleeper);
        ASSERT_TRUE(wait_until([&] {
            BAIDU_SCOPED_LOCK(meta->version_lock);
            return meta->current_sleep != 0;
        }));
        run_on_worker([&] {
            EXPECT_EQ(1, bthread_self_tag());
            EXPECT_EQ(0, bthread_interrupt(sleeper));
        }, 1);
        ASSERT_EQ(0, bthread_join(sleeper, nullptr));
    });
}

void init_with_full_tag(int ntags) {
    FLAGS_task_group_ntags = ntags;
    bthread::FLAGS_bthread_concurrency = BTHREAD_MAX_CONCURRENCY + 4;
    ASSERT_TRUE(set_min_concurrency(4));
    ASSERT_EQ(0, bthread_setconcurrency_by_tag(4, 0));

    // Simulate a full tag without starting BTHREAD_MAX_CONCURRENCY pthreads.
    BAIDU_SCOPED_LOCK(bthread::g_task_control_mutex);
    auto* c = g_task_control;
    const int delta = BTHREAD_MAX_CONCURRENCY - c->normal_concurrency(0);
    const auto order = butil::memory_order_relaxed;
    c->_tagged_normal_concurrency[0].fetch_add(delta, order);
    c->_normal_concurrency.fetch_add(delta, order);
}

TEST(TaskControlTest, disabling_lazy_growth_skips_full_tags) {
    run_isolated([] {
        ASSERT_NO_FATAL_FAILURE(init_with_full_tag(2));
        ASSERT_TRUE(set_min_concurrency(0));
        EXPECT_EQ(BTHREAD_MAX_CONCURRENCY, bthread_getconcurrency_by_tag(0));
        EXPECT_EQ(4, bthread_getconcurrency_by_tag(1));
        EXPECT_EQ(0, g_task_control->lazy_concurrency_limit());
    });
}

TEST(TaskControlTest, disabling_lazy_growth_when_all_tags_full) {
    run_isolated([] {
        ASSERT_NO_FATAL_FAILURE(init_with_full_tag(1));
        ASSERT_FALSE(set_min_concurrency(0));
        EXPECT_EQ(4, bthread::FLAGS_bthread_min_concurrency);
        EXPECT_EQ(BTHREAD_MAX_CONCURRENCY, bthread_getconcurrency_by_tag(0));
        EXPECT_EQ(BTHREAD_MAX_CONCURRENCY + 4,
                  g_task_control->lazy_concurrency_limit());
    });
}

#if defined(LIBC_GLIBC)
TEST(TaskControlTest, signal_task_rechecks_lazy_limit_under_lock) {
    run_isolated([] {
        ASSERT_NO_FATAL_FAILURE(init_scheduler());
        ASSERT_TRUE(set_min_concurrency(4));
        // Occupy tag 0's only worker so the signal cannot wake an idle one.
        run_on_worker([] {
            const int normal = g_task_control->normal_concurrency();
            ASSERT_EQ(0, bthread_setconcurrency(normal + 1));
            auto& mutex = bthread::g_task_control_mutex;
            std::unique_lock<pthread_mutex_t> lock(mutex);
            std::thread signaler([] { g_task_control->signal_task(1, 0); });
            // A contended glibc normal mutex has a lock word of 2. The
            // signaler has passed the unlocked check against the old limit.
            EXPECT_TRUE(wait_until([&] {
                return __atomic_load_n(&mutex.__data.__lock,
                                       __ATOMIC_RELAXED) == 2;
            }));
            bthread::FLAGS_bthread_concurrency = normal;
            g_task_control->set_lazy_concurrency_limit(normal);
            lock.unlock();
            signaler.join();
            EXPECT_EQ(normal, g_task_control->normal_concurrency());
        });
    });
}
#endif

TEST(TaskControlTest, signal_task_during_lazy_concurrency_changes) {
    run_isolated([] {
        ASSERT_NO_FATAL_FAILURE(init_scheduler());
        std::atomic<bool> stop{false};
        std::vector<std::thread> signalers;
        for (int tag : {0, 1}) {
            signalers.emplace_back([&, tag] {
                while (!stop.load()) {
                    g_task_control->signal_task(2, tag);
                }
            });
        }
        BRPC_SCOPE_EXIT {
            stop = true;
            for (auto& thread : signalers) {
                thread.join();
            }
        };

        // Both tags compete for the same last slot on each iteration.
        for (int limit = 5; limit <= 12; ++limit) {
            ASSERT_TRUE(set_min_concurrency(4));
            ASSERT_EQ(0, bthread_setconcurrency(limit));
            ASSERT_TRUE(wait_until([&] {
                return g_task_control->normal_concurrency() >= limit;
            }));
            ASSERT_TRUE(set_min_concurrency(0));
            ASSERT_EQ(limit, g_task_control->normal_concurrency());
        }
    });
}

TEST(TaskControlTest, getconcurrency_during_startup) {
    run_isolated([] {
        ASSERT_EQ(0, bthread_setconcurrency(4));
        // Direct assignments bypass the flag validators.
        bthread::FLAGS_bthread_min_concurrency = 5;
        ASSERT_EQ(ENOMEM, bthread_setconcurrency_by_tag(5, 0));
        ASSERT_EQ(nullptr, g_task_control);
        bthread::FLAGS_bthread_concurrency = 6;
        ASSERT_EQ(6, bthread_getconcurrency());
        ASSERT_EQ(0, bthread_set_tagged_worker_startfn([](bthread_tag_t) {
            EXPECT_EQ(6, bthread_getconcurrency());
        }));
        ASSERT_EQ(0, bthread_setconcurrency_by_tag(5, 0));
        EXPECT_EQ(6, bthread_getconcurrency());
    });
}

TEST(TaskControlTest, getconcurrency_during_concurrency_changes) {
    run_isolated([] {
        ASSERT_NO_FATAL_FAILURE(init_scheduler(2));
        std::atomic<bool> stop{false};
        std::atomic<int> observed{0};
        std::thread reader([&] {
            while (!stop.load()) {
                int limit = bthread_getconcurrency();
                // Exclude intermediate counts during worker creation.
                ASSERT_TRUE(limit == 4 || limit == 8 ||
                            limit == 12 || limit == 16) << limit;
                observed = limit;
            }
        });
        BRPC_SCOPE_EXIT {
            stop = true;
            reader.join();
        };

        auto saw_limit = [&](int limit) {
            return wait_until([&] { return observed == limit; });
        };
        ASSERT_TRUE(saw_limit(4));
        ASSERT_EQ(0, bthread_setconcurrency(8));
        ASSERT_TRUE(saw_limit(8));
        ASSERT_TRUE(set_min_concurrency(4));
        ASSERT_EQ(0, bthread_setconcurrency(16));
        ASSERT_TRUE(saw_limit(16));
        ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
                         "bthread_concurrency", "12").empty());
        ASSERT_TRUE(saw_limit(12));
        ASSERT_TRUE(set_min_concurrency(0));
        ASSERT_EQ(0, bthread_setconcurrency_by_tag(10, 0));
        ASSERT_TRUE(saw_limit(16));
    });
}

TEST(TaskControlTest, getconcurrency_after_stale_flag_write) {
    run_isolated([] {
        ASSERT_NO_FATAL_FAILURE(init_scheduler(1));
        ASSERT_TRUE(set_min_concurrency(4));
        ASSERT_EQ(0, bthread_setconcurrency(8));

        // Simulate gflags restoring an older value without running the validator.
        bthread::FLAGS_bthread_concurrency = 4;
        ASSERT_EQ(0, bthread_setconcurrency_by_tag(5, 0));
        EXPECT_EQ(8, bthread_getconcurrency());

        bthread::FLAGS_bthread_concurrency = 4;
        EXPECT_TRUE(set_min_concurrency(6));
        ASSERT_TRUE(set_min_concurrency(0));
        EXPECT_EQ(8, g_task_control->normal_concurrency());
        EXPECT_EQ(EPERM, bthread_setconcurrency(7));
        EXPECT_EQ(8, bthread_getconcurrency());
    });
}

}  // namespace
