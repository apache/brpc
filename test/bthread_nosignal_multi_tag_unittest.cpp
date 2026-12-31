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
#include <thread>
#include <gflags/gflags.h>
#include <gtest/gtest.h>
#include "bthread/bthread.h"
#include "bthread/countdown_event.h"
#include "bthread/task_group.h"
#include "bthread/unstable.h"

DECLARE_int32(task_group_ntags);

int main(int argc, char* argv[]) {
    FLAGS_task_group_ntags = 4;
    testing::InitGoogleTest(&argc, argv);
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true);
    return RUN_ALL_TESTS();
}

namespace bthread {
extern TaskControl* g_task_control;
}

namespace {

struct NosignalTask {
    explicit NosignalTask(bthread_tag_t tag) : tag(tag) {}

    static void* run(void* arg) {
        auto* task = static_cast<NosignalTask*>(arg);
        EXPECT_EQ(task->tag, bthread_self_tag());
        task->done.signal();
        return nullptr;
    }

    void start(bool urgent = false) {
        bthread_attr_t attr = BTHREAD_ATTR_NORMAL | BTHREAD_NOSIGNAL;
        attr.tag = tag;
        auto start_fn = urgent ? bthread_start_urgent : bthread_start_background;
        ASSERT_EQ(0, start_fn(&tid, &attr, run, this));
    }

    void join() {
        ASSERT_NE(0u, tid);
        int rc = done.timed_wait(butil::seconds_from_now(2));
        EXPECT_EQ(0, rc);
        if (rc != 0) {
            // Allow cleanup even if the notification was missed.
            bthread::g_task_control->signal_task(1, tag);
        }
        EXPECT_EQ(0, bthread_join(tid, nullptr));
    }

    const bthread_tag_t tag;
    bthread_t tid = 0;
    bthread::CountdownEvent done;
};

void RunOnWorker(void* (*fn)(void*), void* arg = nullptr,
                 const bthread_attr_t* attr = nullptr) {
    bthread_t tid;
    ASSERT_EQ(0, bthread_start_background(&tid, attr, fn, arg));
    ASSERT_EQ(0, bthread_join(tid, nullptr));
}

TEST(BthreadMultiTagNosignalTest, flush_local_and_remote_nosignal_tasks) {
    RunOnWorker([](void*) -> void* {
        NosignalTask local(0), remote(1);
        local.start();
        remote.start();
        // A worker may steal a child even without a notification.
        auto* control = bthread::g_task_control;
        int64_t before = control->get_cumulated_signal_count();
        bthread_flush();
        EXPECT_EQ(2, control->get_cumulated_signal_count() - before);
        local.join();
        remote.join();
        return nullptr;
    });
}

void* submit_multiple_tags(void*) {
    bthread_attr_t attr = BTHREAD_ATTR_NORMAL | BTHREAD_NOSIGNAL;
    attr.tag = 2;
    bthread_t unused;
    EXPECT_EQ(EINVAL, bthread_start_background(&unused, &attr, nullptr, nullptr));
    EXPECT_EQ(nullptr, bthread::tls_remote_task_batch().find(attr.tag));

    NosignalTask first(1), second(2), repeated(1), third(3);
    auto* control = bthread::g_task_control;
    int64_t before = control->get_cumulated_signal_count();
    first.start();
    auto* first_target = bthread::tls_remote_task_batch().find(1);
    EXPECT_NE(nullptr, first_target);
    second.start(true);
    repeated.start();
    // A third remote tag grows the batch on both workers and non-workers.
    third.start();
    EXPECT_EQ(first_target, bthread::tls_remote_task_batch().find(1));
    EXPECT_NE(nullptr, bthread::tls_remote_task_batch().find(2));
    EXPECT_NE(nullptr, bthread::tls_remote_task_batch().find(3));
    EXPECT_EQ(before, control->get_cumulated_signal_count());
    bthread_flush();
    EXPECT_EQ(nullptr, bthread::tls_remote_task_batch().find(1));
    EXPECT_EQ(nullptr, bthread::tls_remote_task_batch().find(2));
    EXPECT_EQ(nullptr, bthread::tls_remote_task_batch().find(3));
    EXPECT_EQ(4, control->get_cumulated_signal_count() - before);
    bthread_flush();
    EXPECT_EQ(4, control->get_cumulated_signal_count() - before);
    first.join();
    second.join();
    repeated.join();
    third.join();
    return nullptr;
}

TEST(BthreadMultiTagNosignalTest, flush_multiple_remote_tags) {
    RunOnWorker(submit_multiple_tags);
    submit_multiple_tags(nullptr);
}

TEST(BthreadMultiTagNosignalTest, switching_tasks_does_not_flush_remote_batch) {
    RunOnWorker([](void*) -> void* {
        NosignalTask remote(1);
        remote.start();
        // An urgent child starts on the submitting pthread, even if the
        // parent later resumes on a different worker.
        auto flush_on_same_worker = [](void*) -> void* {
            auto* control = bthread::g_task_control;
            int64_t before = control->get_cumulated_signal_count();
            bthread_flush();
            EXPECT_EQ(1, control->get_cumulated_signal_count() - before);
            return nullptr;
        };
        bthread_t child;
        int rc = bthread_start_urgent(&child, nullptr, flush_on_same_worker, nullptr);
        EXPECT_EQ(0, rc);
        if (rc == 0) {
            EXPECT_EQ(0, bthread_join(child, nullptr));
        } else {
            bthread_flush();
        }
        remote.join();
        return nullptr;
    });
}

TEST(BthreadMultiTagNosignalTest, pthread_stack_wait_does_not_flush_remote_batch) {
    RunOnWorker([](void*) -> void* {
        NosignalTask remote(1);
        remote.start();
        bthread::CountdownEvent event;
        EXPECT_EQ(ETIMEDOUT, event.timed_wait(butil::milliseconds_from_now(1)));
        auto* control = bthread::g_task_control;
        int64_t before = control->get_cumulated_signal_count();
        bthread_flush();
        EXPECT_EQ(1, control->get_cumulated_signal_count() - before);
        remote.join();
        return nullptr;
    }, nullptr, &BTHREAD_ATTR_PTHREAD);
}

TEST(BthreadMultiTagNosignalTest, concurrent_remote_nosignal_producers) {
    auto produce = [](void*) -> void* {
        for (int i = 0; i < 100; ++i) {
            NosignalTask first(1), second(2);
            first.start();
            second.start(true);
            bthread_flush();
            first.join();
            second.join();
        }
        return nullptr;
    };
    std::thread producers[4];
    for (auto& producer : producers) {
        producer = std::thread(produce, nullptr);
    }
    RunOnWorker(produce);
    for (auto& producer : producers) {
        producer.join();
    }
}

}  // namespace
