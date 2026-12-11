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

#include <chrono>
#include <condition_variable>
#include <errno.h>
#include <functional>
#include <mutex>
#include <new>
#include <utility>
#include <thread>

#include <gtest/gtest.h>

#include "bthread/bthread.h"
#include "bthread/butex.h"
#include "bthread/task_lifecycle.h"
#include "bthread/task_group.h"
#include "bthread/task_group_inl.h"
#include "bthread/task_meta.h"
#include "butil/logging.h"
#include "bthread/unstable.h"
#include "butil/memory/scope_guard.h"

namespace {

enum MockMode {
    RETURN_TOKEN,
    RETURN_NULL_TOKEN,
    FAIL_AFTER_TOKEN,
    BLOCK_TASK_RELEASE,
    CHECK_RELEASE_TLS
};

struct MockState {
    std::mutex mutex;
    std::condition_variable condition;
    MockMode mode = RETURN_TOKEN;
    int admits = 0;
    int releases = 0;
    int active = 0;
    bool release_entered = false;
    bool allow_release = false;
    bool release_done = false;
    bthread_t exiting_tid = INVALID_BTHREAD;
    bthread_key_t release_key;
};

struct MockToken {
    MockState* state;
    bool block_release;
};

MockState g_state;

void ResetMock(MockMode mode) {
    std::lock_guard<std::mutex> lock(g_state.mutex);
    ASSERT_EQ(0, g_state.active);
    g_state.mode = mode;
    g_state.admits = 0;
    g_state.releases = 0;
    g_state.release_entered = false;
    g_state.allow_release = false;
    g_state.release_done = false;
}

int MockAdmit(bthread_keytable_pool_t*, const void*, void** output) {
    if (output == nullptr) {
        return EINVAL;
    }
    *output = nullptr;
    std::lock_guard<std::mutex> lock(g_state.mutex);
    ++g_state.admits;
    if (g_state.mode == RETURN_NULL_TOKEN) {
        return 0;
    }
    MockToken* const token = new (std::nothrow) MockToken{
        &g_state, g_state.mode == BLOCK_TASK_RELEASE};
    if (token == nullptr) {
        return ENOMEM;
    }
    ++g_state.active;
    *output = token;
    return g_state.mode == FAIL_AFTER_TOKEN ? ENOMEM : 0;
}

void MockRelease(void* opaque_token) {
    MockToken* const token = static_cast<MockToken*>(opaque_token);
    MockState* const state = token->state;
    {
        std::unique_lock<std::mutex> lock(state->mutex);
        ++state->releases;
        if (state->mode == CHECK_RELEASE_TLS) {
            EXPECT_NE(state->exiting_tid, bthread_self());
            bthread::TaskMeta* exited =
                bthread::TaskGroup::address_meta(state->exiting_tid);
            EXPECT_EQ(nullptr, exited->local_storage.keytable);
            LOG(INFO) << "Simulated logging during task lifecycle release";
            // Exercise the TLS allocation performed by logging even when the
            // configured log sink does not itself allocate a KeyTable.
            EXPECT_EQ(0, bthread_setspecific(state->release_key, state));
            EXPECT_EQ(nullptr, exited->local_storage.keytable);
            EXPECT_EQ(0, bthread_setspecific(state->release_key, nullptr));
        }
        if (token->block_release) {
            state->release_entered = true;
            state->condition.notify_all();
            // Deliberately block this native worker in the isolated test hook.
            // Production hooks are required to return without yielding.
            state->condition.wait(lock, [&] { return state->allow_release; });
        }
        --state->active;
        state->release_done = true;
        state->condition.notify_all();
    }
    delete token;
}

const bthread::TaskLifecycleHooks kMockHooks = {
    MockAdmit,
    MockRelease
};

const bthread::TaskLifecycleHooks kOtherHooks = {
    MockAdmit,
    MockRelease
};

void InstallMockHooks() {
    ASSERT_EQ(0, bthread::InstallTaskLifecycleHooks(&kMockHooks));
}

bool WaitFor(const std::function<bool()>& predicate) {
    std::unique_lock<std::mutex> lock(g_state.mutex);
    return g_state.condition.wait_for(
        lock, std::chrono::seconds(5), predicate);
}

void* DoNothing(void*) {
    return nullptr;
}

class PoolGuard {
public:
    PoolGuard() { EXPECT_EQ(0, bthread_keytable_pool_init(&_pool)); }
    ~PoolGuard() {
        EXPECT_EQ(0, bthread_keytable_pool_destroy(&_pool));
        EXPECT_EQ(0, pthread_rwlock_destroy(&_pool.rwlock));
    }

