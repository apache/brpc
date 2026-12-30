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
#if BRPC_WITH_RDMA
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <deque>
#include <functional>
#include <mutex>
#include <sstream>
#include <thread>
#include <gflags/gflags.h>
#include "bthread/bthread.h"
#include "bthread/id.h"
#include "butil/memory/scope_guard.h"
#include "butil/time.h"
#include "brpc/socket.h"
#include "brpc/rdma/srq_receive_pool.h"
#include "brpc/rdma/srq_worker.h"

namespace brpc {
namespace rdma {
DECLARE_bool(rdma_recv_zerocopy);
DECLARE_int32(rdma_srq_inline_size);
extern ibv_mr* (*IbvRegMr)(ibv_pd*, void*, size_t, int);
extern int (*IbvDeregMr)(ibv_mr*);
extern ibv_qp* (*IbvCreateQp)(ibv_pd*, ibv_qp_init_attr*);
extern int (*IbvDestroyQp)(ibv_qp*);
extern int (*IbvDestroyCq)(ibv_cq*);
extern int (*IbvDestroySrq)(ibv_srq*);
extern int (*IbvPostSrqRecv)(ibv_srq*, ibv_recv_wr*, ibv_recv_wr**);
extern int (*IbvPollSrqCq)(ibv_cq*, int, ibv_wc*);
extern int (*IbvReqNotifySrqCq)(ibv_cq*, int);
extern butil::atomic<int (*)(bool, bthread_t*, const bthread_attr_t*,
                            void* (*)(void*), void*)> SrqStartTaskHookForTest;
extern std::shared_ptr<SrqWorker> CreateSrqWorkerForTest();
extern bool InitializeSrqWorkerForTest(const std::shared_ptr<SrqWorker>&,
    ibv_cq*, ibv_cq*, ibv_srq*, SrqReceivePool*, uint32_t);
extern bool AddSrqConnectionForTest(const std::shared_ptr<SrqWorker>&,
                                  const std::shared_ptr<SrqConnection>&, uint32_t);
extern uint32_t ReserveSrqTxForTest(const std::shared_ptr<SrqWorker>&, uint32_t);
extern size_t SrqDestroyQueueCapacityForTest();
extern bool SrqWorkerIdleForTest(const SrqWorker*);
extern bthread_t SrqDestroyWaiterForTest(SrqWorker*);
extern bool SrqWorkerBrokenForTest(const SrqWorker*);
extern void WakeSrqWorkerForTest(const std::shared_ptr<SrqWorker>&);
extern void StopSrqWorkerForTest(const std::shared_ptr<SrqWorker>&);
}  // namespace rdma
}  // namespace brpc

namespace {
using namespace brpc;

bool WaitFor(const std::function<bool()>& predicate) {
    int64_t deadline = butil::gettimeofday_us() + 5000000;
    while (!predicate()) {
        if (butil::gettimeofday_us() >= deadline) {
            return false;
        }
        usleep(1000);
    }
    return true;
}

struct FakeVerbs {
    struct Receive {
        uint64_t id;
        void* data;
    };
    std::mutex mutex;
    ibv_cq tx{};
    ibv_cq rx{};
    ibv_srq srq{};
    std::deque<ibv_wc> sends;
    std::deque<ibv_wc> receives;
    std::deque<Receive> posted;
    bool armed[2]{false, false};
    bool fail_arm{false};
    unsigned arms[2]{0, 0};
    unsigned polls[2]{0, 0};
    unsigned completions[2]{0, 0};
    uint32_t next_qpn{1};
    butil::atomic<bool> reject_inline{false};
    butil::atomic<unsigned> create_calls{0};
    butil::atomic<unsigned> pause_create_at{0};
    uint32_t receiving_qpn{0};
    uint32_t closing_qpn{0};
    unsigned drain_after{0};
    // Negative means continuous arrivals until the refill budget is spent.
    int short_after{-1};
    std::vector<int> drain_counts;
    std::vector<size_t> drain_depths;
    unsigned tx_polls_at_recheck{0};
    unsigned tx_arms_at_recheck{0};
    bool destroyed{false};
    butil::atomic<uint32_t> paused_destroy_qpn{0};
    butil::atomic<bool> destroy_entered{false};
    butil::atomic<bool> block_destroy_pthread{false};
    std::vector<std::thread::id> tx_poll_threads;
    butil::atomic<uint32_t> fail_destroy_qpn{0};
    butil::atomic<unsigned> destroy_failures{0};
    butil::atomic<unsigned> destroyed_qps{0};
    butil::atomic<unsigned> destroyed_srqs{0};
    butil::atomic<unsigned> destroyed_cqs{0};

