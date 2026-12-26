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

#include <gflags/gflags.h>
#include <gtest/gtest.h>
#include "butil/scoped_lock.h"
#include "bthread/bthread.h"
#include "bthread/condition_variable.h"
#include "bthread/countdown_event.h"
#include "bthread/mutex.h"
#include "bthread/task_group.h"
#include "bthread/task_meta.h"

DECLARE_int32(task_group_ntags);

namespace bthread {
extern TaskControl* g_task_control;
}

int main(int argc, char* argv[]) {
    FLAGS_task_group_ntags = 3;
    testing::InitGoogleTest(&argc, argv);
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true);
    return RUN_ALL_TESTS();
}

namespace {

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

void* wait_on_butex(void* arg) {
    bthread::butex_wait(static_cast<int*>(arg), 0, nullptr);
    return nullptr;
}

// Sum the deferred wakeups of every TaskGroup sharing tag 2.
int64_t pending_nosignal_on_tag(bthread::TaskControl* control) {
    const size_t ngroup =
        control->tag_ngroup(2).load(butil::memory_order_acquire);
    int64_t pending = 0;
    for (size_t i = 0; i < ngroup; ++i) {
        bthread::TaskGroup* group = control->tag_group(2)[i];
        BAIDU_SCOPED_LOCK(group->_remote_rq._mutex);
        pending += group->_remote_num_nosignal;
    }
    return pending;
}

TEST(BthreadButexMultiTest, butex_wake_all_flushes_each_task_group) {
    const int kWaiterCount = 32;
    // The head waiter of butex_wake_n() is woken with a signal, which also
    // resets the pending counter of the TaskGroup it landed in.  That can hide
    // a missed flush in a single round, so repeat the scenario.
    const int kRounds = 8;
    for (int round = 0; round < kRounds; ++round) {
        SCOPED_TRACE(round);
        int* butex = bthread::butex_create_checked<int>();
        ASSERT_NE(nullptr, butex);
        *butex = 0;

        std::vector<bthread_t> tids(kWaiterCount);
        for (int i = 0; i < kWaiterCount; ++i) {
            bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
            attr.tag = 2;
            ASSERT_EQ(0, bthread_start_background(&tids[i], &attr,
                                                  wait_on_butex, butex));
        }
        for (bthread_t tid : tids) {
            ASSERT_NO_FATAL_FAILURE(WaitForWaiter(tid));
        }
        bthread::TaskControl* control = bthread::g_task_control;
        ASSERT_NE(nullptr, control);
        ASSERT_GT(control->tag_ngroup(2).load(butil::memory_order_acquire), 1u)
            << "need multiple task groups on tag 2";

        // WaitForWaiter observes current_waiter, which is published before
        // wait_for_butex() links the waiter into the butex list.  Wake with a
        // deadline loop instead of a fixed sleep so late registration is
        // retried.  A non-worker caller can select waiters from several
        // TaskGroups that share a tag.
        int nwoken = 0;
        int64_t deadline = butil::cpuwide_time_us() + 5000000L;
        while (nwoken < kWaiterCount) {
            const int rc = bthread::butex_wake_all(butex, false);
            ASSERT_GE(rc, 0);
            nwoken += rc;
            EXPECT_EQ(0, pending_nosignal_on_tag(control));
            if (nwoken < kWaiterCount) {
                ASSERT_LT(butil::cpuwide_time_us(), deadline)
                    << "Timed out waiting for all waiters to register";
                bthread_usleep(1000);
            }
        }
        ASSERT_EQ(kWaiterCount, nwoken);

        for (bthread_t tid : tids) {
            ASSERT_EQ(0, bthread_join(tid, nullptr));
        }
        bthread::butex_destroy(butex);
    }
}

TEST(BthreadButexMultiTest, butex_wake_except_flushes_each_task_group) {
    int* butex = bthread::butex_create_checked<int>();
    ASSERT_NE(nullptr, butex);
    *butex = 0;

    const int kWaiterCount = 32;
    std::vector<bthread_t> tids(kWaiterCount);
    for (int i = 0; i < kWaiterCount; ++i) {
        bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
        attr.tag = 2;
        ASSERT_EQ(0, bthread_start_background(&tids[i], &attr, wait_on_butex, butex));
    }
    for (bthread_t tid : tids) {
        ASSERT_NO_FATAL_FAILURE(WaitForWaiter(tid));
    }
    bthread::TaskControl* control = bthread::g_task_control;
    ASSERT_NE(nullptr, control);
    ASSERT_GT(control->tag_ngroup(2).load(butil::memory_order_acquire), 1u)
        << "need multiple task groups on tag 2";

    // Leave one waiter in the queue and wake the others through a separately
    // modified batched path.
    const bthread_t excluded = tids[0];
    int nwoken = 0;
    int64_t deadline = butil::cpuwide_time_us() + 5000000L;
    while (nwoken < kWaiterCount - 1) {
        const int rc = bthread::butex_wake_except(butex, excluded);
        ASSERT_GE(rc, 0);
        nwoken += rc;
        EXPECT_EQ(0, pending_nosignal_on_tag(control));
        if (nwoken < kWaiterCount - 1) {
            ASSERT_LT(butil::cpuwide_time_us(), deadline)
                << "Timed out waiting for all waiters to register";
            bthread_usleep(1000);
        }
    }
    ASSERT_EQ(kWaiterCount - 1, nwoken);
    ASSERT_NE(nullptr,
              bthread::TaskGroup::address_meta(excluded)
                  ->current_waiter.load(butil::memory_order_acquire));
    ASSERT_EQ(1, bthread::butex_wake(butex));

    for (bthread_t tid : tids) {
        ASSERT_EQ(0, bthread_join(tid, nullptr));
    }
    bthread::butex_destroy(butex);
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