    bthread_keytable_pool_t* get() { return &_pool; }

private:
    bthread_keytable_pool_t _pool;
};

TEST(TaskLifecycleTest, installs_one_process_lifetime_hook_table) {
    EXPECT_EQ(EINVAL, bthread::InstallTaskLifecycleHooks(nullptr));
    const bthread::TaskLifecycleHooks missing_admit = {nullptr, MockRelease};
    const bthread::TaskLifecycleHooks missing_release = {MockAdmit, nullptr};
    EXPECT_EQ(EINVAL, bthread::InstallTaskLifecycleHooks(&missing_admit));
    EXPECT_EQ(EINVAL, bthread::InstallTaskLifecycleHooks(&missing_release));
    InstallMockHooks();
    EXPECT_EQ(0, bthread::InstallTaskLifecycleHooks(&kMockHooks));
    EXPECT_EQ(EBUSY, bthread::InstallTaskLifecycleHooks(&kOtherHooks));
}

TEST(TaskLifecycleTest, acquire_reset_and_scope_exit_release_once) {
    InstallMockHooks();
    ResetMock(RETURN_TOKEN);
    PoolGuard pool;
    {
        bthread::TaskLifecycle lifecycle;
        ASSERT_EQ(0, lifecycle.Acquire(pool.get(), nullptr));
        EXPECT_TRUE(lifecycle.valid());
        lifecycle.Reset();
        lifecycle.Reset();
        EXPECT_FALSE(lifecycle.valid());
    }
    std::lock_guard<std::mutex> lock(g_state.mutex);
    EXPECT_EQ(1, g_state.admits);
    EXPECT_EQ(1, g_state.releases);
    EXPECT_EQ(0, g_state.active);
}

TEST(TaskLifecycleTest, move_transfers_exactly_one_release) {
    InstallMockHooks();
    ResetMock(RETURN_TOKEN);
    PoolGuard pool;
    {
        bthread::TaskLifecycle first;
        ASSERT_EQ(0, first.Acquire(pool.get(), nullptr));
        bthread::TaskLifecycle second(std::move(first));
        EXPECT_FALSE(first.valid());
        EXPECT_TRUE(second.valid());
        bthread::TaskLifecycle third;
        third = std::move(second);
        EXPECT_FALSE(second.valid());
        EXPECT_TRUE(third.valid());
    }
    std::lock_guard<std::mutex> lock(g_state.mutex);
    EXPECT_EQ(1, g_state.admits);
    EXPECT_EQ(1, g_state.releases);
    EXPECT_EQ(0, g_state.active);
}

TEST(TaskLifecycleTest, null_token_keeps_pool_legacy) {
    InstallMockHooks();
    ResetMock(RETURN_NULL_TOKEN);
    PoolGuard pool;
    bthread::TaskLifecycle lifecycle;
    ASSERT_EQ(0, lifecycle.Acquire(pool.get(), nullptr));
    EXPECT_FALSE(lifecycle.valid());
    std::lock_guard<std::mutex> lock(g_state.mutex);
    EXPECT_EQ(1, g_state.admits);
    EXPECT_EQ(0, g_state.releases);
    EXPECT_EQ(0, g_state.active);
}

TEST(TaskLifecycleTest, failed_admission_rolls_back_returned_token) {
    InstallMockHooks();
    ResetMock(FAIL_AFTER_TOKEN);
    PoolGuard pool;
    bthread::TaskLifecycle lifecycle;
    EXPECT_EQ(ENOMEM, lifecycle.Acquire(pool.get(), nullptr));
    EXPECT_FALSE(lifecycle.valid());
    std::lock_guard<std::mutex> lock(g_state.mutex);
    EXPECT_EQ(1, g_state.admits);
    EXPECT_EQ(1, g_state.releases);
    EXPECT_EQ(0, g_state.active);
}

TEST(TaskLifecycleTest, task_start_propagates_admission_failure_and_rolls_back) {
    InstallMockHooks();
    ResetMock(FAIL_AFTER_TOKEN);
    PoolGuard pool;
    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    attr.keytable_pool = pool.get();
    bthread_t tid = 123;
    EXPECT_EQ(ENOMEM,
              bthread_start_background(&tid, &attr, DoNothing, nullptr));
    EXPECT_EQ(123UL, tid);
    std::lock_guard<std::mutex> lock(g_state.mutex);
    EXPECT_EQ(1, g_state.admits);
    EXPECT_EQ(1, g_state.releases);
    EXPECT_EQ(0, g_state.active);
}

TEST(TaskLifecycleTest, null_pool_bypasses_installed_hooks) {
    InstallMockHooks();
    ResetMock(RETURN_TOKEN);
    bthread::TaskLifecycle lifecycle;
    EXPECT_EQ(0, lifecycle.Acquire(nullptr, nullptr));
    EXPECT_FALSE(lifecycle.valid());
    std::lock_guard<std::mutex> lock(g_state.mutex);
    EXPECT_EQ(0, g_state.admits);
}

TEST(TaskLifecycleTest, task_start_with_null_pool_bypasses_hooks) {
    InstallMockHooks();
    ResetMock(RETURN_TOKEN);
    bthread_t tid = INVALID_BTHREAD;
    ASSERT_EQ(0, bthread_start_background(&tid, nullptr, DoNothing, nullptr));
    ASSERT_EQ(0, bthread_join(tid, nullptr));
    std::lock_guard<std::mutex> lock(g_state.mutex);
    EXPECT_EQ(0, g_state.admits);
    EXPECT_EQ(0, g_state.releases);
}

TEST(TaskLifecycleTest, null_function_does_not_admit_or_modify_tid) {
    InstallMockHooks();
    ResetMock(RETURN_TOKEN);
    PoolGuard pool;
    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    attr.keytable_pool = pool.get();
    bthread_t tid = 123;
    EXPECT_EQ(EINVAL, bthread_start_background(&tid, &attr, nullptr, nullptr));
    EXPECT_EQ(123UL, tid);
    EXPECT_EQ(EINVAL, bthread_start_urgent(&tid, &attr, nullptr, nullptr));
    EXPECT_EQ(123UL, tid);
    std::lock_guard<std::mutex> lock(g_state.mutex);
    EXPECT_EQ(0, g_state.admits);
    EXPECT_EQ(0, g_state.active);
}

TEST(TaskLifecycleTest, public_task_start_releases_root_lifecycle) {
    InstallMockHooks();
    ResetMock(RETURN_TOKEN);
    PoolGuard pool;
    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    attr.keytable_pool = pool.get();
    bthread_t background_tid = INVALID_BTHREAD;
    bthread_t urgent_tid = INVALID_BTHREAD;
    auto cleanup = butil::MakeScopeGuard([&] {
        if (background_tid != INVALID_BTHREAD) {
            EXPECT_EQ(0, bthread_join(background_tid, nullptr));
        }
        if (urgent_tid != INVALID_BTHREAD) {
            EXPECT_EQ(0, bthread_join(urgent_tid, nullptr));
        }
        EXPECT_TRUE(WaitFor([] { return g_state.active == 0; }));
    });
    ASSERT_EQ(0, bthread_start_background(
        &background_tid, &attr, DoNothing, nullptr));
    ASSERT_EQ(0, bthread_start_urgent(
        &urgent_tid, &attr, DoNothing, nullptr));
    ASSERT_EQ(0, bthread_join(background_tid, nullptr));
    ASSERT_EQ(0, bthread_join(urgent_tid, nullptr));
    ASSERT_TRUE(WaitFor([] { return g_state.releases == 2; }));
    std::lock_guard<std::mutex> lock(g_state.mutex);
    EXPECT_EQ(2, g_state.admits);
    EXPECT_EQ(2, g_state.releases);
    EXPECT_EQ(0, g_state.active);
}
void* RecordExitingTask(void*) {
    std::lock_guard<std::mutex> lock(g_state.mutex);
    g_state.exiting_tid = bthread_self();
    return nullptr;
}

TEST(TaskLifecycleTest, release_logging_uses_successor_tls) {
    InstallMockHooks();
    for (bool pthread_stack : {false, true}) {
        ResetMock(CHECK_RELEASE_TLS);
        PoolGuard pool;
        ASSERT_EQ(0, bthread_key_create(&g_state.release_key, nullptr));
        auto delete_key = butil::MakeScopeGuard([&] {
            EXPECT_EQ(0, bthread_key_delete(g_state.release_key));
        });
        bthread_attr_t attr = pthread_stack ?
            BTHREAD_ATTR_PTHREAD : BTHREAD_ATTR_NORMAL;
        attr.keytable_pool = pool.get();
        bthread_t tid;
        ASSERT_EQ(0, bthread_start_background(
            &tid, &attr, RecordExitingTask, nullptr));
        EXPECT_EQ(0, bthread_join(tid, nullptr));
        ASSERT_TRUE(WaitFor([] { return g_state.release_done; }));
    }
}

struct JoinWaitState {
    std::mutex mutex;
    std::condition_variable condition;
    bool allow_exit = false;
    bool joined = false;
    int join_result = -1;
    bthread_t target = INVALID_BTHREAD;
};

void* BlockUntilReleased(void* arg) {
    JoinWaitState* state = static_cast<JoinWaitState*>(arg);
    std::unique_lock<std::mutex> lock(state->mutex);
    state->condition.wait(lock, [&] { return state->allow_exit; });
    return nullptr;
}

void* JoinTarget(void* arg) {
    JoinWaitState* state = static_cast<JoinWaitState*>(arg);
    const int rc = bthread_join(state->target, nullptr);
    std::lock_guard<std::mutex> lock(state->mutex);
    state->join_result = rc;
    state->joined = true;
    state->condition.notify_all();
    return nullptr;
}

TEST(TaskLifecycleTest, join_wakes_before_task_lifecycle_release_finishes) {
    InstallMockHooks();
    ResetMock(BLOCK_TASK_RELEASE);
    PoolGuard pool;
    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    attr.keytable_pool = pool.get();
    JoinWaitState state;
    bthread_t joiner = INVALID_BTHREAD;
    auto unblock = butil::MakeScopeGuard([&] {
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            state.allow_exit = true;
            state.condition.notify_all();
        }
        {
            std::lock_guard<std::mutex> lock(g_state.mutex);
            g_state.allow_release = true;
            g_state.condition.notify_all();
        }
        if (state.target != INVALID_BTHREAD) {
            bthread_join(state.target, nullptr);
            WaitFor([] { return g_state.release_done; });
        }
        if (joiner != INVALID_BTHREAD) {
            bthread_join(joiner, nullptr);
        }
    });

