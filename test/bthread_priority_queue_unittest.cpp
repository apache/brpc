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
#include <atomic>
#include <vector>
#include <set>
#include <mutex>
#include <sched.h>
#include <thread>
#include <unistd.h>
#include "butil/compiler_specific.h"
#include "bthread/bthread.h"
#include "bthread/task_group.h"

namespace {

// Counter incremented by priority bthreads to verify execution
std::atomic<int> g_priority_count(0);
// Mutex + set for collecting executed tids to verify no loss
std::mutex g_tid_mutex;
std::set<int> g_executed_ids;

void reset_globals() {
    g_priority_count.store(0);
    std::lock_guard<std::mutex> lk(g_tid_mutex);
    g_executed_ids.clear();
}

struct TaskArg {
    int id;
};

void* priority_task_fn(void* arg) {
    TaskArg* ta = static_cast<TaskArg*>(arg);
    g_priority_count.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(g_tid_mutex);
        g_executed_ids.insert(ta->id);
    }
    delete ta;
    return nullptr;
}

void* normal_task_fn(void* /*arg*/) {
    // Just a normal task that does nothing, used as a filler
    bthread_usleep(1000);
    return nullptr;
}

class PriorityQueueTest : public ::testing::Test {
protected:
    static void SetUpTestSuite() {
        google::SetCommandLineOption("enable_bthread_priority_queue", "true");
        google::SetCommandLineOption("event_dispatcher_num", "4");
    }
    void SetUp() override {
        reset_globals();
    }
};

template <int Expected>
void submit_priority_checks(std::vector<bthread_t>* children) {
    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    attr.tag = BTHREAD_TAG_DEFAULT;
    auto check = [](void*) -> void* {
        const auto* meta = bthread::tls_task_group()->current_task();
        EXPECT_EQ(Expected, meta->priority_index);
        return nullptr;
    };
    for (auto start : {bthread_start_background, bthread_start_urgent}) {
        bthread_t tid;
        ASSERT_EQ(0, start(&tid, &attr, check, nullptr));
        children->push_back(tid);
    }
}

void submit_from_pthread_and_other_tag(std::vector<bthread_t>* children) {
    submit_priority_checks<-1>(children);

    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    attr.tag = 1;
    bthread_t tid;
    ASSERT_EQ(0, bthread_start_background(&tid, &attr, [](void* arg) -> void* {
        bthread::tls_task_group()->current_task()->priority_index = 2;
        // Leave a TaskMeta with priority_index 2 for the remote submission to reuse.
        bthread_t local = INVALID_BTHREAD;
        EXPECT_EQ(0, bthread_start_background(&local, nullptr,
                                              [](void*) -> void* { return nullptr; }, nullptr));
        EXPECT_EQ(0, bthread_join(local, nullptr));
        submit_priority_checks<-1>(static_cast<std::vector<bthread_t>*>(arg));
        return nullptr;
    }, children));
    ASSERT_EQ(0, bthread_join(tid, nullptr));
}

void check_priority_inheritance() {
    FLAGS_task_group_ntags = BTHREAD_MIN_CONCURRENCY;
    ASSERT_EQ(0, bthread_setconcurrency(BTHREAD_MIN_CONCURRENCY));
    bthread_t parent;
    ASSERT_EQ(0, bthread_start_background(&parent, nullptr, [](void*) -> void* {
        EXPECT_EQ(1, bthread_getconcurrency_by_tag(BTHREAD_TAG_DEFAULT));
        bthread::tls_task_group()->current_task()->priority_index = 1;
        std::vector<bthread_t> children;
        // A native join keeps tag 0's only worker on this task until both
        // remote producers have submitted their children.
        std::thread(submit_from_pthread_and_other_tag, &children).join();
        submit_priority_checks<1>(&children);
        for (bthread_t child : children) {
            EXPECT_EQ(0, bthread_join(child, nullptr));
        }
        return nullptr;
    }, nullptr));
    ASSERT_EQ(0, bthread_join(parent, nullptr));
}

