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

#include <thread>
#include <gflags/gflags.h>
#include <gtest/gtest.h>
#include "bthread/bthread.h"
#include "bthread/condition_variable.h"
#include "bthread/countdown_event.h"
#include "bthread/mutex.h"
#include "bthread/task_group.h"
#include "bthread/task_meta.h"
#include "bthread/unstable.h"

DECLARE_int32(task_group_ntags);

int main(int argc, char* argv[]) {
    FLAGS_task_group_ntags = 3;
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

TEST(BthreadButexMultiTest, flush_local_and_remote_nosignal_tasks) {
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

    NosignalTask first(1), second(2), third(1), fourth(0);
    auto* control = bthread::g_task_control;
    int64_t before = control->get_cumulated_signal_count();
    first.start();
    auto* first_target = bthread::tls_remote_task_batch().find(1);
    EXPECT_NE(nullptr, first_target);
    second.start(true);
    third.start();
    // On a non-worker, tag 0 is the third remote tag and grows the vector.
    fourth.start();
    EXPECT_EQ(first_target, bthread::tls_remote_task_batch().find(1));
    EXPECT_NE(nullptr, bthread::tls_remote_task_batch().find(2));
    if (!bthread::tls_task_group()) {
        EXPECT_NE(nullptr, bthread::tls_remote_task_batch().find(0));
    }
    EXPECT_EQ(before, control->get_cumulated_signal_count());
    bthread_flush();
    EXPECT_EQ(nullptr, bthread::tls_remote_task_batch().find(0));
    EXPECT_EQ(nullptr, bthread::tls_remote_task_batch().find(1));
    EXPECT_EQ(nullptr, bthread::tls_remote_task_batch().find(2));
    EXPECT_EQ(4, control->get_cumulated_signal_count() - before);
    bthread_flush();
    EXPECT_EQ(4, control->get_cumulated_signal_count() - before);
    first.join();
    second.join();
    third.join();
    fourth.join();
    return nullptr;
}

TEST(BthreadButexMultiTest, flush_multiple_remote_tags) {
    RunOnWorker(submit_multiple_tags);
    submit_multiple_tags(nullptr);
}

TEST(BthreadButexMultiTest, switching_tasks_does_not_flush_remote_batch) {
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

TEST(BthreadButexMultiTest, pthread_stack_wait_does_not_flush_remote_batch) {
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

TEST(BthreadButexMultiTest, concurrent_remote_nosignal_producers) {
    std::thread producers[4];
    for (auto& producer : producers) {
        producer = std::thread([] {
            for (int i = 0; i < 100; ++i) {
                NosignalTask task(1);
                task.start();
                bthread_flush();
                task.join();
            }
        });
    }
    for (auto& producer : producers) {
        producer.join();
    }
}

// Observe registration, not just arrival immediately before a blocking call.
void WaitForWaiter(bthread_t tid) {
    auto* meta = bthread::TaskGroup::address_meta(tid);
    int64_t deadline = butil::cpuwide_time_us() + 5000000L;
    while (meta->current_waiter.load(butil::memory_order_acquire) == nullptr &&
           butil::cpuwide_time_us() < deadline) {
        bthread_usleep(1000);
    }
    ASSERT_NE(nullptr, meta->current_waiter.load(butil::memory_order_acquire));
}

std::vector<bthread_tag_t> butex_wake_return;

void* butex_wake_func(void* arg) {
    auto mutex = static_cast<bthread::Mutex*>(arg);
    butex_wake_return.push_back(bthread_self_tag());
    mutex->lock();
    butex_wake_return.push_back(bthread_self_tag());
    mutex->unlock();
    return nullptr;
}

TEST(BthreadButexMultiTest, butex_wake) {
    butex_wake_return.clear();
    bthread::Mutex mutex;
    mutex.lock();
    bthread_t tid1;
    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    attr.tag = 1;
    ASSERT_EQ(0, bthread_start_urgent(&tid1, &attr, butex_wake_func, &mutex));
    ASSERT_NO_FATAL_FAILURE(WaitForWaiter(tid1));
    mutex.unlock();
    bthread_join(tid1, nullptr);
    ASSERT_EQ(2ul, butex_wake_return.size());
    ASSERT_EQ(1, butex_wake_return[0]);
    ASSERT_EQ(1, butex_wake_return[1]);
}

std::vector<bthread_tag_t> butex_wake_all_return1;
std::vector<bthread_tag_t> butex_wake_all_return2;

struct ButexWakeAllArgs {
    bthread::CountdownEvent* ev;
    bthread::CountdownEvent* ack;
};

void* butex_wake_all_func1(void* arg) {
    auto p = static_cast<ButexWakeAllArgs*>(arg);
    auto ev = p->ev;
    auto ack = p->ack;
    butex_wake_all_return1.push_back(bthread_self_tag());
    ack->signal();
    ev->wait();
    butex_wake_all_return1.push_back(bthread_self_tag());
    return nullptr;
}

void* butex_wake_all_func2(void* arg) {
    auto p = static_cast<ButexWakeAllArgs*>(arg);
    auto ev = p->ev;
    auto ack = p->ack;
    butex_wake_all_return2.push_back(bthread_self_tag());
    ack->signal();
    ev->wait();
    butex_wake_all_return2.push_back(bthread_self_tag());
    return nullptr;
}

TEST(BthreadButexMultiTest, butex_wake_all) {
    butex_wake_all_return1.clear();
    butex_wake_all_return2.clear();
    bthread::CountdownEvent ev(2);
    bthread::CountdownEvent ack(2);
    ButexWakeAllArgs args{&ev, &ack};
    bthread_t tid1, tid2;
    bthread_attr_t attr1 = BTHREAD_ATTR_NORMAL;
    attr1.tag = 1;
    bthread_start_background(&tid1, &attr1, butex_wake_all_func1, &args);
    bthread_attr_t attr2 = BTHREAD_ATTR_NORMAL;
    attr2.tag = 2;
    bthread_start_background(&tid2, &attr2, butex_wake_all_func2, &args);
    ack.wait();
    ASSERT_NO_FATAL_FAILURE(WaitForWaiter(tid1));
    ASSERT_NO_FATAL_FAILURE(WaitForWaiter(tid2));
    ev.signal(2);
    bthread_join(tid1, nullptr);
    bthread_join(tid2, nullptr);
    ASSERT_EQ(2ul, butex_wake_all_return1.size());
    ASSERT_EQ(2ul, butex_wake_all_return2.size());
    ASSERT_EQ(1, butex_wake_all_return1[0]);
    ASSERT_EQ(1, butex_wake_all_return1[1]);
    ASSERT_EQ(2, butex_wake_all_return2[0]);
    ASSERT_EQ(2, butex_wake_all_return2[1]);
}

std::vector<bthread_tag_t> butex_requeue_return1;
std::vector<bthread_tag_t> butex_requeue_return2;

struct ButexRequeueArgs {
    bthread::Mutex* mutex;
    bthread::ConditionVariable* cond;
    bthread::CountdownEvent* ack;
};

void* butex_requeue_func1(void* arg) {
    auto p = static_cast<ButexRequeueArgs*>(arg);
    auto mutex = p->mutex;
    auto cond = p->cond;
    auto ack = p->ack;
    butex_requeue_return1.push_back(bthread_self_tag());
    std::unique_lock<bthread::Mutex> lk(*mutex);
    ack->signal();
    cond->wait(lk);
    butex_requeue_return1.push_back(bthread_self_tag());
    return nullptr;
}

void* butex_requeue_func2(void* arg) {
    auto p = static_cast<ButexRequeueArgs*>(arg);
    auto mutex = p->mutex;
    auto cond = p->cond;
    auto ack = p->ack;
    butex_requeue_return2.push_back(bthread_self_tag());
    std::unique_lock<bthread::Mutex> lk(*mutex);
    ack->signal();
    cond->wait(lk);
    butex_requeue_return2.push_back(bthread_self_tag());
    return nullptr;
}

TEST(BthreadButexMultiTest, butex_requeue) {
    butex_requeue_return1.clear();
    butex_requeue_return2.clear();
    bthread::Mutex mutex;
    bthread::ConditionVariable cond;
    bthread::CountdownEvent ack(2);
    ButexRequeueArgs args{&mutex, &cond, &ack};

    bthread_t tid1, tid2;
    bthread_attr_t attr1 = BTHREAD_ATTR_NORMAL;
    attr1.tag = 1;
    bthread_start_background(&tid1, &attr1, butex_requeue_func1, &args);
    bthread_attr_t attr2 = BTHREAD_ATTR_NORMAL;
    attr2.tag = 2;
    bthread_start_background(&tid2, &attr2, butex_requeue_func2, &args);
    ack.wait();
    ASSERT_NO_FATAL_FAILURE(WaitForWaiter(tid1));
    ASSERT_NO_FATAL_FAILURE(WaitForWaiter(tid2));
    {
        std::unique_lock<bthread::Mutex> lk(mutex);
        cond.notify_all();
    }
    {
        std::unique_lock<bthread::Mutex> lk(mutex);
        cond.notify_all();
    }
    bthread_join(tid1, nullptr);
    bthread_join(tid2, nullptr);
    ASSERT_EQ(2ul, butex_requeue_return1.size());
    ASSERT_EQ(2ul, butex_requeue_return2.size());
    ASSERT_EQ(1, butex_requeue_return1[0]);
    ASSERT_EQ(1, butex_requeue_return1[1]);
    ASSERT_EQ(2, butex_requeue_return2[0]);
    ASSERT_EQ(2, butex_requeue_return2[1]);
}

}  // namespace