    void ReceiveOne() {
        CHECK(!posted.empty());
        auto slot = posted.front();
        posted.pop_front();
        *static_cast<char*>(slot.data) = 'x';
        ibv_wc wc{};
        wc.wr_id = slot.id;
        wc.qp_num = receiving_qpn;
        wc.status = IBV_WC_SUCCESS;
        wc.opcode = IBV_WC_RECV;
        wc.wc_flags = IBV_WC_WITH_IMM;
        wc.byte_len = 1;
        receives.push_back(wc);
    }
};

FakeVerbs* g_verbs{nullptr};
void (*g_previous_deallocate)(void*){nullptr};

ibv_mr* Register(ibv_pd*, void* address, size_t size, int) {
    auto* mr = new ibv_mr();
    mr->addr = address;
    mr->length = size;
    mr->lkey = 1;
    return mr;
}

int Deregister(ibv_mr* mr) {
    delete mr;
    return 0;
}

void Deallocate(void* memory) {
    if (!rdma::SrqReceivePool::Recycle(memory)) {
        g_previous_deallocate(memory);
    }
}

ibv_qp* CreateQp(ibv_pd*, ibv_qp_init_attr* attr) {
    const unsigned call = ++g_verbs->create_calls;
    if (g_verbs->pause_create_at.load() == call) {
        while (g_verbs->pause_create_at.load() == call) {
            usleep(1000);
        }
        EXPECT_EQ(0u, g_verbs->destroyed_srqs.load());
        EXPECT_EQ(0u, g_verbs->destroyed_cqs.load());
    }
    if (attr->cap.max_inline_data && g_verbs->reject_inline.exchange(false)) {
        errno = EINVAL;
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_verbs->mutex);
    auto* qp = new ibv_qp();
    qp->qp_num = g_verbs->next_qpn++;
    qp->send_cq = attr->send_cq;
    qp->recv_cq = attr->recv_cq;
    qp->srq = attr->srq;
    return qp;
}

int DestroyQp(ibv_qp* qp) {
    // The provider may block without preventing unrelated CQ operations.
    if (qp->qp_num == g_verbs->paused_destroy_qpn.load()) {
        g_verbs->destroy_entered.store(true);
        if (g_verbs->block_destroy_pthread.load()) {
            // Model a provider call that cannot yield its pthread to another bthread.
            EXPECT_TRUE(WaitFor([&] { return g_verbs->paused_destroy_qpn.load() != qp->qp_num; }));
        } else {
            while (g_verbs->paused_destroy_qpn.load() == qp->qp_num) {
                bthread_usleep(1000);
            }
        }
        EXPECT_EQ(0u, g_verbs->destroyed_srqs.load());
        EXPECT_EQ(0u, g_verbs->destroyed_cqs.load());
    }
    if (qp->qp_num == g_verbs->fail_destroy_qpn.load()) {
        ++g_verbs->destroy_failures;
        return EBUSY;
    }
    std::lock_guard<std::mutex> lock(g_verbs->mutex);
    if (qp->qp_num == g_verbs->closing_qpn) {
        g_verbs->destroyed = true;
    }
    delete qp;
    ++g_verbs->destroyed_qps;
    return 0;
}

int PostReceive(ibv_srq*, ibv_recv_wr* wr, ibv_recv_wr**) {
    std::lock_guard<std::mutex> lock(g_verbs->mutex);
    for (; wr != nullptr; wr = wr->next) {
        g_verbs->posted.push_back({wr->wr_id,
            reinterpret_cast<void*>(wr->sg_list[0].addr)});
    }
    return 0;
}

int Arm(ibv_cq* cq, int) {
    std::lock_guard<std::mutex> lock(g_verbs->mutex);
    if (g_verbs->fail_arm) {
        return EIO;
    }
    int index = cq == &g_verbs->rx ? 1 : 0;
    ++g_verbs->arms[index];
    g_verbs->armed[index] = true;
    return 0;
}

int Poll(ibv_cq* cq, int count, ibv_wc* wc) {
    std::lock_guard<std::mutex> lock(g_verbs->mutex);
    bool receive = cq == &g_verbs->rx;
    int index = receive ? 1 : 0;
    ++g_verbs->polls[index];
    // The first normal TX poll ends the RX-only retirement drain even if the
    // provider has not yet finished destroying the detached QP.
    if (!receive && !g_verbs->drain_counts.empty() && !g_verbs->tx_polls_at_recheck) {
        g_verbs->tx_polls_at_recheck = g_verbs->polls[0];
        g_verbs->tx_arms_at_recheck = g_verbs->arms[0];
    }
    bool draining = receive && g_verbs->closing_qpn != 0 && !g_verbs->destroyed &&
        !g_verbs->tx_polls_at_recheck &&
        g_verbs->polls[index] > g_verbs->drain_after;
    if (draining) {
        g_verbs->drain_depths.push_back(g_verbs->posted.size());
        int arrivals = count;
        if (g_verbs->short_after >= 0 &&
            g_verbs->drain_counts.size() >= static_cast<size_t>(g_verbs->short_after)) {
            arrivals = 7;
        }
        // A missing production budget must fail the expected batch sequence,
        // not leave teardown waiting forever for an endlessly busy owner.
        if (g_verbs->drain_counts.size() >= 8) {
            arrivals = 0;
        }
        arrivals = std::min<int>(arrivals, g_verbs->posted.size());
        for (int i = 0; i < arrivals; ++i) {
            g_verbs->ReceiveOne();
        }
    }
    auto& ready = receive ? g_verbs->receives : g_verbs->sends;
    int n = 0;
    while (n < count && !ready.empty()) {
        wc[n++] = ready.front();
        ready.pop_front();
    }
    g_verbs->completions[index] += n;
    if (!receive && n != 0 && g_verbs->block_destroy_pthread.load()) {
        g_verbs->tx_poll_threads.push_back(std::this_thread::get_id());
    }
    if (draining) {
        g_verbs->drain_counts.push_back(n);
    }
    return n;
}

struct PublishPause {
    butil::atomic<bool> entered{false};
    butil::atomic<bool> resume{false};
};
thread_local PublishPause* g_publish_pause{nullptr};

void PausePublication(const void*) {
    auto* pause = g_publish_pause;
    if (pause != nullptr) {
        pause->entered.store(true, butil::memory_order_release);
        while (!pause->resume.load(butil::memory_order_acquire)) {
            usleep(1000);
        }
    }
}

butil::atomic<unsigned> g_task_start_failures{0};
thread_local rdma::SrqConnection* g_delivery_to_close{nullptr};

int FailTaskStart(bool, bthread_t*, const bthread_attr_t*, void* (*)(void*), void*) {
    g_task_start_failures.fetch_add(1, butil::memory_order_relaxed);
    if (g_delivery_to_close != nullptr) {
        // Close after the prefetched input and Socket reference have moved
        // into the task. Inline consumption must discard this input once.
        g_delivery_to_close->_closing.store(true, butil::memory_order_release);
    }
    return ENOMEM;
}

struct NotificationBarrier {
    butil::atomic<int> entered{0};
    butil::atomic<int> finished{0};
    butil::atomic<bool> resume{false};

    void ArriveAndWait() {
        entered.fetch_add(1, butil::memory_order_acq_rel);
        while (entered.load(butil::memory_order_acquire) != 2 &&
               !resume.load(butil::memory_order_acquire)) {
            bthread_usleep(1000);
        }
        finished.fetch_add(1, butil::memory_order_release);
    }
};

void NotifyOnFailure(Socket* socket, std::function<void()> callback) {
    auto task = std::make_unique<std::function<void()>>(std::move(callback));
    bthread_id_t id;
    ASSERT_EQ(0, bthread_id_create(&id, task.get(),
        [](bthread_id_t id, void* arg, int) {
            std::unique_ptr<std::function<void()>> callback(
                static_cast<std::function<void()>*>(arg));
            (*callback)();
            return bthread_id_unlock_and_destroy(id);
        }));
    task.release();
    socket->NotifyOnFailed(id);
}

// Run the actual worker with synthetic completions and registered-memory
// handles. No RDMA device, real QP, server or hardware-test flag is required.
class RdmaSrqProgressTest : public ::testing::Test {
protected:
    void SetUp() override {
        g_verbs = &_verbs;
        _reg = rdma::IbvRegMr;
        _dereg = rdma::IbvDeregMr;
        _create_qp = rdma::IbvCreateQp;
        _destroy_qp = rdma::IbvDestroyQp;
        _destroy_cq = rdma::IbvDestroyCq;
        _destroy_srq = rdma::IbvDestroySrq;
        _post = rdma::IbvPostSrqRecv;
        _poll = rdma::IbvPollSrqCq;
        _arm = rdma::IbvReqNotifySrqCq;
        rdma::IbvRegMr = Register;
        rdma::IbvDeregMr = Deregister;
        rdma::IbvCreateQp = CreateQp;
        rdma::IbvDestroyQp = DestroyQp;
        rdma::IbvDestroyCq = [](ibv_cq*) {
            ++g_verbs->destroyed_cqs;
            return 0;
        };
        rdma::IbvDestroySrq = [](ibv_srq*) {
            ++g_verbs->destroyed_srqs;
            return 0;
        };
        rdma::IbvPostSrqRecv = PostReceive;
        rdma::IbvPollSrqCq = Poll;
        rdma::IbvReqNotifySrqCq = Arm;
        g_previous_deallocate = butil::iobuf::blockmem_deallocate.load(butil::memory_order_acquire);
        butil::iobuf::blockmem_deallocate.store(Deallocate, butil::memory_order_release);
        rdma::FLAGS_rdma_recv_zerocopy = false;
        _verbs.tx.cqe = 256;
        _worker = rdma::CreateSrqWorkerForTest();
        auto* pool = rdma::SrqReceivePool::Create(nullptr, 8192, 128);
        ASSERT_NE(nullptr, pool);
        ASSERT_TRUE(rdma::InitializeSrqWorkerForTest(
            _worker, &_verbs.tx, &_verbs.rx, &_verbs.srq, pool, 64));
        ASSERT_NO_FATAL_FAILURE(AddConnection());
        _verbs.receiving_qpn = _connections[0]->_qpn;
    }