TEST_F(PriorityQueueTest, only_local_children_inherit_priority_index) {
    // Re-exec with a fresh scheduler so each tag has exactly one worker.
#ifdef GTEST_FLAG_SET
    GTEST_FLAG_SET(death_test_style, "threadsafe");
#else
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
#endif
    ASSERT_EXIT({
        alarm(10);
        check_priority_inheritance();
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

// Test 1: End-to-end priority task submission and execution.
// Multiple producers submit priority tasks, verify all tasks are executed.
TEST_F(PriorityQueueTest, e2e_priority_tasks_all_executed) {
    const int N = 200;

    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    attr.flags |= BTHREAD_GLOBAL_PRIORITY;

    std::vector<bthread_t> tids(N);
    for (int i = 0; i < N; ++i) {
        TaskArg* arg = new TaskArg{i};
        ASSERT_EQ(0, bthread_start_background(&tids[i], &attr,
                                               priority_task_fn, arg));
    }

    for (int i = 0; i < N; ++i) {
        bthread_join(tids[i], nullptr);
    }

    ASSERT_EQ(N, g_priority_count.load());
    std::lock_guard<std::mutex> lk(g_tid_mutex);
    ASSERT_EQ((size_t)N, g_executed_ids.size());
    for (int i = 0; i < N; ++i) {
        ASSERT_TRUE(g_executed_ids.count(i)) << "Missing task id=" << i;
    }
}

// Test 2: Mix of priority and normal tasks, all complete correctly.
TEST_F(PriorityQueueTest, mixed_priority_and_normal_tasks) {
    const int N_PRIORITY = 100;
    const int N_NORMAL = 100;

    bthread_attr_t priority_attr = BTHREAD_ATTR_NORMAL;
    priority_attr.flags |= BTHREAD_GLOBAL_PRIORITY;

    std::vector<bthread_t> tids;
    tids.reserve(N_PRIORITY + N_NORMAL);

    for (int i = 0; i < N_PRIORITY + N_NORMAL; ++i) {
        bthread_t tid;
        if (i % 2 == 0 && (i / 2) < N_PRIORITY) {
            TaskArg* arg = new TaskArg{i / 2};
            ASSERT_EQ(0, bthread_start_background(&tid, &priority_attr,
                                                   priority_task_fn, arg));
        } else {
            ASSERT_EQ(0, bthread_start_background(&tid, nullptr,
                                                   normal_task_fn, nullptr));
        }
        tids.push_back(tid);
    }

    for (auto tid : tids) {
        bthread_join(tid, nullptr);
    }

    ASSERT_EQ(N_PRIORITY, g_priority_count.load());
}

// Test 3: start_foreground (bthread_start_urgent) with GLOBAL_PRIORITY.
// Simulates ED calling StartInputEvent: ED bthread calls start_urgent,
// gets preempted into PQ via priority_to_run, child runs and ends,
// ending_sched steals ED from PQ to resume.
TEST_F(PriorityQueueTest, start_foreground_priority_to_run) {
    const int N = 200;

    struct EDSimArg {
        int n_tasks;
        int error_code;
    };
    EDSimArg ed_arg{N, 0};

    auto ed_fn = [](void* arg) -> void* {
        EDSimArg* ea = static_cast<EDSimArg*>(arg);
        bthread::TaskMeta* meta =
            bthread::TaskGroup::address_meta(bthread_self());
        meta->priority_index = 0;

        std::vector<bthread_t> children;
        children.reserve(ea->n_tasks);
        for (int i = 0; i < ea->n_tasks; ++i) {
            TaskArg* ta = new TaskArg{i};
            bthread_t child;
            int rc = bthread_start_urgent(&child, nullptr, priority_task_fn, ta);
            if (rc != 0) {
                delete ta;
                ea->error_code = rc;
                break;
            }
            children.push_back(child);
        }
        for (auto child : children) {
            bthread_join(child, nullptr);
        }
        return nullptr;
    };

    bthread_attr_t priority_attr = BTHREAD_ATTR_NORMAL;
    priority_attr.flags |= BTHREAD_GLOBAL_PRIORITY;

    bthread_t ed_tid;
    ASSERT_EQ(0, bthread_start_background(&ed_tid, &priority_attr,
                                           ed_fn, &ed_arg));
    ASSERT_EQ(0, bthread_join(ed_tid, nullptr));
    ASSERT_EQ(0, ed_arg.error_code);

    ASSERT_EQ(N, g_priority_count.load());
    std::lock_guard<std::mutex> lk(g_tid_mutex);
    ASSERT_EQ((size_t)N, g_executed_ids.size());
}

// Test 4: Multiple ED-like bthreads concurrently calling start_urgent.
// Verifies PQ correctness under concurrent preemption from multiple EDs.
TEST_F(PriorityQueueTest, multiple_eds_concurrent_preempt) {
    const int NUM_EDS = 4;
    const int TASKS_PER_ED = 50;
    const int TOTAL = NUM_EDS * TASKS_PER_ED;
    std::atomic<int> resume_count(0);

    struct EDArg {
        int ed_index;
        int n_children;
        std::atomic<int>* resume_count;
        int error_code;
    };

    auto ed_fn = [](void* arg) -> void* {
        EDArg* ea = static_cast<EDArg*>(arg);
        bthread::TaskMeta* meta =
            bthread::TaskGroup::address_meta(bthread_self());
        meta->priority_index = ea->ed_index;

        std::vector<bthread_t> children;
        children.reserve(ea->n_children);
        for (int i = 0; i < ea->n_children; ++i) {
            int id = ea->ed_index * ea->n_children + i;
            TaskArg* ta = new TaskArg{id};
            bthread_t child;
            const int rc = bthread_start_urgent(
                &child, nullptr, priority_task_fn, ta);
            if (rc != 0) {
                delete ta;
                ea->error_code = rc;
                break;
            }
            children.push_back(child);
            ea->resume_count->fetch_add(1, std::memory_order_relaxed);
        }
        for (auto c : children) {
            bthread_join(c, nullptr);
        }
        return nullptr;
    };

    bthread_attr_t priority_attr = BTHREAD_ATTR_NORMAL;
    priority_attr.flags |= BTHREAD_GLOBAL_PRIORITY;

    std::vector<EDArg> ed_args(NUM_EDS);
    std::vector<bthread_t> ed_tids(NUM_EDS);
    for (int i = 0; i < NUM_EDS; ++i) {
        ed_args[i] = {i, TASKS_PER_ED, &resume_count, 0};
        ASSERT_EQ(0, bthread_start_background(&ed_tids[i], &priority_attr,
                                               ed_fn, &ed_args[i]));
    }

    for (int i = 0; i < NUM_EDS; ++i) {
        ASSERT_EQ(0, bthread_join(ed_tids[i], nullptr));
        ASSERT_EQ(0, ed_args[i].error_code);
    }

    ASSERT_EQ(TOTAL, g_priority_count.load());
    ASSERT_EQ(TOTAL, resume_count.load());
    std::lock_guard<std::mutex> lk(g_tid_mutex);
    ASSERT_EQ((size_t)TOTAL, g_executed_ids.size());
}

// Reuse the frames left by bthread_start_urgent instead of leaving the
// scheduler's on-stack ReadyToRunArgs intact after the parent resumes.
NOINLINE void reuse_stack_after_start_urgent() {
    // Keep these stack writes observable in optimized builds.
    volatile bthread_tag_t tags[256];
    for (volatile bthread_tag_t& tag : tags) {
        tag = BTHREAD_TAG_INVALID;
    }
}

// A stolen priority parent can return from start_urgent and reuse its stack
// while the child worker is still finishing priority_to_run. Do this on every
// urgent start, then retire the parents before joining their children.
TEST_F(PriorityQueueTest, parent_stack_reused_after_priority_preemption) {
    const int NUM_EDS = 4;
    const int TASKS_PER_ED = 500;
    const int TOTAL = NUM_EDS * TASKS_PER_ED;
    struct EDArg {
        int ed_index;
        std::vector<bthread_t> children;
        int error_code;
    };

    auto ed_fn = [](void* arg) -> void* {
        auto ea = static_cast<EDArg*>(arg);
        bthread::TaskGroup::address_meta(bthread_self())->priority_index = ea->ed_index;
        for (size_t i = 0; i < ea->children.size(); ++i) {
            std::unique_ptr<TaskArg> ta(new TaskArg{
                ea->ed_index * static_cast<int>(ea->children.size()) + static_cast<int>(i)});
            ea->error_code = bthread_start_urgent(&ea->children[i], nullptr,
                                                  priority_task_fn, ta.get());
            if (ea->error_code != 0) {
                ea->children[i] = 0;
                break;
            }
            ta.release();
            reuse_stack_after_start_urgent();
        }
        return nullptr;
    };

    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    attr.flags |= BTHREAD_GLOBAL_PRIORITY;
    EDArg args[NUM_EDS];
    bthread_t parents[NUM_EDS];
    int started = 0;
    for (int i = 0; i < NUM_EDS; ++i) {
        args[i] = {i, std::vector<bthread_t>(TASKS_PER_ED), 0};
        int rc = bthread_start_background(&parents[i], &attr, ed_fn, &args[i]);
        EXPECT_EQ(0, rc);
        if (rc != 0) {
            break;
        }
        ++started;
    }
    // Join all started tasks before assertions can leave their arguments
    // out of scope, including when a task could not be created.
    for (int i = 0; i < started; ++i) {
        EXPECT_EQ(0, bthread_join(parents[i], nullptr));
        EXPECT_EQ(0, args[i].error_code);
        for (auto child : args[i].children) {
            if (child != 0) {
                EXPECT_EQ(0, bthread_join(child, nullptr));
            }
        }
    }

    ASSERT_EQ(TOTAL, g_priority_count.load());
    std::lock_guard<std::mutex> lk(g_tid_mutex);
    ASSERT_EQ((size_t)TOTAL, g_executed_ids.size());
}

} // namespace
