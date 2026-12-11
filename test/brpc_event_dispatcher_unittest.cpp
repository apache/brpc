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

// brpc - A framework to host and access services throughout Baidu.

// Date: Sun Jul 13 15:04:18 CST 2014

#include <atomic>
#include <cstdlib>
#include <functional>
#include <memory>
#include <utility>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <gtest/gtest.h>
#include <gflags/gflags.h>
#include "gperftools_helper.h"
#include "butil/time.h"
#include "butil/macros.h"
#include "butil/processor.h"
#include "butil/fd_guard.h"
#include "butil/fd_utility.h"
#include "butil/memory/scope_guard.h"
#include "bthread/bthread.h"
#include "bthread/task_control.h"
#include "brpc/channel.h"
#include "brpc/controller.h"
#include "brpc/event_dispatcher.h"
#include "brpc/server.h"
#include "brpc/socket.h"
#include "brpc/details/has_epollrdhup.h"
#include "brpc/versioned_ref_with_id.h"
#include "echo.pb.h"

DECLARE_int32(task_group_ntags);
DECLARE_int32(event_dispatcher_num);

namespace bthread {
extern TaskControl* g_task_control;
}

// Far more dispatchers than the workers the reserve tests at the end of this
// file configure, which is exactly the situation that used to deadlock.
static const int NUM_EVENT_DISPATCHERS = 16;

int main(int argc, char* argv[]) {
    FLAGS_event_dispatcher_num = NUM_EVENT_DISPATCHERS;
    testing::InitGoogleTest(&argc, argv);
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true);
    return RUN_ALL_TESTS();
}

class EventDispatcherTest : public ::testing::Test{
protected:
    EventDispatcherTest() = default;
    ~EventDispatcherTest() override = default;
    void SetUp() override {}
    void TearDown() override {}
};

void set_threadsafe_death_test_style() {
    // Re-exec instead of forking a process with live bthread workers.
    // googletest >= 1.12 built with Abseil (`bazel --define absl=1`) exposes
    // the flag as an `absl::Flag`, which can only be set via `GTEST_FLAG_SET`.
#ifdef GTEST_FLAG_SET
    GTEST_FLAG_SET(death_test_style, "threadsafe");
#else
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
#endif
}

TEST(EventDispatcherDeathTest, reservation_failure_uses_fatal_logging) {
    set_threadsafe_death_test_style();
#if !BRPC_WITH_GLOG
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
                     "crash_on_fatal_log", "true").empty());
#endif
    ASSERT_DEATH({
        // Exceed the independent reserved budget. Fatal logging must stop
        // initialization when the logging backend is configured to crash.
        FLAGS_event_dispatcher_num = BTHREAD_MAX_RESERVED_CONCURRENCY + 1;
        brpc::GetGlobalEventDispatcher(0, BTHREAD_TAG_DEFAULT);
    }, "Fail to reserve .* workers for event dispatchers");
}

void check_max_concurrency_with_dispatcher(bool dispatcher_first) {
    FLAGS_event_dispatcher_num = 1;
    if (dispatcher_first) {
        brpc::GetGlobalEventDispatcher(0, BTHREAD_TAG_DEFAULT);
    }
    ASSERT_EQ(0, bthread_setconcurrency_by_tag(
        BTHREAD_MAX_CONCURRENCY, BTHREAD_TAG_DEFAULT));
    if (!dispatcher_first) {
        brpc::GetGlobalEventDispatcher(0, BTHREAD_TAG_DEFAULT);
    }
    ASSERT_EQ(BTHREAD_MAX_CONCURRENCY,
              bthread_getconcurrency_by_tag(BTHREAD_TAG_DEFAULT));
    ASSERT_EQ(1, bthread::g_task_control->reserved_concurrency(BTHREAD_TAG_DEFAULT));
    ASSERT_EQ(BTHREAD_MAX_CONCURRENCY + 1,
              bthread::g_task_control->concurrency(BTHREAD_TAG_DEFAULT));

    bthread_t tid;
    ASSERT_EQ(0, bthread_start_background(
        &tid, nullptr, [](void*) -> void* { return nullptr; }, nullptr));
    ASSERT_EQ(0, bthread_join(tid, nullptr));
}

TEST(EventDispatcherDeathTest, max_concurrency_supports_both_initialization_orders) {
    set_threadsafe_death_test_style();
    for (bool dispatcher_first : {false, true}) {
        SCOPED_TRACE(dispatcher_first);
        ASSERT_EXIT({
            check_max_concurrency_with_dispatcher(dispatcher_first);
            _exit(::testing::Test::HasFailure() ? 1 : 0);
        }, ::testing::ExitedWithCode(0), "");
    }
}

// Separate processes keep startup-only polling/tag options independent from
// the blocking-mode tests and bound any missed acknowledgement to 20 seconds.
void configure_polling_test() {
    alarm(20);
    FLAGS_task_group_ntags = 2;
    FLAGS_event_dispatcher_num = 2;
    brpc::FLAGS_event_dispatcher_use_polling = true;
}

bool wait_for_poll_count(const std::atomic<int>& count, int expected) {
    const int64_t deadline = butil::gettimeofday_us() + 5000000;
    while (count.load(std::memory_order_acquire) < expected &&
           butil::gettimeofday_us() < deadline) {
        usleep(1000);
    }
    return count.load(std::memory_order_acquire) >= expected;
}