    void TearDown() override {
        rdma::SrqStartTaskHookForTest.store(nullptr, butil::memory_order_release);
        butil::MPSCQueueEnqueueHookForTest().store(nullptr, butil::memory_order_release);
        if (_worker != nullptr) {
            rdma::StopSrqWorkerForTest(_worker);
        }
        _connections.clear();
        for (auto& socket : _sockets) {
            socket->SetFailed();
        }
        _sockets.clear();
        _worker.reset();
        EXPECT_TRUE(WaitFor([] { return rdma::SrqReceivePool::LivePools() == 0; }));
        butil::iobuf::blockmem_deallocate.store(g_previous_deallocate, butil::memory_order_release);
        rdma::IbvRegMr = _reg;
        rdma::IbvDeregMr = _dereg;
        rdma::IbvCreateQp = _create_qp;
        rdma::IbvDestroyQp = _destroy_qp;
        rdma::IbvDestroyCq = _destroy_cq;
        rdma::IbvDestroySrq = _destroy_srq;
        rdma::IbvPostSrqRecv = _post;
        rdma::IbvPollSrqCq = _poll;
        rdma::IbvReqNotifySrqCq = _arm;
        g_verbs = nullptr;
    }

    void AddConnection(bool committed = true) {
        SocketOptions options;
        SocketId sid;
        ASSERT_EQ(0, Socket::Create(options, &sid));
        SocketUniquePtr socket;
        ASSERT_EQ(0, Socket::Address(sid, &socket));
        auto connection = std::shared_ptr<rdma::SrqConnection>(
            new rdma::SrqConnection(_worker, socket.get(), BTHREAD_TAG_DEFAULT));
        _sockets.push_back(std::move(socket));
        _connections.push_back(connection);
        ASSERT_TRUE(rdma::AddSrqConnectionForTest(_worker, connection, 128));
        ASSERT_TRUE(connection->_fc.Init(512));
        if (committed) {
            ASSERT_TRUE(connection->CommitHandshake());
        }
    }

    void Queue(bool receive, unsigned count) {
        bool notify;
        {
            rdma::SrqConnection::PostLock post(_connections[0].get());
            if (!receive) {
                ASSERT_EQ(count, rdma::ReserveSrqTxForTest(_worker, count));
            }
            std::lock_guard<std::mutex> lock(_verbs.mutex);
            for (unsigned i = 0; i < count; ++i) {
                if (receive) {
                    ASSERT_FALSE(_verbs.posted.empty());
                    _verbs.ReceiveOne();
                } else {
                    uint32_t slot = _connections[0]->_sq_head++ % _connections[0]->_sq_size;
                    _connections[0]->_records[slot].active.store(true, butil::memory_order_release);
                    ibv_wc wc{};
                    wc.wr_id = slot + 1;
                    wc.qp_num = _connections[0]->_qpn;
                    wc.status = IBV_WC_SUCCESS;
                    wc.opcode = IBV_WC_SEND;
                    _verbs.sends.push_back(wc);
                }
            }
            int index = receive ? 1 : 0;
            notify = _verbs.armed[index];
            _verbs.armed[index] = false;
        }
        // Model one-shot notifications. An unarmed CQ cannot rescue an owner
        // that incorrectly exits after skipping arm.
        if (notify) {
            rdma::WakeSrqWorkerForTest(_worker);
        }
    }

    void WaitIdle(unsigned tx, unsigned rx) {
        ASSERT_TRUE(WaitFor([&] {
            std::lock_guard<std::mutex> lock(_verbs.mutex);
            return _verbs.completions[0] == tx && _verbs.completions[1] == rx &&
                rdma::SrqWorkerIdleForTest(_worker.get());
        }));
    }

    void CheckFullBatch(bool receive) {
        ASSERT_NO_FATAL_FAILURE(Queue(receive, 32));
        ASSERT_NO_FATAL_FAILURE(WaitIdle(receive ? 0 : 32, receive ? 32 : 0));
        {
            std::lock_guard<std::mutex> lock(_verbs.mutex);
            // Two passes without arm, followed by two passes with arm. There
            // was one initial arm and exactly one arm during this event task.
            EXPECT_EQ(4u, _verbs.polls[0]);
            EXPECT_EQ(4u, _verbs.polls[1]);
            EXPECT_EQ(2u, _verbs.arms[0]);
            EXPECT_EQ(2u, _verbs.arms[1]);
            EXPECT_TRUE(_verbs.armed[0]);
            EXPECT_TRUE(_verbs.armed[1]);
        }
        ASSERT_NO_FATAL_FAILURE(Queue(receive, 1));
        ASSERT_NO_FATAL_FAILURE(WaitIdle(receive ? 0 : 33, receive ? 33 : 0));
        unsigned arms;
        unsigned polls;
        {
            std::lock_guard<std::mutex> lock(_verbs.mutex);
            arms = _verbs.arms[0];
            polls = _verbs.polls[0];
        }
        // Two full batches retain the same four polls while requiring only
        // one arm per CQ, instead of arming in both iterations.
        ASSERT_NO_FATAL_FAILURE(Queue(receive, 64));
        ASSERT_NO_FATAL_FAILURE(WaitIdle(receive ? 0 : 97, receive ? 97 : 0));
        std::lock_guard<std::mutex> lock(_verbs.mutex);
        EXPECT_EQ(polls + 4, _verbs.polls[0]);
        EXPECT_EQ(polls + 4, _verbs.polls[1]);
        EXPECT_EQ(arms + 1, _verbs.arms[0]);
        EXPECT_EQ(arms + 1, _verbs.arms[1]);
    }

    void CheckRetirement(bool short_poll) {
        ASSERT_NO_FATAL_FAILURE(AddConnection());
        {
            std::lock_guard<std::mutex> lock(_verbs.mutex);
            _verbs.closing_qpn = _connections[1]->_qpn;
            _verbs.drain_after = _verbs.polls[1] + 1;
            _verbs.short_after = short_poll ? 1 : -1;
        }
        _connections[1]->Close();
        ASSERT_TRUE(WaitFor([&] {
            std::lock_guard<std::mutex> lock(_verbs.mutex);
            return _verbs.destroyed && rdma::SrqWorkerIdleForTest(_worker.get());
        }));
        {
            std::lock_guard<std::mutex> lock(_verbs.mutex);
            if (short_poll) {
                EXPECT_EQ((std::vector<int>{32, 7}), _verbs.drain_counts);
                EXPECT_EQ((std::vector<size_t>{64, 64}), _verbs.drain_depths);
            } else {
                EXPECT_EQ((std::vector<int>{32, 32, 32, 32, 0}), _verbs.drain_counts);
                EXPECT_EQ((std::vector<size_t>{64, 64, 64, 32, 0}), _verbs.drain_depths);
            }
            EXPECT_EQ(64u, _verbs.posted.size());
            // Full retirement batches must not cause normal progress to skip
            // arming before the second normal pass.
            EXPECT_EQ(2u, _verbs.tx_polls_at_recheck);
            EXPECT_EQ(2u, _verbs.tx_arms_at_recheck);
        }
        EXPECT_FALSE(_connections[0]->worker_retired());
    }