    ASSERT_EQ(0, bthread_start_background(
        &state.target, &attr, BlockUntilReleased, &state));
    // A pthread-stack joiner can run independently while the release hook
    // deliberately blocks the worker executing the exit callback.
    const bthread_attr_t joiner_attr = BTHREAD_ATTR_PTHREAD;
    ASSERT_EQ(0, bthread_start_background(
        &joiner, &joiner_attr, JoinTarget, &state));
    bthread::TaskMeta* target_meta = bthread::TaskGroup::address_meta(state.target);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    // A successful wake proves join() entered the target's butex wait.
    // Its version is unchanged, so join() will wait again after this wake.
    int woken = 0;
    while ((woken = bthread::butex_wake(target_meta->version_butex)) == 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    ASSERT_EQ(1, woken);
    // Allow the joiner to re-enter the wait before releasing the target.
    // There is no public non-destructive queue inspection API, so this does
    // not deterministically prove the joiner has requeued.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.allow_exit = true;
        state.condition.notify_all();
    }
    ASSERT_TRUE(WaitFor([] { return g_state.release_entered; }));

    // The release hook is reached only after the task version was published
    // and joiners were woken. The task id is already dead although its opaque
    // lifecycle token is deliberately still held by the hook.
    bthread_attr_t dead_attr;
    EXPECT_NE(0, bthread_getattr(state.target, &dead_attr));
    {
        std::unique_lock<std::mutex> lock(state.mutex);
        ASSERT_TRUE(state.condition.wait_for(lock, std::chrono::seconds(5),
                                             [&] { return state.joined; }));
        EXPECT_EQ(0, state.join_result);
    }
    {
        std::lock_guard<std::mutex> lock(g_state.mutex);
        EXPECT_EQ(1, g_state.active);
        EXPECT_FALSE(g_state.release_done);
    }

    {
        std::lock_guard<std::mutex> lock(g_state.mutex);
        g_state.allow_release = true;
        g_state.condition.notify_all();
    }
    ASSERT_TRUE(WaitFor([] { return g_state.release_done; }));
    std::lock_guard<std::mutex> lock(g_state.mutex);
    EXPECT_EQ(0, g_state.active);
}

}  // namespace