void check_polling_callback_lifecycle() {
    configure_polling_test();
    std::atomic<int> counts[2][2];
    for (auto& tag_counts : counts) {
        for (auto& count : tag_counts) {
            std::atomic_init(&count, 0);
        }
    }
    int initialized[2][2] = {};
    int released[2][2] = {};
    bthread_t tids[2][2] = {};
    brpc::PollingRegistration registrations[2];
    brpc::PollingCallbacks callbacks;
    callbacks.init_fn = [&](brpc::PollingContext& ctx) {
        EXPECT_EQ(ctx.tag, bthread_self_tag());
        EXPECT_TRUE(ctx.dispatcher_index >= 0 && ctx.dispatcher_index < 2);
        EXPECT_EQ(nullptr, ctx.user_data);
        ctx.user_data = new int(ctx.dispatcher_index);
        tids[ctx.tag][ctx.dispatcher_index] = bthread_self();
        ++initialized[ctx.tag][ctx.dispatcher_index];
        return 0;
    };
    callbacks.poll_fn = [&](brpc::PollingContext& ctx) {
        EXPECT_EQ(tids[ctx.tag][ctx.dispatcher_index], bthread_self());
        EXPECT_EQ(ctx.dispatcher_index, *static_cast<int*>(ctx.user_data));
        counts[ctx.tag][ctx.dispatcher_index].fetch_add(
            1, std::memory_order_release);
    };
    callbacks.release_fn = [&](brpc::PollingContext& ctx) {
        EXPECT_EQ(tids[ctx.tag][ctx.dispatcher_index], bthread_self());
        delete static_cast<int*>(ctx.user_data);
        ++released[ctx.tag][ctx.dispatcher_index];
    };
    bool active[2] = {};
    auto cleanup = butil::MakeScopeGuard([&] {
        for (int tag = 0; tag < 2; ++tag) {
            if (active[tag]) {
                brpc::UnregisterPollingCallbacks(registrations[tag]);
            }
        }
    });
    // Registration itself initializes idle dispatchers: no sockets are needed.
    for (int tag = 0; tag < 2; ++tag) {
        ASSERT_EQ(0, brpc::RegisterPollingCallbacksWithTag(
            tag, callbacks, &registrations[tag]));
        active[tag] = true;
        for (int i = 0; i < 2; ++i) {
            EXPECT_EQ(1, initialized[tag][i]);
            ASSERT_TRUE(wait_for_poll_count(counts[tag][i], 10));
        }
    }
    brpc::PollingRegistration duplicate;
    EXPECT_EQ(-1, brpc::RegisterPollingCallbacksWithTag(0, callbacks, &duplicate));
    EXPECT_EQ(EEXIST, errno);
    ASSERT_EQ(0, brpc::UnregisterPollingCallbacks(registrations[0]));
    active[0] = false;
    int stopped_counts[2] = {counts[0][0].load(), counts[0][1].load()};
    ASSERT_TRUE(wait_for_poll_count(counts[1][0], counts[1][0].load() + 10));
    for (int i = 0; i < 2; ++i) {
        EXPECT_EQ(stopped_counts[i], counts[0][i].load());
        EXPECT_EQ(1, released[0][i]);
    }
    // Old tokens must not unregister a newly registered callback set.
    brpc::PollingRegistration replacement;
    ASSERT_EQ(0, brpc::RegisterPollingCallbacksWithTag(0, callbacks, &replacement));
    const brpc::PollingRegistration stale = registrations[0];
    registrations[0] = replacement;
    active[0] = true;
    EXPECT_EQ(-1, brpc::UnregisterPollingCallbacks(stale));
    EXPECT_EQ(ENOENT, errno);
    ASSERT_EQ(0, brpc::UnregisterPollingCallbacks(replacement));
    active[0] = false;
    ASSERT_EQ(0, brpc::UnregisterPollingCallbacks(registrations[1]));
    active[1] = false;
    for (int i = 0; i < 2; ++i) {
        EXPECT_EQ(2, initialized[0][i]);
        EXPECT_EQ(2, released[0][i]);
        EXPECT_EQ(1, released[1][i]);
    }
    // The dispatcher remains alive after callback removal.
    EXPECT_TRUE(brpc::GetGlobalEventDispatcher(0, 0).Running());
}