    void CheckStopDuringCreation(bool reject_inline);
    void BlockFirstDestroy(size_t connection_count, size_t index = 0);
    void CloseAndWaitForHandoff(size_t first, size_t end);
    void CheckDestroyFallbacks(unsigned expected);

    GFLAGS_NAMESPACE::FlagSaver _flags;
    FakeVerbs _verbs;
    std::shared_ptr<rdma::SrqWorker> _worker;
    std::vector<SocketUniquePtr> _sockets;
    std::vector<std::shared_ptr<rdma::SrqConnection>> _connections;
    decltype(rdma::IbvRegMr) _reg{nullptr};
    decltype(rdma::IbvDeregMr) _dereg{nullptr};
    decltype(rdma::IbvCreateQp) _create_qp{nullptr};
    decltype(rdma::IbvDestroyQp) _destroy_qp{nullptr};
    decltype(rdma::IbvDestroyCq) _destroy_cq{nullptr};
    decltype(rdma::IbvDestroySrq) _destroy_srq{nullptr};
    decltype(rdma::IbvPostSrqRecv) _post{nullptr};
    decltype(rdma::IbvPollSrqCq) _poll{nullptr};
    decltype(rdma::IbvReqNotifySrqCq) _arm{nullptr};
};

TEST_F(RdmaSrqProgressTest, qp_creation_retry_does_not_block_cqs_or_refill) {
    rdma::FLAGS_rdma_srq_inline_size = 64;
    _verbs.reject_inline.store(true);
    const unsigned retry = _verbs.create_calls.load() + 2;
    _verbs.pause_create_at.store(retry);
    {
        std::thread creator([&] { AddConnection(); });
        BUTIL_SCOPE_EXIT {
            _verbs.pause_create_at.store(0);
            creator.join();
        };
        // Hold the second create call inside the provider, after it rejected
        // inline sends. The original QP must keep making progress.
        ASSERT_TRUE(WaitFor([&] { return _verbs.create_calls.load() == retry; }));
        EXPECT_FALSE(_verbs.reject_inline.load());
        ASSERT_NO_FATAL_FAILURE(Queue(false, 1));
        ASSERT_NO_FATAL_FAILURE(Queue(true, 32));
        ASSERT_NO_FATAL_FAILURE(WaitIdle(1, 32));
        std::lock_guard<std::mutex> lock(_verbs.mutex);
        EXPECT_EQ(64u, _verbs.posted.size());
    }
    ASSERT_EQ(2u, _connections.size());
    rdma::SrqConnection::PostLock lock(_connections.back().get());
    ASSERT_NE(nullptr, _connections.back()->qp());
    EXPECT_EQ(0u, _connections.back()->_inline_size);
}

void RdmaSrqProgressTest::CheckStopDuringCreation(bool reject_inline) {
    SocketOptions options;
    SocketId sid;
    ASSERT_EQ(0, Socket::Create(options, &sid));
    SocketUniquePtr socket;
    ASSERT_EQ(0, Socket::Address(sid, &socket));
    auto connection = std::shared_ptr<rdma::SrqConnection>(
        new rdma::SrqConnection(_worker, socket.get(), BTHREAD_TAG_DEFAULT));
    _sockets.push_back(std::move(socket));

    // Run failure callbacks inline so the checks after Stop cover all
    // notifications, including any sent to the still-negotiating Socket.
    rdma::SrqStartTaskHookForTest.store(FailTaskStart, butil::memory_order_release);
    bool added = false;
    int error = 0;
    rdma::FLAGS_rdma_srq_inline_size = 64;
    _verbs.reject_inline.store(reject_inline);
    const unsigned first = _verbs.create_calls.load() + 1;
    _verbs.pause_create_at.store(first);
    {
        std::thread stopper;
        std::thread creator([&] {
            added = rdma::AddSrqConnectionForTest(_worker, connection, 128);
            error = errno;
        });
        BUTIL_SCOPE_EXIT {
            _verbs.pause_create_at.store(0);
            creator.join();
            if (stopper.joinable()) {
                stopper.join();
            }
            rdma::SrqStartTaskHookForTest.store(nullptr, butil::memory_order_release);
        };
        ASSERT_TRUE(WaitFor([&] { return _verbs.create_calls.load() == first; }));
        stopper = std::thread([&] { rdma::StopSrqWorkerForTest(_worker); });
        ASSERT_TRUE(WaitFor([&] { return rdma::SrqWorkerBrokenForTest(_worker.get()); }));
        EXPECT_FALSE(connection->worker_retired());
        EXPECT_EQ(0u, _verbs.destroyed_srqs.load());
        EXPECT_EQ(0u, _verbs.destroyed_cqs.load());
    }
    EXPECT_FALSE(added);
    EXPECT_EQ(ERDMA, error);
    EXPECT_FALSE(_verbs.reject_inline.load());
    EXPECT_EQ(first, _verbs.create_calls.load());
    EXPECT_TRUE(connection->worker_retired());
    EXPECT_EQ(reject_inline ? 1u : 2u, _verbs.destroyed_qps.load());
    EXPECT_EQ(1u, _verbs.destroyed_srqs.load());
    EXPECT_EQ(2u, _verbs.destroyed_cqs.load());
    EXPECT_TRUE(_sockets.front()->Failed());
    EXPECT_FALSE(_sockets.back()->Failed());
}

TEST_F(RdmaSrqProgressTest, stop_waits_for_creation_and_cancels_unpublished_qp) {
    CheckStopDuringCreation(false);
}

TEST_F(RdmaSrqProgressTest, stop_skips_retry_after_inline_creation_fails) {
    CheckStopDuringCreation(true);
}

TEST_F(RdmaSrqProgressTest, full_tx_batch_rearms_before_sleeping) {
    CheckFullBatch(false);
}

TEST_F(RdmaSrqProgressTest, full_rx_batch_rearms_before_sleeping) {
    CheckFullBatch(true);
}

TEST_F(RdmaSrqProgressTest, retirement_refills_and_accepts_a_short_rx_poll) {
    CheckRetirement(true);
}

TEST_F(RdmaSrqProgressTest, retirement_bounds_refill_under_continuous_rx) {
    CheckRetirement(false);
}

TEST_F(RdmaSrqProgressTest, unlinked_command_does_not_block_cqs_or_refill) {
    ASSERT_NO_FATAL_FAILURE(AddConnection());
    ASSERT_NO_FATAL_FAILURE(AddConnection());
    auto schedule = [&](size_t index, bool wake) {
        auto& connection = _connections[index];
        rdma::SrqConnection::PostLock lock(connection.get());
        connection->ScheduleProgressLocked(wake);
        EXPECT_TRUE(connection->_progress_scheduled.load(butil::memory_order_acquire));
    };
    auto pending = [&] {
        return std::count_if(_connections.begin(), _connections.end(), [](const auto& connection) {
            return connection->_progress_scheduled.load(butil::memory_order_acquire);
        });
    };
    schedule(0, false);
    PublishPause pause;
    butil::MPSCQueueEnqueueHookForTest().store(PausePublication, butil::memory_order_release);
    std::thread producer([&] {
        // Queue() needs the first connection's submit lock to inject CQEs.
        g_publish_pause = &pause;
        schedule(1, true);
        g_publish_pause = nullptr;
    });
    BUTIL_SCOPE_EXIT {
        pause.resume.store(true, butil::memory_order_release);
        if (producer.joinable()) {
            producer.join();
        }
        butil::MPSCQueueEnqueueHookForTest().store(nullptr, butil::memory_order_release);
    };
    ASSERT_TRUE(WaitFor([&] { return pause.entered.load(butil::memory_order_acquire); }));
    schedule(2, true);
    ASSERT_NO_FATAL_FAILURE(Queue(false, 1));
    ASSERT_NO_FATAL_FAILURE(Queue(true, 32));
    // Subsequent CQ progress and refill must complete before publication is
    // released. This catches both a spin and partial mutation of the queue.
    ASSERT_NO_FATAL_FAILURE(WaitIdle(1, 32));
    EXPECT_EQ(3, pending());
    {
        std::lock_guard<std::mutex> lock(_verbs.mutex);
        EXPECT_EQ(64u, _verbs.posted.size());
    }
    pause.resume.store(true, butil::memory_order_release);
    producer.join();
    auto drained = [&] { return pending() == 0 && rdma::SrqWorkerIdleForTest(_worker.get()); };
    ASSERT_TRUE(WaitFor(drained));
    schedule(0, true);
    ASSERT_TRUE(WaitFor(drained));
}

TEST_F(RdmaSrqProgressTest, payload_release_and_failure_notify_progress_independently) {
    ASSERT_NO_FATAL_FAILURE(AddConnection());
    auto barrier = std::make_shared<NotificationBarrier>();
    auto dma_stopped = std::make_shared<butil::atomic<bool>>(false);
    std::thread stopper;
    BUTIL_SCOPE_EXIT {
        // Break the dependency on failure so a regression cannot hang CI.
        barrier->resume.store(true, butil::memory_order_release);
        if (stopper.joinable()) {
            stopper.join();
        }
    };
    ASSERT_NO_FATAL_FAILURE(NotifyOnFailure(_sockets[1].get(), [barrier] {
        barrier->ArriveAndWait();
    }));

    auto connection = _connections[0];
    {
        rdma::SrqConnection::PostLock lock(connection.get());
        auto* record = &connection->_records[0];
        std::unique_ptr<void, decltype(&free)> memory(malloc(64), free);
        ASSERT_NE(nullptr, memory);
        ASSERT_EQ(0, record->payload.append_user_data(memory.get(), 64,
            [barrier, dma_stopped,
             weak = std::weak_ptr<rdma::SrqConnection>(connection)](void* data) {
                auto connection = weak.lock();
                dma_stopped->store(connection != nullptr && connection->worker_retired(),
                                   butil::memory_order_release);
                barrier->ArriveAndWait();
                free(data);
            }));
        memory.release();
        ASSERT_EQ(1u, rdma::ReserveSrqTxForTest(_worker, 1));
        record->has_user_data = true;
        ++connection->_sq_head;
        record->active.store(true, butil::memory_order_release);
    }
    // Shutdown collects the outstanding payload and both Socket failures in
    // one round. The deleter and one failure callback wait for each other to
    // enter, so neither possible sequential ordering can pass this test.
    stopper = std::thread([worker = _worker] { rdma::StopSrqWorkerForTest(worker); });
    ASSERT_TRUE(WaitFor([&] { return barrier->finished.load(butil::memory_order_acquire) == 2; }));
    EXPECT_TRUE(dma_stopped->load(butil::memory_order_acquire));
    EXPECT_TRUE(_sockets[0]->Failed());
    EXPECT_TRUE(_sockets[1]->Failed());
}

TEST_F(RdmaSrqProgressTest, socket_failure_callbacks_progress_independently) {
    ASSERT_NO_FATAL_FAILURE(AddConnection());
    auto barrier = std::make_shared<NotificationBarrier>();
    std::thread stopper;
    BUTIL_SCOPE_EXIT {
        barrier->resume.store(true, butil::memory_order_release);
        if (stopper.joinable()) {
            stopper.join();
        }
    };
    for (auto& socket : _sockets) {
        ASSERT_NO_FATAL_FAILURE(NotifyOnFailure(socket.get(), [barrier] {
            barrier->ArriveAndWait();
        }));
    }
    // Either Socket may appear first in the worker's connection map. The
    // first callback must not prevent the second Socket from being failed.
    stopper = std::thread([worker = _worker] { rdma::StopSrqWorkerForTest(worker); });
    ASSERT_TRUE(WaitFor([&] { return barrier->finished.load(butil::memory_order_acquire) == 2; }));
    for (auto& socket : _sockets) {
        EXPECT_TRUE(socket->Failed());
    }
}

TEST_F(RdmaSrqProgressTest, stop_drains_commands_while_a_qp_event_is_publishing) {
    auto connection = _connections[0];
    auto qp_error = connection->PrepareAsyncEvent(IBV_EVENT_QP_FATAL);
    connection->Close();
    ASSERT_TRUE(WaitFor([&] {
        rdma::SrqConnection::PostLock lock(connection.get());
        return connection->qp() == nullptr && rdma::SrqWorkerIdleForTest(_worker.get());
    }));

    // Use a separate connection so the paused event cannot keep it alive.
    // Stop must drop both the QP table entry and the queued progress reference.
    ASSERT_NO_FATAL_FAILURE(AddConnection());
    std::weak_ptr<rdma::SrqConnection> queued = _connections.back();
    {
        rdma::SrqConnection::PostLock lock(_connections.back().get());
        _connections.back()->ScheduleProgressLocked(false);
        ASSERT_TRUE(_connections.back()->_progress_scheduled.load(butil::memory_order_acquire));
    }
    _connections.pop_back();

    // The captured event has no QP left to affect, but its publication can
    // overlap the final drain.
    PublishPause pause;
    butil::MPSCQueueEnqueueHookForTest().store(PausePublication, butil::memory_order_release);
    std::thread producer([&, qp_error = std::move(qp_error)] {
        g_publish_pause = &pause;
        qp_error();
        g_publish_pause = nullptr;
    });
    std::thread stopper;
    butil::atomic<bool> stopped{false};
    BUTIL_SCOPE_EXIT {
        pause.resume.store(true, butil::memory_order_release);
        if (producer.joinable()) {
            producer.join();
        }
        if (stopper.joinable()) {
            stopper.join();
        }
        butil::MPSCQueueEnqueueHookForTest().store(nullptr, butil::memory_order_release);
    };
    ASSERT_TRUE(WaitFor([&] { return pause.entered.load(butil::memory_order_acquire); }));
    stopper = std::thread([&] {
        rdma::StopSrqWorkerForTest(_worker);
        stopped.store(true, butil::memory_order_release);
    });
    ASSERT_TRUE(WaitFor([&] { return stopped.load(butil::memory_order_acquire); }));
    ASSERT_TRUE(connection->worker_retired());
    ASSERT_TRUE(WaitFor([&] { return queued.expired(); }));
    pause.resume.store(true, butil::memory_order_release);
    producer.join();
    std::weak_ptr<rdma::SrqConnection> connection_ref = connection;
    std::weak_ptr<rdma::SrqWorker> worker_ref = _worker;
    connection.reset();
    _connections.clear();
    _worker.reset();
    EXPECT_TRUE(WaitFor([&] { return connection_ref.expired() && worker_ref.expired(); }));
}

TEST_F(RdmaSrqProgressTest, provisional_qp_error_cannot_commit_or_fail_socket) {
    ASSERT_NO_FATAL_FAILURE(AddConnection(false));
    auto& connection = _connections.back();
    auto failure = connection->PrepareAsyncEvent(IBV_EVENT_QP_FATAL);
    ASSERT_TRUE(failure);
    failure();
    ASSERT_TRUE(WaitFor([&] {
        rdma::SrqConnection::PostLock lock(connection.get());
        return connection->qp() == nullptr &&
               rdma::SrqWorkerIdleForTest(_worker.get());
    }));

    EXPECT_FALSE(connection->CommitHandshake());
    connection->Detach();
    EXPECT_FALSE(_sockets.back()->Failed());
}

TEST_F(RdmaSrqProgressTest, late_error_reaches_socket_after_qp_and_worker_retire) {
    auto notified = std::make_shared<butil::atomic<bool>>(false);
    ASSERT_NO_FATAL_FAILURE(NotifyOnFailure(_sockets[0].get(), [notified] {
        notified->store(true, butil::memory_order_release);
    }));
    auto& connection = _connections[0];
    connection->Close();
    ASSERT_TRUE(WaitFor([&] {
        rdma::SrqConnection::PostLock lock(connection.get());
        return connection->qp() == nullptr;
    }));
    rdma::StopSrqWorkerForTest(_worker);
    ASSERT_FALSE(_sockets[0]->Failed());

    connection->Close(ECONNRESET);
    ASSERT_TRUE(WaitFor([&] { return notified->load(butil::memory_order_acquire); }));
    EXPECT_EQ(ECONNRESET, _sockets[0]->non_zero_error_code());
}

TEST_F(RdmaSrqProgressTest, event_and_notification_start_failures_run_inline) {
    auto released = std::make_shared<butil::atomic<int>>(0);
    {
        rdma::SrqConnection::PostLock lock(_connections[0].get());
        auto* record = &_connections[0]->_records[0];
        std::unique_ptr<void, decltype(&free)> memory(malloc(64), free);
        ASSERT_NE(nullptr, memory);
        ASSERT_EQ(0, record->payload.append_user_data(memory.get(), 64,
            [released](void* data) {
                free(data);
                released->fetch_add(1, butil::memory_order_release);
            }));
        memory.release();
        record->has_user_data = true;
    }
    g_task_start_failures.store(0, butil::memory_order_relaxed);
    rdma::SrqStartTaskHookForTest.store(FailTaskStart, butil::memory_order_release);
    BUTIL_SCOPE_EXIT {
        rdma::SrqStartTaskHookForTest.store(nullptr, butil::memory_order_release);
    };
    ASSERT_NO_FATAL_FAILURE(Queue(false, 1));
    ASSERT_NO_FATAL_FAILURE(WaitIdle(1, 0));
    EXPECT_EQ(1, released->load(butil::memory_order_acquire));
    EXPECT_FALSE(_connections[0]->worker_retired());
    EXPECT_FALSE(_sockets[0]->Failed());

    // Event progress and payload release both completed despite failed starts.
    // Stop produces a Socket failure that must also execute inline once.
    rdma::StopSrqWorkerForTest(_worker);
    EXPECT_TRUE(_sockets[0]->Failed());
    EXPECT_TRUE(_connections[0]->worker_retired());
    EXPECT_EQ(1, released->load(butil::memory_order_acquire));
    EXPECT_GE(g_task_start_failures.load(butil::memory_order_acquire), 3u);
}

TEST_F(RdmaSrqProgressTest, delivery_start_failure_consumes_inline) {
    g_task_start_failures.store(0, butil::memory_order_relaxed);
    rdma::SrqStartTaskHookForTest.store(FailTaskStart, butil::memory_order_release);
    BUTIL_SCOPE_EXIT {
        g_delivery_to_close = nullptr;
        rdma::SrqStartTaskHookForTest.store(nullptr, butil::memory_order_release);
    };
    for (bool urgent : {false, true}) {
        SCOPED_TRACE(urgent);
        if (urgent) {
            ASSERT_NO_FATAL_FAILURE(AddConnection());
        }
        auto connection = _connections.back();
        auto released = std::make_shared<butil::atomic<int>>(0);
        butil::IOBuf data;
        std::unique_ptr<void, decltype(&free)> memory(malloc(64), free);
        ASSERT_NE(nullptr, memory);
        ASSERT_EQ(0, data.append_user_data(memory.get(), 64, [released](void* data) {
            free(data);
            released->fetch_add(1, butil::memory_order_release);
        }));
        memory.release();
        ASSERT_TRUE(connection->EnqueueReceived(data.movable()));
        connection->_delivery_enabled.store(true, butil::memory_order_release);
        g_delivery_to_close = connection.get();
        EXPECT_TRUE(connection->StartDelivery(urgent));
        g_delivery_to_close = nullptr;
        EXPECT_EQ(1, released->load(butil::memory_order_acquire));
        EXPECT_EQ(0u, connection->_delivery_events.load(butil::memory_order_acquire));
        EXPECT_FALSE(connection->worker_retired());
        EXPECT_FALSE(_sockets.back()->Failed());
    }
    EXPECT_EQ(2u, g_task_start_failures.load(butil::memory_order_acquire));
}

TEST_F(RdmaSrqProgressTest, blocked_qp_destroy_allows_progress_but_stop_waits) {
    ASSERT_NO_FATAL_FAILURE(AddConnection());
    _verbs.paused_destroy_qpn.store(_connections[1]->_qpn);
    std::thread stopper;
    bool stopped_after_destroy = false;
    BUTIL_SCOPE_EXIT {
        _verbs.paused_destroy_qpn.store(0);
        if (stopper.joinable()) {
            stopper.join();
        }
    };
    _connections[1]->Close();
    ASSERT_TRUE(WaitFor([&] { return _verbs.destroy_entered.load(); }));
    ASSERT_NO_FATAL_FAILURE(Queue(false, 1));
    ASSERT_NO_FATAL_FAILURE(Queue(true, 32));
    ASSERT_NO_FATAL_FAILURE(WaitIdle(1, 32));
    {
        std::lock_guard<std::mutex> lock(_verbs.mutex);
        EXPECT_EQ(64u, _verbs.posted.size());
    }

    stopper = std::thread([&] {
        rdma::StopSrqWorkerForTest(_worker);
        stopped_after_destroy = _verbs.destroyed_qps.load() == 2;
    });
    ASSERT_TRUE(WaitFor([&] { return rdma::SrqWorkerBrokenForTest(_worker.get()); }));
    EXPECT_FALSE(_connections[0]->worker_retired());
    EXPECT_EQ(0u, _verbs.destroyed_srqs.load());
    EXPECT_EQ(0u, _verbs.destroyed_cqs.load());
    _verbs.paused_destroy_qpn.store(0);
    stopper.join();
    EXPECT_TRUE(stopped_after_destroy);
    EXPECT_TRUE(_connections[0]->worker_retired());
    EXPECT_EQ(1u, _verbs.destroyed_srqs.load());
    EXPECT_EQ(2u, _verbs.destroyed_cqs.load());
    EXPECT_EQ(0u, rdma::SrqLiveConnections());
}

TEST_F(RdmaSrqProgressTest, waking_destroyer_keeps_cq_owner_on_its_pthread) {
    // Leave connection 0 live. Finish the warm-up wake before letting the
    // destroyer park so the next round must wake an existing consumer.
    BUTIL_SCOPE_EXIT { _verbs.paused_destroy_qpn.store(0); };
    ASSERT_NO_FATAL_FAILURE(BlockFirstDestroy(3, 1));
    ASSERT_TRUE(WaitFor([&] { return rdma::SrqWorkerIdleForTest(_worker.get()); }));
    _verbs.paused_destroy_qpn.store(0);
    ASSERT_TRUE(WaitFor([&] {
        return rdma::SrqDestroyWaiterForTest(_worker.get()) != INVALID_BTHREAD;
    }));

    // Publish close without a kick. The TX event drives both retirement
    // and two full polls, leaving one completion for the next round.
    _verbs.destroy_entered.store(false);
    _verbs.block_destroy_pthread.store(true);
    _verbs.paused_destroy_qpn.store(_connections[2]->_qpn);
    {
        rdma::SrqConnection::PostLock lock(_connections[2].get());
        _connections[2]->RequestCloseLocked(0);
        _connections[2]->ScheduleProgressLocked(false);
    }
    ASSERT_NO_FATAL_FAILURE(Queue(false, 65));
    ASSERT_TRUE(WaitFor([&] { return _verbs.destroy_entered.load(); }));
    ASSERT_NO_FATAL_FAILURE(WaitIdle(65, 0));

    // A direct handoff blocks the polling pthread. Another worker might
    // steal the owner and finish the last poll, masking the stall.
    std::lock_guard<std::mutex> lock(_verbs.mutex);
    ASSERT_EQ(3u, _verbs.tx_poll_threads.size());
    EXPECT_EQ(_verbs.tx_poll_threads[1], _verbs.tx_poll_threads[2]);
}

TEST_F(RdmaSrqProgressTest, shutdown_drains_destroys_before_deferred_wakeup) {
    // Finish the first round's notification while the consumer is still
    // inside verbs. It must wait again before we enqueue the second QP.
    {
        BUTIL_SCOPE_EXIT { _verbs.paused_destroy_qpn.store(0); };
        ASSERT_NO_FATAL_FAILURE(BlockFirstDestroy(2));
        ASSERT_TRUE(WaitFor([&] { return rdma::SrqWorkerIdleForTest(_worker.get()); }));
    }
    bthread_t waiter = INVALID_BTHREAD;
    ASSERT_TRUE(WaitFor([&] {
        waiter = rdma::SrqDestroyWaiterForTest(_worker.get());
        return waiter != INVALID_BTHREAD;
    }));

    // The next round queues a QP for the existing consumer, then fails
    // before FinishRound can wake it. Shutdown must wake it before joining.
    {
        std::lock_guard<std::mutex> lock(_verbs.mutex);
        _verbs.fail_arm = true;
    }
    _connections[1]->Close();
    if (!WaitFor([&] { return _connections[1]->worker_retired(); })) {
        // Unblock join so a missing shutdown wake fails instead of hanging TearDown.
        bthread_interrupt(waiter);
        FAIL() << "Shutdown did not drain the queued QP";
    }
    EXPECT_EQ(2u, _verbs.destroyed_qps.load());
    EXPECT_EQ(1u, _verbs.destroyed_srqs.load());
    EXPECT_EQ(2u, _verbs.destroyed_cqs.load());
}

void RdmaSrqProgressTest::BlockFirstDestroy(size_t connection_count, size_t index) {
    while (_connections.size() < connection_count) {
        ASSERT_NO_FATAL_FAILURE(AddConnection());
    }
    _verbs.paused_destroy_qpn.store(_connections[index]->_qpn);
    _connections[index]->Close();
    ASSERT_TRUE(WaitFor([&] { return _verbs.destroy_entered.load(); }));
}

void RdmaSrqProgressTest::CloseAndWaitForHandoff(size_t first, size_t end) {
    for (size_t i = first; i < end; ++i) {
        _connections[i]->Close();
    }
    ASSERT_TRUE(WaitFor([&] {
        for (size_t i = first; i < end; ++i) {
            rdma::SrqConnection::PostLock lock(_connections[i].get());
            if (_connections[i]->_qp != nullptr) {
                return false;
            }
        }
        return rdma::SrqWorkerIdleForTest(_worker.get());
    }));
}

void RdmaSrqProgressTest::CheckDestroyFallbacks(unsigned expected) {
    // Debug omits owner counters if it cannot acquire the progress lock.
    // Retry only a missing field, then check the first value we observed.
    const std::string key = "rdma_srq_destroy_fallbacks=";
    std::string field;
    ASSERT_TRUE(WaitFor([&] {
        std::ostringstream debug;
        _connections.back()->Debug(debug);
        std::istringstream fields(debug.str());
        while (std::getline(fields, field)) {
            if (field.find(key) == 0) {
                return true;
            }
        }
        return false;
    })) << "Missing " << key;
    EXPECT_EQ(key + std::to_string(expected), field);
}

TEST_F(RdmaSrqProgressTest, full_destroy_queue_retires_excess_qp_inline) {
    const size_t capacity = rdma::SrqDestroyQueueCapacityForTest();
    ASSERT_GT(capacity, 0u);
    // The QP being destroyed counts against the limit alongside queued QPs.
    BUTIL_SCOPE_EXIT { _verbs.paused_destroy_qpn.store(0); };
    ASSERT_NO_FATAL_FAILURE(BlockFirstDestroy(capacity + 1));
    ASSERT_NO_FATAL_FAILURE(CloseAndWaitForHandoff(1, capacity));
    EXPECT_EQ(0u, _verbs.destroyed_qps.load());
    _connections.back()->Close();
    ASSERT_TRUE(WaitFor([&] {
        return _verbs.destroyed_qps.load() == 1 && rdma::SrqWorkerIdleForTest(_worker.get());
    }));
    EXPECT_EQ(capacity, rdma::SrqLiveConnections());
    CheckDestroyFallbacks(1);
    EXPECT_FALSE(rdma::SrqWorkerBrokenForTest(_worker.get()));
    _verbs.paused_destroy_qpn.store(0);
    ASSERT_TRUE(WaitFor([] { return rdma::SrqLiveConnections() == 0; }));
    EXPECT_EQ(capacity + 1, _verbs.destroyed_qps.load());
}

TEST_F(RdmaSrqProgressTest, completed_destroys_release_capacity_before_batch_finishes) {
    const size_t capacity = rdma::SrqDestroyQueueCapacityForTest();
    ASSERT_GT(capacity, 2u);
    BUTIL_SCOPE_EXIT { _verbs.paused_destroy_qpn.store(0); };
    ASSERT_NO_FATAL_FAILURE(BlockFirstDestroy(capacity + 2));
    // Queue the last QP separately so it is the tail of the next batch.
    ASSERT_NO_FATAL_FAILURE(CloseAndWaitForHandoff(1, capacity - 1));
    ASSERT_NO_FATAL_FAILURE(CloseAndWaitForHandoff(capacity - 1, capacity));
    _verbs.destroy_entered.store(false);
    _verbs.paused_destroy_qpn.store(_connections[capacity - 1]->_qpn);
    ASSERT_TRUE(WaitFor([&] { return _verbs.destroy_entered.load(); }));
    ASSERT_EQ(capacity - 1, _verbs.destroyed_qps.load());
    EXPECT_EQ(1, _connections[1].use_count());

    // The first destroy alone frees one slot. The second close needs a slot
    // returned by the batch whose last destroy is still blocked.
    ASSERT_NO_FATAL_FAILURE(CloseAndWaitForHandoff(capacity, capacity + 2));
    EXPECT_EQ(capacity - 1, _verbs.destroyed_qps.load());
    CheckDestroyFallbacks(0);
}

TEST_F(RdmaSrqProgressTest, destroy_task_start_failure_retires_qp_inline) {
    g_task_start_failures.store(0);
    rdma::SrqStartTaskHookForTest.store(FailTaskStart, butil::memory_order_release);
    BUTIL_SCOPE_EXIT {
        rdma::SrqStartTaskHookForTest.store(nullptr, butil::memory_order_release);
    };
    // With no delivery or destroy task, the round owns the last reference.
    // Observe the handoff from the unconsumed receive block's deleter.
    auto idle_at_release = std::make_shared<butil::atomic<int>>(-1);
    butil::IOBuf data;
    std::unique_ptr<void, decltype(&free)> memory(malloc(64), free);
    ASSERT_NE(nullptr, memory);
    ASSERT_EQ(0, data.append_user_data(memory.get(), 64,
        [worker = _worker, idle_at_release](void* ptr) {
            free(ptr);
            idle_at_release->store(rdma::SrqWorkerIdleForTest(worker.get()));
        }));
    memory.release();
    ASSERT_TRUE(_connections[0]->EnqueueReceived(data.movable()));
    {
        rdma::SrqConnection::PostLock lock(_connections[0].get());
        _connections[0]->RequestCloseLocked(0);
        _connections[0]->ScheduleProgressLocked(false);
    }
    _connections.clear();
    rdma::WakeSrqWorkerForTest(_worker);
    ASSERT_TRUE(WaitFor([&] {
        return idle_at_release->load() >= 0 && rdma::SrqWorkerIdleForTest(_worker.get());
    }));
    EXPECT_EQ(0, idle_at_release->load());
    EXPECT_EQ(0u, rdma::SrqLiveConnections());
    // The event task and the destroy task both failed to start.
    EXPECT_GE(g_task_start_failures.load(), 2u);
    EXPECT_EQ(1u, _verbs.destroyed_qps.load());
    EXPECT_FALSE(rdma::SrqWorkerBrokenForTest(_worker.get()));
}

TEST_F(RdmaSrqProgressTest, failed_background_destroy_retains_qp_until_stop_retries) {
    ASSERT_NO_FATAL_FAILURE(AddConnection());
    auto connection = _connections[1];
    _verbs.fail_destroy_qpn.store(connection->_qpn);
    BUTIL_SCOPE_EXIT { _verbs.fail_destroy_qpn.store(0); };
    connection->Close();
    // Close() leaves its Socket attached even after the QP leaves the worker's
    // table. A failed destroy must notify both that Socket and its active peer.
    ASSERT_TRUE(WaitFor([&] { return _sockets[0]->Failed(); }));
    ASSERT_TRUE(WaitFor([&] { return _sockets[1]->Failed(); }));
    EXPECT_GT(_verbs.destroy_failures.load(), 0u);
    EXPECT_FALSE(connection->worker_retired());
    EXPECT_EQ(0u, _verbs.destroyed_srqs.load());
    EXPECT_EQ(0u, _verbs.destroyed_cqs.load());
    {
        rdma::SrqConnection::PostLock lock(connection.get());
        EXPECT_EQ(nullptr, connection->_qp);
        ASSERT_NE(nullptr, connection->qp());
        EXPECT_EQ(connection->_qpn, connection->qp()->qp_num);
    }
    _verbs.fail_destroy_qpn.store(0);
    rdma::StopSrqWorkerForTest(_worker);
    EXPECT_TRUE(connection->worker_retired());
    EXPECT_EQ(2u, _verbs.destroyed_qps.load());
    EXPECT_EQ(1u, _verbs.destroyed_srqs.load());
    EXPECT_EQ(2u, _verbs.destroyed_cqs.load());
    EXPECT_EQ(0u, rdma::SrqLiveConnections());
}

TEST_F(RdmaSrqProgressTest, late_error_for_retired_qp_does_not_close_reused_qpn) {
    auto old = _connections[0];
    auto late_error = old->PrepareAsyncEvent(IBV_EVENT_QP_FATAL);
    old->Close();
    ASSERT_TRUE(WaitFor([&] { return _verbs.destroyed_qps.load() == 1; }));
    // The provider can recycle the number as soon as destruction completes.
    _verbs.next_qpn = old->_qpn;
    _connections.clear();
    ASSERT_NO_FATAL_FAILURE(AddConnection());
    ASSERT_EQ(old->_qpn, _connections[0]->_qpn);
    late_error();
    ASSERT_NO_FATAL_FAILURE(Queue(false, 1));
    ASSERT_NO_FATAL_FAILURE(Queue(true, 1));
    ASSERT_NO_FATAL_FAILURE(WaitIdle(1, 1));
    EXPECT_FALSE(_connections[0]->_closing.load());
    EXPECT_FALSE(_sockets.back()->Failed());
    EXPECT_FALSE(rdma::SrqWorkerBrokenForTest(_worker.get()));
}
}  // namespace
#endif  // BRPC_WITH_RDMA