TEST(EventDispatcherDeathTest, polling_callbacks_on_idle_dispatchers) {
    set_threadsafe_death_test_style();
    ASSERT_EXIT({
        check_polling_callback_lifecycle();
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

#if !BRPC_WITH_GLOG
void trigger_dispatcher_start_failure(int available_fds) {
    alarm(20);
    FLAGS_task_group_ntags = 1;
    FLAGS_event_dispatcher_num = 2;
    brpc::FLAGS_event_dispatcher_use_polling = false;
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
                     "crash_on_fatal_log", "false").empty());

    // Initialize the bthread runtime before restricting fds: optional
    // components such as the task tracer also create file descriptors.
    bthread_t tid = INVALID_BTHREAD;
    ASSERT_EQ(0, bthread_start_background(
        &tid, nullptr, [](void*) -> void* { return nullptr; }, nullptr));
    ASSERT_EQ(0, bthread_join(tid, nullptr));

    // open() reserves the lowest unused fds. Set the limit just above these
    // slots, then release them: dispatcher 0 uses three, leaving either no fd
    // for dispatcher 1's event queue or only one fd and no room for its pipe.
    struct rlimit original_limit;
    ASSERT_EQ(0, getrlimit(RLIMIT_NOFILE, &original_limit));
    struct rlimit limit = original_limit;
    butil::fd_guard slots[4];
    for (int i = 0; i < available_fds; ++i) {
        const int fd = open("/dev/null", O_RDONLY);
        slots[i].reset(fd);
        ASSERT_GE(fd, 0);
        limit.rlim_cur = static_cast<rlim_t>(fd) + 1;
    }
    ASSERT_EQ(0, setrlimit(RLIMIT_NOFILE, &limit));
    auto restore_limit = butil::MakeScopeGuard([&] {
        EXPECT_EQ(0, setrlimit(RLIMIT_NOFILE, &original_limit));
    });
    for (auto& slot : slots) {
        slot.reset(-1);
    }

    brpc::GetGlobalEventDispatcher(0, BTHREAD_TAG_DEFAULT);
}

TEST(EventDispatcherDeathTest, global_dispatcher_start_failure_aborts) {
    set_threadsafe_death_test_style();
    for (int available_fds : {3, 4}) {
        SCOPED_TRACE(available_fds);
        ASSERT_EXIT(trigger_dispatcher_start_failure(available_fds),
                    ::testing::KilledBySignal(SIGABRT),
                    "Fail to start global event dispatcher, tag=[0-9]+, index=1");
    }
}
#endif  // !BRPC_WITH_GLOG

void check_polling_capture_destruction_can_unregister() {
    configure_polling_test();
    brpc::PollingRegistration registration;
    int released[2] = {};
    int destroyed = 0;
    auto captured = std::shared_ptr<int>(new int(0), [&](int* value) {
        delete value;
        EXPECT_EQ(1, released[0]);
        EXPECT_EQ(1, released[1]);
        const int rc = brpc::UnregisterPollingCallbacks(registration);
        const int error = errno;
        EXPECT_EQ(-1, rc);
        EXPECT_EQ(ENOENT, error);
        ++destroyed;
    });
    brpc::PollingCallbacks callbacks;
    callbacks.poll_fn = [captured](brpc::PollingContext&) {
        static_cast<void>(captured);
    };
    callbacks.release_fn = [&](brpc::PollingContext& ctx) {
        ++released[ctx.dispatcher_index];
    };
    ASSERT_EQ(0, brpc::RegisterPollingCallbacksWithTag(0, callbacks, &registration));
    // Leave the registered callback as the sole owner of the capture.
    captured.reset();
    callbacks.poll_fn = nullptr;
    ASSERT_EQ(0, brpc::UnregisterPollingCallbacks(registration));
    EXPECT_EQ(1, destroyed);
}

TEST(EventDispatcherDeathTest, polling_capture_destructor_can_unregister) {
    set_threadsafe_death_test_style();
    ASSERT_EXIT({
        check_polling_capture_destruction_can_unregister();
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

struct PollingCallbackWithCopyHook {
    explicit PollingCallbackWithCopyHook(std::function<void()> hook)
        : on_copy(std::move(hook)) {}
    PollingCallbackWithCopyHook(const PollingCallbackWithCopyHook& other)
        : on_copy(other.on_copy) {
        on_copy();
    }
    PollingCallbackWithCopyHook(PollingCallbackWithCopyHook&&) = default;
    void operator()(brpc::PollingContext&) const {}

    std::function<void()> on_copy;
};

void check_polling_callback_copy_can_reenter(bool register_on_copy) {
    configure_polling_test();
    const bthread_tag_t tag = BTHREAD_TAG_DEFAULT;
    brpc::PollingCallbacks plain_callbacks;
    plain_callbacks.poll_fn = [](brpc::PollingContext&) {};
    brpc::PollingRegistration stale;
    ASSERT_EQ(0, brpc::RegisterPollingCallbacksWithTag(
        tag, plain_callbacks, &stale));
    ASSERT_EQ(0, brpc::UnregisterPollingCallbacks(stale));

    int copies = 0;
    brpc::PollingRegistration nested;
    brpc::PollingCallbacks callbacks;
    callbacks.poll_fn = PollingCallbackWithCopyHook([&] {
        ++copies;
        EXPECT_EQ(-1, brpc::UnregisterPollingCallbacks(stale));
        EXPECT_EQ(ENOENT, errno);
        if (register_on_copy) {
            EXPECT_EQ(0, brpc::RegisterPollingCallbacksWithTag(
                tag, plain_callbacks, &nested));
        }
    });
    ASSERT_EQ(0, copies);  // Assigning the temporary moves the target.

    brpc::PollingRegistration registration;
    const int rc = brpc::RegisterPollingCallbacksWithTag(
        tag, callbacks, &registration);
    const int error = errno;
    EXPECT_EQ(1, copies);
    if (register_on_copy) {
        EXPECT_EQ(-1, rc);
        EXPECT_EQ(EEXIST, error);
        EXPECT_EQ(-1, brpc::UnregisterPollingCallbacks(registration));
        EXPECT_EQ(EINVAL, errno);
        EXPECT_EQ(0, brpc::UnregisterPollingCallbacks(nested));
    } else {
        ASSERT_EQ(0, rc);
        brpc::PollingRegistration duplicate;
        EXPECT_EQ(-1, brpc::RegisterPollingCallbacksWithTag(
            tag, callbacks, &duplicate));
        EXPECT_EQ(EEXIST, errno);
        EXPECT_EQ(1, copies);  // An already occupied tag does not copy callbacks.
        EXPECT_EQ(0, brpc::UnregisterPollingCallbacks(registration));
    }
}

TEST(EventDispatcherDeathTest, polling_callback_copy_can_unregister_stale_token) {
    set_threadsafe_death_test_style();
    ASSERT_EXIT({
        check_polling_callback_copy_can_reenter(false);
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST(EventDispatcherDeathTest, polling_callback_copy_preserves_nested_registration) {
    set_threadsafe_death_test_style();
    ASSERT_EXIT({
        check_polling_callback_copy_can_reenter(true);
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

void check_polling_initialization_rollback() {
    configure_polling_test();
    int initialized[2] = {};
    int released[2] = {};
    brpc::PollingCallbacks callbacks;
    callbacks.init_fn = [&](brpc::PollingContext& ctx) {
        ctx.user_data = new int(1);
        ++initialized[ctx.dispatcher_index];
        return ctx.dispatcher_index == 1 ? ENOMEM : 0;
    };
    callbacks.poll_fn = [](brpc::PollingContext&) {};
    callbacks.release_fn = [&](brpc::PollingContext& ctx) {
        delete static_cast<int*>(ctx.user_data);
        ++released[ctx.dispatcher_index];
    };
    brpc::PollingRegistration registration;
    const int rc = brpc::RegisterPollingCallbacksWithTag(0, callbacks, &registration);
    auto cleanup = butil::MakeScopeGuard([&] {
        brpc::UnregisterPollingCallbacks(registration);
    });
    ASSERT_EQ(-1, rc);
    EXPECT_EQ(ENOMEM, errno);
    for (int i = 0; i < 2; ++i) {
        EXPECT_EQ(1, initialized[i]);
        EXPECT_EQ(1, released[i]);
    }
    callbacks.init_fn = nullptr;
    callbacks.release_fn = nullptr;
    ASSERT_EQ(0, brpc::RegisterPollingCallbacksWithTag(0, callbacks, &registration));
    ASSERT_EQ(0, brpc::UnregisterPollingCallbacks(registration));
}

TEST(EventDispatcherDeathTest, polling_initialization_failure_rolls_back) {
    set_threadsafe_death_test_style();
    ASSERT_EXIT({
        check_polling_initialization_rollback();
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

void check_polling_reentrant_registration() {
    configure_polling_test();
    std::atomic<bool> ready{false};
    std::atomic<int> checked{0};
    brpc::PollingRegistration registration;
    brpc::PollingCallbacks nested;
    nested.poll_fn = [](brpc::PollingContext&) {};
    brpc::PollingCallbacks callbacks;
    callbacks.poll_fn = [&](brpc::PollingContext&) {
        if (!ready.load(std::memory_order_acquire)) {
            return;
        }
        brpc::PollingRegistration token;
        EXPECT_EQ(-1, brpc::RegisterPollingCallbacksWithTag(1, nested, &token));
        EXPECT_EQ(EDEADLK, errno);
        EXPECT_EQ(-1, brpc::UnregisterPollingCallbacks(registration));
        EXPECT_EQ(EDEADLK, errno);
        checked.fetch_add(1, std::memory_order_release);
    };
    ASSERT_EQ(0, brpc::RegisterPollingCallbacksWithTag(0, callbacks, &registration));
    auto cleanup = butil::MakeScopeGuard([&] {
        brpc::UnregisterPollingCallbacks(registration);
    });
    ready.store(true, std::memory_order_release);
    ASSERT_TRUE(wait_for_poll_count(checked, 2));
    ASSERT_EQ(0, brpc::UnregisterPollingCallbacks(registration));
}

TEST(EventDispatcherDeathTest, polling_reentrant_registration_is_rejected) {
    set_threadsafe_death_test_style();
    ASSERT_EXIT({
        check_polling_reentrant_registration();
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

void check_polling_shutdown() {
    configure_polling_test();
    int released = 0;
    brpc::PollingCallbacks callbacks;
    callbacks.poll_fn = [](brpc::PollingContext&) {};
    callbacks.release_fn = [&](brpc::PollingContext&) { ++released; };
    brpc::PollingRegistration registration;
    ASSERT_EQ(0, brpc::RegisterPollingCallbacksWithTag(0, callbacks, &registration));
    auto cleanup = butil::MakeScopeGuard([&] {
        brpc::UnregisterPollingCallbacks(registration);
    });
    auto& dispatcher = brpc::GetGlobalEventDispatcher(0, 0);
    dispatcher.Stop();
    dispatcher.Join();
    EXPECT_FALSE(dispatcher.IsDispatcherThread());
    EXPECT_FALSE(dispatcher.Running());
    ASSERT_EQ(0, brpc::UnregisterPollingCallbacks(registration));
    EXPECT_EQ(2, released);
    EXPECT_EQ(-1, brpc::RegisterPollingCallbacksWithTag(0, callbacks, &registration));
    EXPECT_EQ(ESHUTDOWN, errno);
}

TEST(EventDispatcherDeathTest, polling_shutdown_releases_callbacks) {
    set_threadsafe_death_test_style();
    ASSERT_EXIT({
        check_polling_shutdown();
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

struct PollingUnregisterArgs {
    brpc::PollingRegistration registration;
    std::atomic<int> started{0};
    std::atomic<int> done{0};
    int rc = -1;
};

void* unregister_polling_callbacks(void* arg) {
    auto* args = static_cast<PollingUnregisterArgs*>(arg);
    args->started.store(1, std::memory_order_release);
    args->rc = brpc::UnregisterPollingCallbacks(args->registration);
    args->done.store(1, std::memory_order_release);
    return nullptr;
}

void check_polling_unregister_waits(bool stop) {
    configure_polling_test();
    std::atomic<int> entered{0};
    std::atomic<bool> leave{false};
    int released[2] = {};
    brpc::PollingCallbacks callbacks;
    callbacks.poll_fn = [&](brpc::PollingContext& ctx) {
        if (ctx.dispatcher_index == 0) {
            entered.store(1, std::memory_order_release);
            // Artificially stall one iteration to verify the acknowledgement
            // waits for in-flight callbacks, including the shutdown path.
            while (!leave.load(std::memory_order_acquire)) {
                cpu_relax();
            }
        }
    };
    callbacks.release_fn = [&](brpc::PollingContext& ctx) {
        ++released[ctx.dispatcher_index];
    };
    PollingUnregisterArgs args;
    bthread_t tid = INVALID_BTHREAD;
    ASSERT_EQ(0, brpc::RegisterPollingCallbacksWithTag(
        0, callbacks, &args.registration));
    auto cleanup = butil::MakeScopeGuard([&] {
        leave.store(true, std::memory_order_release);
        if (tid) {
            bthread_join(tid, nullptr);
        }
        brpc::UnregisterPollingCallbacks(args.registration);
        if (stop) {
            auto& dispatcher = brpc::GetGlobalEventDispatcher(0, 0);
            dispatcher.Stop();
            dispatcher.Join();
        }
    });
    ASSERT_TRUE(wait_for_poll_count(entered, 1));
    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    attr.tag = 0;
    ASSERT_EQ(0, bthread_start_background(
        &tid, &attr, unregister_polling_callbacks, &args));
    ASSERT_TRUE(wait_for_poll_count(args.started, 1));
    auto& dispatcher = brpc::GetGlobalEventDispatcher(0, 0);
    const int64_t deadline = butil::gettimeofday_us() + 5000000;
    while (!dispatcher._polling_command.load(std::memory_order_acquire) &&
           butil::gettimeofday_us() < deadline) {
        usleep(1000);
    }
    ASSERT_NE(nullptr, dispatcher._polling_command.load(std::memory_order_acquire));
    // The stalled callback prevents consumption: Stop now must acknowledge
    // this exact pending unregister command from FinishPolling().
    if (stop) {
        dispatcher.Stop();
    }
    EXPECT_EQ(0, args.done.load(std::memory_order_acquire));
    leave.store(true, std::memory_order_release);
    ASSERT_TRUE(wait_for_poll_count(args.done, 1));
    ASSERT_EQ(0, bthread_join(tid, nullptr));
    tid = INVALID_BTHREAD;
    EXPECT_EQ(0, args.rc);
    for (int i = 0; i < 2; ++i) {
        EXPECT_EQ(1, released[i]);
    }
    if (stop) {
        dispatcher.Join();
    }
}

TEST(EventDispatcherDeathTest, polling_unregister_waits_for_inflight_callback) {
    set_threadsafe_death_test_style();
    for (bool stop : {false, true}) {
        SCOPED_TRACE(stop);
        ASSERT_EXIT({
            check_polling_unregister_waits(stop);
            _exit(::testing::Test::HasFailure() ? 1 : 0);
        }, ::testing::ExitedWithCode(0), "");
    }
}

void* check_registration_from_bthread(void*) {
    int initialized[2] = {};
    int released[2] = {};
    brpc::PollingCallbacks callbacks;
    callbacks.init_fn = [&](brpc::PollingContext& ctx) {
        ++initialized[ctx.dispatcher_index];
        return 0;
    };
    callbacks.poll_fn = [](brpc::PollingContext&) {};
    callbacks.release_fn = [&](brpc::PollingContext& ctx) {
        ++released[ctx.dispatcher_index];
    };
    brpc::PollingRegistration registration;
    auto cleanup = butil::MakeScopeGuard([&] {
        brpc::UnregisterPollingCallbacks(registration);
    });
    EXPECT_EQ(0, brpc::RegisterPollingCallbacksWithTag(0, callbacks, &registration));
    EXPECT_EQ(0, brpc::UnregisterPollingCallbacks(registration));
    for (int i = 0; i < 2; ++i) {
        EXPECT_EQ(1, initialized[i]);
        EXPECT_EQ(1, released[i]);
    }
    callbacks.init_fn = [&](brpc::PollingContext& ctx) {
        ++initialized[ctx.dispatcher_index];
        return ctx.dispatcher_index == 1 ? ENOMEM : 0;
    };
    EXPECT_EQ(-1, brpc::RegisterPollingCallbacksWithTag(0, callbacks, &registration));
    EXPECT_EQ(ENOMEM, errno);
    for (int i = 0; i < 2; ++i) {
        EXPECT_EQ(2, initialized[i]);
        EXPECT_EQ(2, released[i]);
    }
    return nullptr;
}

void check_polling_bthread_registration() {
    configure_polling_test();
    // Start the worker pool with final tag settings before spawning a caller
    // that registers callbacks on its own tag.
    brpc::GetGlobalEventDispatcher(0, 0);
    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    attr.tag = 0;
    bthread_t tid;
    ASSERT_EQ(0, bthread_start_background(
        &tid, &attr, check_registration_from_bthread, nullptr));
    ASSERT_EQ(0, bthread_join(tid, nullptr));
}

TEST(EventDispatcherDeathTest, polling_registration_from_same_tag_bthread) {
    set_threadsafe_death_test_style();
    ASSERT_EXIT({
        check_polling_bthread_registration();
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(EventDispatcherTest, polling_registration_validation) {
    brpc::PollingRegistration registration;
    brpc::PollingCallbacks callbacks;
    EXPECT_EQ(-1, brpc::RegisterPollingCallbacksWithTag(0, callbacks, &registration));
    EXPECT_EQ(EINVAL, errno);
    callbacks.poll_fn = [](brpc::PollingContext&) {};
    EXPECT_EQ(-1, brpc::RegisterPollingCallbacksWithTag(-1, callbacks, &registration));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(-1, brpc::RegisterPollingCallbacksWithTag(
        FLAGS_task_group_ntags, callbacks, &registration));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(-1, brpc::RegisterPollingCallbacksWithTag(0, callbacks, nullptr));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(-1, brpc::UnregisterPollingCallbacks(registration));
    EXPECT_EQ(EINVAL, errno);
    if (!brpc::GetGlobalEventDispatcher(0, 0).use_polling()) {
        EXPECT_EQ(-1, brpc::RegisterPollingCallbacksWithTag(0, callbacks, &registration));
        EXPECT_EQ(EPERM, errno);
    }
}

TEST_F(EventDispatcherTest, has_epollrdhup) {
    LOG(INFO) << brpc::has_epollrdhup;
}

TEST_F(EventDispatcherTest, start_stop_updates_running_state) {
    brpc::EventDispatcher dispatcher;
    ASSERT_EQ(0, dispatcher.Start(nullptr));
    ASSERT_TRUE(dispatcher.Running());
    dispatcher.Stop();
    ASSERT_FALSE(dispatcher.Running());
    dispatcher.Join();
    ASSERT_FALSE(dispatcher.Running());
}

struct DispatcherStopRaceArgs {
    brpc::EventDispatcher* dispatcher;
    butil::atomic<bool> call_running;

    DispatcherStopRaceArgs()
        : dispatcher(nullptr)
        , call_running(false) {}
};

void* call_dispatcher_running(void* arg) {
    DispatcherStopRaceArgs* args = static_cast<DispatcherStopRaceArgs*>(arg);
    while (!args->call_running.load(butil::memory_order_relaxed)) {
    }
    args->dispatcher->Running();
    return nullptr;
}

// The relaxed handoff guarantees that Running() is called after Stop() without
// creating a happens-before edge. Under TSAN, this reports the Running()/Stop()
// race when _stop is non-atomic.
TEST_F(EventDispatcherTest, running_is_safe_after_stop) {
    brpc::EventDispatcher dispatcher;
    ASSERT_EQ(0, dispatcher.Start(nullptr));

    DispatcherStopRaceArgs args;
    args.dispatcher = &dispatcher;
    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, nullptr, call_dispatcher_running,
                                &args));
    dispatcher.Stop();
    args.call_running.store(true, butil::memory_order_relaxed);
    ASSERT_EQ(0, pthread_join(tid, nullptr));
    dispatcher.Join();
}

TEST_F(EventDispatcherTest, versioned_ref) {
    butil::atomic<uint64_t> versioned_ref(2);
    versioned_ref.fetch_add(brpc::MakeVRef(0, -1),
                            butil::memory_order_release);
    ASSERT_EQ(brpc::MakeVRef(1, 1), versioned_ref);
}

struct UserData;

UserData* g_user_data = nullptr;

struct UserData : public brpc::VersionedRefWithId<UserData> {
    explicit UserData(Forbidden f)
        : brpc::VersionedRefWithId<UserData>(f)
        , count(0)
        , _additional_ref_released(false) {}

    int OnCreated() {
        count.store(1, butil::memory_order_relaxed);
        _additional_ref_released = false;
        g_user_data = this;
        return 0;
    }

    void BeforeRecycled() {
        count.store(0, butil::memory_order_relaxed);
        g_user_data = nullptr;
    }

    void BeforeAdditionalRefReleased() {
        _additional_ref_released = true;
    }

    void OnFailed() {
        count.fetch_sub(1, butil::memory_order_relaxed);
    }

    void AfterRevived() {
        count.fetch_add(1, butil::memory_order_relaxed);
        _additional_ref_released = false;
    }

    butil::atomic<int> count;
    bool _additional_ref_released;
};

// Unique identifier of a UserData.
// Users shall store UserDataId instead of UserData and call UserData::Address()
// to convert the identifier to an unique_ptr at each access. Whenever a
// unique_ptr is not destructed, the enclosed UserData will not be recycled.
typedef brpc::VRefId UserDataId;

const brpc::VRefId INVALID_EVENT_DATA_ID = brpc::INVALID_VREF_ID;

typedef brpc::VersionedRefWithIdUniquePtr<UserData> UserDataUniquePtr;

volatile bool vref_thread_stop = false;
butil::atomic<int> g_count(1);

void TestVRef(UserDataId id) {
    UserDataUniquePtr ptr;
    ASSERT_EQ(0, UserData::Address(id, &ptr));
    ptr->count.fetch_add(1, butil::memory_order_relaxed);
    g_count.fetch_add(1, butil::memory_order_relaxed);
}

void* VRefThread(void* arg) {
    auto id = (UserDataId)arg;
    while (!vref_thread_stop) {
        TestVRef(id);
    }
    return nullptr;
}

TEST_F(EventDispatcherTest, versioned_ref_with_id) {
    UserDataId id = INVALID_EVENT_DATA_ID;
    ASSERT_EQ(0, UserData::Create(&id));
    ASSERT_NE(INVALID_EVENT_DATA_ID, id);
    UserDataUniquePtr ptr;
    ASSERT_EQ(0, UserData::Address(id, &ptr));
    ASSERT_EQ(2, ptr->nref());
    ASSERT_FALSE(ptr->Failed());
    ASSERT_EQ(1, ptr->count);
    ASSERT_EQ(g_user_data, ptr.get());
    {
        UserDataUniquePtr temp_ptr;
        ASSERT_EQ(0, UserData::Address(id, &temp_ptr));
        ASSERT_EQ(ptr, temp_ptr);
        ASSERT_EQ(3, ptr->nref());
    }

    const size_t thread_num = 8;
    pthread_t tid[thread_num];
    for (auto& i : tid) {
        ASSERT_EQ(0, pthread_create(&i, nullptr, VRefThread, (void*)id));
    }

    sleep(2);

    vref_thread_stop = true;
    for (const auto i : tid) {
        pthread_join(i, nullptr);
    }

    ASSERT_EQ(2, ptr->nref());
    ASSERT_EQ(g_count, ptr->count);
    ASSERT_EQ(0, ptr->SetFailed());
    ASSERT_TRUE(ptr->Failed());
    ASSERT_EQ(g_count - 1, ptr->count);
    // Additional reference has been released.
    ASSERT_TRUE(ptr->_additional_ref_released);
    ASSERT_EQ(1, ptr->nref());
    {
        UserDataUniquePtr temp_ptr;
        ASSERT_EQ(1, UserData::AddressFailedAsWell(id, &temp_ptr));
        ASSERT_EQ(ptr, temp_ptr);
        ASSERT_EQ(2, ptr->nref());
    }
    ptr->Revive(1);
    ASSERT_EQ(2, ptr->nref());
    ASSERT_EQ(g_count, ptr->count);
    ASSERT_FALSE(ptr->_additional_ref_released);
    ASSERT_EQ(0, UserData::SetFailedById(id));
    ASSERT_EQ(g_count - 1, ptr->count);
    ptr.reset();
    ASSERT_EQ(nullptr, ptr);
    ASSERT_EQ(nullptr, g_user_data);
}

std::vector<int> err_fd;
pthread_mutex_t err_fd_mutex = PTHREAD_MUTEX_INITIALIZER;

std::vector<int> rel_fd;
pthread_mutex_t rel_fd_mutex = PTHREAD_MUTEX_INITIALIZER;

volatile bool client_stop = false;

struct BAIDU_CACHELINE_ALIGNMENT ClientMeta {
    int fd;
    size_t times;
    size_t bytes;
};

struct BAIDU_CACHELINE_ALIGNMENT SocketExtra : public brpc::SocketUser {
    char* buf;
    size_t buf_cap;
    size_t bytes;
    size_t times;

    SocketExtra() {
        buf_cap = 32768;
        buf = (char*)malloc(buf_cap);
        bytes = 0;
        times = 0;
    }

    ~SocketExtra() {
        free(buf);
    }

    void BeforeRecycle(brpc::Socket* m) override {
        pthread_mutex_lock(&rel_fd_mutex);
        rel_fd.push_back(m->fd());
        pthread_mutex_unlock(&rel_fd_mutex);
        delete this;
    }

    static int OnEdgeTriggeredEventOnce(brpc::Socket* m) {
        SocketExtra* e = static_cast<SocketExtra*>(m->user());
        // Read all data.
        do {
            ssize_t n = read(m->fd(), e->buf, e->buf_cap);
            if (n == 0
#ifdef BRPC_SOCKET_HAS_EOF
                || m->_eof
#endif
                ) {
                pthread_mutex_lock(&err_fd_mutex);
                err_fd.push_back(m->fd());
                pthread_mutex_unlock(&err_fd_mutex);
                LOG(WARNING) << "Another end closed fd=" << m->fd();
                return -1;
            } else if (n > 0) {
                e->bytes += n;
                ++e->times;
#ifdef BRPC_SOCKET_HAS_EOF
                if ((size_t)n < e->buf_cap && brpc::has_epollrdhup) {
                    break;
                }
#endif
            } else {
                if (errno == EAGAIN) {
                    break;
                } else if (errno == EINTR) {
                    continue;
                } else {
                    PLOG(WARNING) << "Fail to read fd=" << m->fd();
                    return -1;
                }
            }
        } while (1);
        return 0;
    }

    static void OnEdgeTriggeredEvents(brpc::Socket* m) {
        int progress = brpc::Socket::PROGRESS_INIT;
        do {
            if (OnEdgeTriggeredEventOnce(m) != 0) {
                m->SetFailed();
                return;
            }
        } while (m->MoreReadEvents(&progress));
    }
};

void* client_thread(void* arg) {
    ClientMeta* m = (ClientMeta*)arg;
    size_t offset = 0;
    m->times = 0;
    m->bytes = 0;
    const size_t buf_cap = 32768;
    char* buf = (char*)malloc(buf_cap);
    for (size_t i = 0; i < buf_cap/8; ++i) {
        ((uint64_t*)buf)[i] = i;
    }
    while (!client_stop) {
        ssize_t n;
        if (offset == 0) {
            n = write(m->fd, buf, buf_cap);
        } else {
            iovec v[2];
            v[0].iov_base = buf + offset;
            v[0].iov_len = buf_cap - offset;
            v[1].iov_base = buf;
            v[1].iov_len = offset;
            n = writev(m->fd, v, 2);
        }
        if (n < 0) {
            if (errno != EINTR) {
                PLOG(WARNING) << "Fail to write fd=" << m->fd;
                break;
            }
        } else {
            ++m->times;
            m->bytes += n;
            offset += n;
            if (offset >= buf_cap) {
                offset -= buf_cap;
            }
        }
    }
    free(buf);
    EXPECT_EQ(0, close(m->fd));
    return nullptr;
}

inline uint32_t fmix32 ( uint32_t h ) {
    h ^= h >> 16;
    h *= 0x85ebca6b;
    h ^= h >> 13;
    h *= 0xc2b2ae35;
    h ^= h >> 16;
    return h;
}

TEST_F(EventDispatcherTest, dispatch_tasks) {
#ifdef BUTIL_RESOURCE_POOL_NEED_FREE_ITEM_NUM
    const butil::ResourcePoolInfo old_info =
        butil::describe_resources<brpc::Socket>();
#endif

    client_stop = false;

    const size_t NCLIENT = 16;

    int fds[2 * NCLIENT];
    pthread_t cth[NCLIENT];
    ClientMeta* cm[NCLIENT];
    SocketExtra* sm[NCLIENT];
    brpc::SocketId socket_ids[NCLIENT];

    for (size_t i = 0; i < NCLIENT; ++i) {
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds + 2 * i));
        sm[i] = new SocketExtra;

        const int fd = fds[i * 2];
        butil::make_non_blocking(fd);
        brpc::SocketId socket_id;
        brpc::SocketOptions options;
        options.fd = fd;
        options.user = sm[i];
        options.on_edge_triggered_events = SocketExtra::OnEdgeTriggeredEvents;

        ASSERT_EQ(0, brpc::Socket::Create(options, &socket_id));
        socket_ids[i] = socket_id;
        cm[i] = new ClientMeta;
        cm[i]->fd = fds[i * 2 + 1];
        cm[i]->times = 0;
        cm[i]->bytes = 0;
        ASSERT_EQ(0, pthread_create(&cth[i], nullptr, client_thread, cm[i]));
    }
    
    LOG(INFO) << "Begin to profile... (5 seconds)";
    ProfilerStart("event_dispatcher.prof");
    butil::Timer tm;
    tm.start();
    sleep(5);
    tm.stop();
    ProfilerStop();
    LOG(INFO) << "End profiling";

    size_t client_bytes = 0;
    size_t server_bytes = 0;
    for (size_t i = 0; i < NCLIENT; ++i) {
        client_bytes += cm[i]->bytes;
        server_bytes += sm[i]->bytes;
    }
    LOG(INFO) << "client_tp=" << client_bytes / (double)tm.u_elapsed()
              << "MB/s server_tp=" << server_bytes / (double)tm.u_elapsed() 
              << "MB/s";

    client_stop = true;
    for (size_t i = 0; i < NCLIENT; ++i) {
        pthread_join(cth[i], nullptr);
    }
    sleep(1);

    std::vector<int> copy1, copy2;
    pthread_mutex_lock(&err_fd_mutex);
    copy1.swap(err_fd);
    pthread_mutex_unlock(&err_fd_mutex);
    pthread_mutex_lock(&rel_fd_mutex);
    copy2.swap(rel_fd);
    pthread_mutex_unlock(&rel_fd_mutex);

    std::sort(copy1.begin(), copy1.end());
    std::sort(copy2.begin(), copy2.end());
    ASSERT_EQ(copy1.size(), copy2.size());
    for (size_t i = 0; i < copy1.size(); ++i) {
        ASSERT_EQ(copy1[i], copy2[i]) << i;
    }
    ASSERT_EQ(NCLIENT, copy1.size());
    const butil::ResourcePoolInfo info
        = butil::describe_resources<brpc::Socket>();
    LOG(INFO) << info;
#ifdef BUTIL_RESOURCE_POOL_NEED_FREE_ITEM_NUM
    ASSERT_EQ(NCLIENT, info.free_item_num - old_info.free_item_num);
#endif

    // Release sockets (SocketExtra::BeforeRecycle deletes the user) and the
    // per-client metadata to avoid leaking them.
    for (size_t i = 0; i < NCLIENT; ++i) {
        brpc::SocketUniquePtr s;
        if (brpc::Socket::Address(socket_ids[i], &s) == 0) {
            s->SetFailed();
        }
        delete cm[i];
    }
}

// Unique identifier of a EventPipe.
// Users shall store EventFDId instead of EventPipe and call EventPipe::Address()
// to convert the identifier to an unique_ptr at each access. Whenever a
// unique_ptr is not destructed, the enclosed EventPipe will not be recycled.
typedef brpc::VRefId EventPipeId;

const brpc::VRefId INVALID_EVENT_PIPE_ID = brpc::INVALID_VREF_ID;

class EventPipe;
typedef brpc::VersionedRefWithIdUniquePtr<EventPipe> EventPipeUniquePtr;


class EventPipe : public brpc::VersionedRefWithId<EventPipe> {
public:
    explicit EventPipe(Forbidden f)
        : brpc::VersionedRefWithId<EventPipe>(f)
        , _pipe_fds{-1, -1}
        , _input_event_count(0)
        {}

    int Notify() {
        char c = 0;
        if (write(_pipe_fds[1], &c, 1) != 1) {
            PLOG(ERROR) << "Fail to write to _pipe_fds[1]";
            return -1;
        }
        return 0;
    }

private:
friend class VersionedRefWithId<EventPipe>;
friend class brpc::IOEvent<EventPipe>;

    int OnCreated() {
        if (pipe(_pipe_fds)) {
            PLOG(FATAL) << "Fail to create _pipe_fds";
            return -1;
        }
        if (_io_event.Init((void*)id()) != 0) {
            LOG(ERROR) << "Fail to init IOEvent";
            return -1;
        }
        _io_event.set_bthread_tag(bthread_self_tag());
        if (_io_event.AddConsumer(_pipe_fds[0]) != 0) {
            PLOG(ERROR) << "Fail to add SocketId=" << id()
                        << " into EventDispatcher";
            return -1;
        }


        _input_event_count = 0;
        return 0;
    }

    void BeforeRecycled() {
        brpc::GetGlobalEventDispatcher(_pipe_fds[0], bthread_self_tag())
            .RemoveConsumer(_pipe_fds[0]);
        _io_event.Reset();
        if (_pipe_fds[0] >= 0) {
            close(_pipe_fds[0]);
        }
        if (_pipe_fds[1] >= 0) {
            close(_pipe_fds[1]);
        }
    }

    static int OnInputEvent(void* user_data, uint32_t,
                            const bthread_attr_t&) {
        auto id = reinterpret_cast<EventPipeId>(user_data);
        EventPipeUniquePtr ptr;
        if (EventPipe::Address(id, &ptr) != 0) {
            LOG(WARNING) << "Fail to address EventPipe";
            return -1;
        }

        char buf[1024];
        ssize_t nr = read(ptr->_pipe_fds[0], &buf, arraysize(buf));
        if (nr <= 0) {
            if (errno == EAGAIN) {
                return 0;
            } else {
                PLOG(WARNING) << "Fail to read from _pipe_fds[0]";
                ptr->SetFailed();
                return -1;
            }
        }

        ptr->_input_event_count += nr;
        return 0;
    }

    static int OnOutputEvent(void*, uint32_t,
                             const bthread_attr_t&) {
        EXPECT_TRUE(false) << "Should not be called";
        return 0;
    }

    brpc::IOEvent<EventPipe> _io_event;
    int _pipe_fds[2];

    size_t _input_event_count;
};

TEST_F(EventDispatcherTest, customize_dispatch_task) {
    EventPipeId id = INVALID_EVENT_PIPE_ID;
    ASSERT_EQ(0, EventPipe::Create(&id));
    ASSERT_NE(INVALID_EVENT_PIPE_ID, id);
    EventPipeUniquePtr ptr;
    ASSERT_EQ(0, EventPipe::Address(id, &ptr));
    ASSERT_EQ(2, ptr->nref());
    ASSERT_FALSE(ptr->Failed());

    ASSERT_EQ((size_t)0, ptr->_input_event_count);
    const size_t N = 10000;
    for (size_t i = 0; i < N; ++i) {
        ASSERT_EQ(0, ptr->Notify());
    }
    usleep(1000 * 50);
    ASSERT_EQ(N, ptr->_input_event_count);

    ASSERT_EQ(0, ptr->SetFailed());
    ASSERT_TRUE(ptr->Failed());
    ptr.reset();
    ASSERT_EQ(nullptr, ptr);
    ASSERT_NE(0, EventPipe::Address(id, &ptr));
}

// If those workers were taken out of the concurrency configured by the user, a
// process with `event_dispatcher_num >= num_threads` would have no worker to
// run anything else, and would never even be able to quit.

// Must stay below `NUM_EVENT_DISPATCHERS` and above the default
// `-bthread_concurrency`, as concurrency can only ever grow.
static const int NUM_THREADS = 10;
static const int RESERVE_PORT = 8798;

class ReserveEchoServiceImpl : public test::EchoService {
public:
    void Echo(google::protobuf::RpcController*,
              const test::EchoRequest* req,
              test::EchoResponse* res,
              google::protobuf::Closure* done) override {
        brpc::ClosureGuard done_guard(done);
        res->set_message(req->message());
    }
};

struct StopArgs {
    brpc::Server* server;
    butil::atomic<bool> done;
    explicit StopArgs(brpc::Server* s) : server(s), done(false) {}
};

void* stop_and_join(void* arg) {
    StopArgs* args = static_cast<StopArgs*>(arg);
    args->server->Stop(0);
    args->server->Join();
    args->done.store(true, butil::memory_order_relaxed);
    return nullptr;
}

void check_tcp_with_polling(bool background) {
    configure_polling_test();
    brpc::FLAGS_event_dispatcher_edisp_unsched = background;
    std::atomic<int> polls{0};
    brpc::PollingCallbacks callbacks;
    callbacks.poll_fn = [&](brpc::PollingContext&) {
        polls.fetch_add(1, std::memory_order_release);
    };
    brpc::PollingRegistration registration;
    ASSERT_EQ(0, brpc::RegisterPollingCallbacksWithTag(0, callbacks, &registration));
    auto cleanup = butil::MakeScopeGuard([&] {
        brpc::UnregisterPollingCallbacks(registration);
    });
    ASSERT_TRUE(wait_for_poll_count(polls, 10));
    ReserveEchoServiceImpl service;
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions options;
    options.num_threads = 4;
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &options));
    brpc::Channel channel;
    brpc::ChannelOptions copt;
    copt.timeout_ms = 3000;
    ASSERT_EQ(0, channel.Init(server.listen_address(), &copt));
    test::EchoService_Stub stub(&channel);
    // Unregister between requests: it must leave the TCP path intact.
    for (int i = 0; i < 20; ++i) {
        if (i == 10) {
            ASSERT_EQ(0, brpc::UnregisterPollingCallbacks(registration));
        }
        brpc::Controller cntl;
        test::EchoRequest req;
        test::EchoResponse res;
        req.set_message("polling echo");
        stub.Echo(&cntl, &req, &res, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        EXPECT_EQ(req.message(), res.message());
    }
    server.Stop(0);
    server.Join();
    EXPECT_GE(bthread::g_task_control->reserved_concurrency(0), 2);
    EXPECT_EQ(background, brpc::EventDispatcherUnsched());
}

TEST(EventDispatcherDeathTest, polling_tcp_supports_urgent_and_background) {
    set_threadsafe_death_test_style();
    for (bool background : {false, true}) {
        SCOPED_TRACE(background);
        ASSERT_EXIT({
            check_tcp_with_polling(background);
            _exit(::testing::Test::HasFailure() ? 1 : 0);
        }, ::testing::ExitedWithCode(0), "");
    }
}

// Dispatchers need extra workers beyond the configured normal concurrency.
TEST_F(EventDispatcherTest, dispatchers_do_not_consume_configured_concurrency) {
    ASSERT_EQ(NUM_EVENT_DISPATCHERS, FLAGS_event_dispatcher_num);
    // Force initialization of the global dispatchers.
    brpc::GetGlobalEventDispatcher(0, BTHREAD_TAG_DEFAULT);
    ASSERT_TRUE(bthread::g_task_control != nullptr);

    int expected = FLAGS_task_group_ntags * FLAGS_event_dispatcher_num;
    // The internal `bthread::EpollThread` also reserves a worker. It may not
    // have started yet, so compare with `>=`.
    ASSERT_GE(bthread::g_task_control->reserved_concurrency(), expected);
    // Reserved workers are on top of the configured concurrency, not inside it.
    int normal = bthread_getconcurrency();
    ASSERT_EQ(normal, bthread::g_task_control->normal_concurrency());
    ASSERT_GE(bthread::g_task_control->concurrency(), normal + expected);
}

// End-to-end: a server whose `num_threads` is smaller than the number of event
// dispatchers must still serve requests and, crucially, be able to quit.
TEST_F(EventDispatcherTest, server_with_fewer_threads_than_dispatchers_can_quit) {
    brpc::Server server;
    ReserveEchoServiceImpl service;
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions options;
    options.num_threads = NUM_THREADS;
    ASSERT_EQ(0, server.Start(RESERVE_PORT, &options));
    // `num_threads` workers are available to normal bthreads, on top of the
    // ones reserved for the dispatchers.
    ASSERT_EQ(NUM_THREADS, bthread_getconcurrency_by_tag(BTHREAD_TAG_DEFAULT));

    brpc::Channel channel;
    brpc::ChannelOptions copt;
    copt.timeout_ms = 3000;
    butil::EndPoint ep;
    ASSERT_EQ(0, butil::str2endpoint("127.0.0.1", RESERVE_PORT, &ep));
    ASSERT_EQ(0, channel.Init(ep, &copt));

    test::EchoService_Stub stub(&channel);
    for (int i = 0; i < 20; ++i) {
        brpc::Controller cntl;
        test::EchoRequest req;
        test::EchoResponse res;
        req.set_message("hello");
        stub.Echo(&cntl, &req, &res, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_EQ("hello", res.message());
    }

    // Previously, `Stop()`/`Join()` could not schedule their bthreads because
    // every worker was stuck in `epoll_wait`.
    StopArgs args(&server);
    pthread_t th;
    ASSERT_EQ(0, pthread_create(&th, nullptr, stop_and_join, &args));
    int64_t deadline_us = butil::gettimeofday_us() + 10 * 1000000L;
    while (!args.done.load(butil::memory_order_relaxed) &&
           butil::gettimeofday_us() < deadline_us) {
        usleep(10000);
    }
    bool done = args.done.load(butil::memory_order_relaxed);
    if (!done) {
        EXPECT_TRUE(done) << "Server::Stop()/Join() did not finish in 10s, "
                             "no worker available?";
        std::abort();
    }
    ASSERT_EQ(0, pthread_join(th, nullptr));
}
