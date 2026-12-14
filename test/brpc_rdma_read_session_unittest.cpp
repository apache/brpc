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

#include "brpc_rdma_read_test_common.h"

#if BRPC_WITH_RDMA

#include <unistd.h>
#include <initializer_list>
#include "brpc/rdma/rdma_handshake.pb.h"

DEFINE_bool(rdma_test_enable, false, "Enable tests requiring RDMA hardware.");

namespace brpc {
namespace rdma {
DECLARE_int64(rdma_read_max_pending_inline_bytes);
extern int (*IbvModifyQp)(ibv_qp*, ibv_qp_attr*, ibv_qp_attr_mask);
extern int (*IbvDestroyQp)(ibv_qp*);
extern uint32_t g_rdma_recv_block_size;
extern butil::atomic<bool> g_rdma_available;
namespace v3_wire {
int FillLocalRdmaHello(const RdmaEndpoint* ep, RdmaHello* msg);
void TranslateHello(const RdmaHello& msg, ParsedHello* out);
}  // namespace v3_wire

namespace {

class RdmaReadSessionVerbsTest : public ::testing::Test {
protected:
    struct PostedWr {
        uint64_t id;
        ibv_wr_opcode opcode;
        uint32_t flags;
        uint64_t remote_addr;
        uint32_t rkey;
        std::vector<ibv_sge> sges;
    };

    static int MockPostSend(ibv_qp* qp, ibv_send_wr* first, ibv_send_wr** bad) {
        auto self = static_cast<RdmaReadSessionVerbsTest*>(qp->qp_context);
        for (ibv_send_wr* wr = first; wr != nullptr; wr = wr->next) {
            PostedWr p{wr->wr_id, wr->opcode, wr->send_flags,
                       wr->wr.rdma.remote_addr, wr->wr.rdma.rkey, {}};
            if (wr->num_sge != 0) {
                p.sges.assign(wr->sg_list, wr->sg_list + wr->num_sge);
            }
            self->posted.push_back(std::move(p));
        }
        return 0;
    }

    static int MockPostRecv(ibv_qp*, ibv_recv_wr*, ibv_recv_wr**) { return 0; }

    void SetUp() override {
        ReadTargetPoolOptions opts;
        opts.page_size = opts.arena_size = 4096;
        opts.arena_count = 1;
        opts.register_memory = [](void*, size_t, RdmaKeys* keys) {
            *keys = {9, 10};
            return 0;
        };
        opts.deregister_memory = [](void*) { return 0; };
        allocator = NewBuddyReadTargetAllocator(opts);
        ASSERT_NE(nullptr, allocator);
        ASSERT_EQ(0, AllocateImmediate(allocator.get(), 1, 0, &held_page));

        FLAGS_rdma_read_min_size = 64 * 1024;
        SocketOptions sock_opts;
        sock_opts.socket_mode = SOCKET_MODE_RDMA;
        SocketId sid;
        ASSERT_EQ(0, Socket::Create(sock_opts, &sid));
        ASSERT_EQ(0, Socket::Address(sid, &socket));
        ep = static_cast<RdmaTransport*>(socket->_transport.get())->GetRdmaEp();

        qp.qp_context = this;
        qp.context = &context;
        context.ops.post_send = MockPostSend;
        context.ops.post_recv = MockPostRecv;
        resource.qp = &qp;
        resource.max_read_sge = 2;
        resource.max_read_message_size = 10;
        resource.read_wr_capacity = 2;

        remote.rq_size = 16;
        remote.sq_size = 16;
        remote.block_size = 1024;
        remote.read_depth = 2;
        remote.max_read_segments = 8;
        remote.read_min_size = 64 * 1024;
        remote.read_max_size = 1024 * 1024;

        g_rdma_recv_block_size = sizeof(recv_buffer);
        ASSERT_EQ(0, AttachRq(2));
        ASSERT_NE(nullptr, session);
    }

    int AttachRq(uint16_t local_depth) {
        if (rq != nullptr) {
            rq->_resource = nullptr;
            ep->Reset();
        }
        rq = std::make_shared<RqConnection>(socket.get());
        ep->_connection = rq;
        rq->_receiving_enabled = true;
        rq->_resource = &resource;
        rq->_sq_size = remote.sq_size;
        rq->_rq_size = remote.rq_size;
        rq->_read_depth = local_depth;
        rq->_rbuf.resize(rq->_rq_size);
        rq->_rbuf_data.resize(rq->_rq_size, recv_buffer);
        uint32_t local_max = MaxReadBulkSize(allocator->MaxReadSize());
        int rc = rq->ApplyRemoteHello(remote, {allocator, local_max});
        session = rq->_read_session.get();
        return rc;
    }

    void TearDown() override {
        g_rdma_recv_block_size = saved_recv_block_size;
        if (rq != nullptr) {
            rq->_resource = nullptr;
            ep->Reset();
        }
        resource.qp = nullptr;
        if (socket != nullptr) {
            socket->SetFailed();
        }
    }

    void ReceiveWire(const butil::IOBuf& wire) {
        ASSERT_LE(wire.size(), sizeof(recv_buffer));
        ASSERT_EQ(wire.size(), wire.copy_to(recv_buffer, wire.size()));
        ibv_wc wc{};
        wc.opcode = IBV_WC_RECV;
        wc.byte_len = wire.size();
        ASSERT_EQ(static_cast<ssize_t>(wire.size()), rq->HandleCompletion(wc));
    }

    static butil::IOBuf BuildReadWire(uint64_t id, uint32_t bulk_size) {
        ReadFrame frame;
        frame.transfer_id = id;
        frame.inline_size = policy::RpcHeader::SIZE;
        frame.bulk_size = bulk_size;
        frame.segments.push_back({100 + id, bulk_size, 22});
        butil::IOBuf wire;
        EXPECT_EQ(0, AppendReadFrameHeader(frame, &wire));
        wire.append(MakeRpcHeader("PRPC", bulk_size, 0));
        return wire;
    }

    void ReceiveRead(uint64_t id, uint32_t bytes, ReadReceiveHandle* handle) {
        ASSERT_NO_FATAL_FAILURE(ReceiveWire(BuildReadWire(id, bytes)));
        ReadInputBatch batch;
        ASSERT_EQ(0, session->Progress(false, &batch));
        ASSERT_EQ(1u, batch.parts.size());
        ASSERT_EQ(0, batch.parts.front().allocation_error);
        *handle = std::move(batch.parts.front().handle);
        ASSERT_TRUE(handle->valid());
    }

    static void ExpectResult(ReadReceiveHandle* handle, int expected_error, size_t bytes) {
        // These tests drive completion synchronously. Detect a missing wakeup
        // before calling the blocking API.
        ASSERT_TRUE(handle->valid());
        ASSERT_EQ(ReceiveSlot::SLOT_READY,
                  handle->get()->status_butex->load(butil::memory_order_acquire));
        butil::IOBuf payload;
        int error = -1;
        ASSERT_TRUE(handle->WaitAndTake(&payload, &error));
        EXPECT_EQ(expected_error, error);
        EXPECT_EQ(bytes, payload.size());
        EXPECT_FALSE(handle->valid());
    }

    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    SocketUniquePtr socket;
    RdmaEndpoint* ep{nullptr};
    std::shared_ptr<RqConnection> rq;
    RqConnection::ReadSession* session{nullptr};
    std::shared_ptr<ReadTargetAllocator> allocator;
    ReadTarget held_page;
    RdmaResource resource;
    ParsedHello remote{};
    ibv_context context{};
    ibv_qp qp{};
    const uint32_t saved_recv_block_size{g_rdma_recv_block_size};
    char recv_buffer[2048]{};
    std::vector<PostedWr> posted;
};

struct BusyBlockProvider : RegisteredBlockProvider {
    int Allocate(size_t, MemoryBlock*) override { return EAGAIN; }
    void Deallocate(void*, size_t) override {}
};

struct LimitedBlockProvider final : BusyBlockProvider {
    explicit LimitedBlockProvider(uint64_t limit) : limit(limit) {}
    uint64_t MaxBlockSize() const override { return limit; }
    const uint64_t limit;
};

TEST(RdmaReadConfigTest, sync_allocator_enforces_provider_and_rpc_limits) {
    auto provider = std::make_shared<BusyBlockProvider>();
    auto allocator = MakeSyncReadTargetAllocator(provider);
    EXPECT_EQ(UINT64_MAX, provider->MaxBlockSize());
    EXPECT_EQ(MaxReadBulkSize(UINT64_MAX), allocator->MaxReadSize());
    ReadTarget target;
    EXPECT_EQ(EMSGSIZE, AllocateImmediate(allocator.get(), allocator->MaxReadSize() + 1,
                                         0, &target));

    allocator = MakeSyncReadTargetAllocator(std::make_shared<LimitedBlockProvider>(4));
    EXPECT_EQ(4u, allocator->MaxReadSize());
    EXPECT_EQ(EAGAIN, AllocateImmediate(allocator.get(), 4, 0, &target));
    EXPECT_EQ(EMSGSIZE, AllocateImmediate(allocator.get(), 5, 0, &target));

    allocator = MakeSyncReadTargetAllocator(std::make_shared<LimitedBlockProvider>(0));
    EXPECT_EQ(0u, allocator->MaxReadSize());
    EXPECT_EQ(EMSGSIZE, AllocateImmediate(allocator.get(), 1, 0, &target));
}

TEST_F(RdmaReadSessionVerbsTest, v3_provider_limit_selects_send_before_publication) {
    auto check = [this] {
        // Only the child sees this mock device and the custom receive allocator.
        g_rdma_available.store(true, butil::memory_order_release);
        FLAGS_rdma_read_min_size = 1;
        auto provider = std::make_shared<LimitedBlockProvider>(4);
        ASSERT_EQ(0, SetReadTargetAllocator(MakeSyncReadTargetAllocator(provider)));
        RdmaHello hello;
        ASSERT_EQ(0, v3_wire::FillLocalRdmaHello(ep, &hello));
        ASSERT_EQ(4u, hello.read_max_size());
        // The mock QP has no device from which to query responder depth.
        hello.set_responder_read_depth(2);
        remote = {};
        v3_wire::TranslateHello(hello, &remote);
        ASSERT_EQ(0, AttachRq(2));
        ASSERT_NE(nullptr, session);

        char bytes[5]{};
        butil::IOBuf rpc = MakeRpcHeader("PRPC", 5, 0);
        ASSERT_EQ(0, rpc.append_user_data_with_rdma_keys(bytes, 5, IgnoreDeleter, {1, 7}));
        butil::IOBuf original = rpc;
        ASSERT_EQ(0, rq->SetupWrite(5, &rpc));
        EXPECT_TRUE(rpc.equals(original));
        EXPECT_TRUE(session->_publication_ids.empty());

        rpc = MakeRpcHeader("PRPC", 4, 0);
        ASSERT_EQ(0, rpc.append_user_data_with_rdma_keys(bytes, 4, IgnoreDeleter, {1, 7}));
        ASSERT_EQ(0, rq->SetupWrite(4, &rpc));
        ReadFrame frame;
        ASSERT_EQ(0, ParseReadFrameHeader(rpc, 1, 4, &frame));
        EXPECT_EQ(4u, frame.bulk_size);
        ASSERT_EQ(0, session->ReleasePublication(frame.transfer_id, 0));
    };
    // Re-exec to isolate the process-wide, write-once receive allocator.
#ifdef GTEST_FLAG_SET
    GTEST_FLAG_SET(death_test_style, "threadsafe");
#else
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
#endif
    ASSERT_EXIT({
        check();
        _exit(HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(RdmaReadSessionVerbsTest, peer_capabilities_are_capped_by_local_limits) {
    remote.read_depth = UINT8_MAX;
    remote.read_max_size = UINT32_MAX;
    remote.max_read_segments = UINT32_MAX;
    ASSERT_EQ(0, AttachRq(2));
    ASSERT_NE(nullptr, session);
    EXPECT_EQ(2u, rq->_read_depth);
    EXPECT_EQ(MaxReadBulkSize(UINT32_MAX), session->_remote_read_max_size);
    EXPECT_EQ(RDMA_READ_MAX_SEGMENTS, session->_remote_max_read_segments);

    remote.read_depth = 0;
    ASSERT_EQ(0, AttachRq(2));
    EXPECT_EQ(nullptr, session);
}

TEST_F(RdmaReadSessionVerbsTest, zero_peer_receive_limit_only_disables_outbound_read) {
    FLAGS_rdma_read_min_size = 1;
    remote.read_min_size = 1;
    remote.read_max_size = 0;
    ASSERT_EQ(0, AttachRq(2));
    ASSERT_NE(nullptr, session);

    auto buf = std::make_shared<char>('s');
    butil::IOBuf rpc = MakeRpcHeader("PRPC", 1, 0);
    ASSERT_EQ(0, rpc.append_user_data_with_rdma_keys(buf.get(), 1, [buf](void*) {}, {1, 7}));
    const butil::IOBuf original = rpc;
    ASSERT_EQ(0, rq->SetupWrite(1, &rpc));
    EXPECT_TRUE(rpc.equals(original));
    EXPECT_TRUE(session->_publication_ids.empty());

    // The peer can still publish data for us to read in the other direction.
    held_page = ReadTarget();
    ReadReceiveHandle handle;
    ASSERT_NO_FATAL_FAILURE(ReceiveRead(1, 1, &handle));
    ASSERT_EQ(1u, posted.size());
    ASSERT_EQ(IBV_WR_RDMA_READ, posted.front().opcode);
    ibv_wc wc{};
    wc.opcode = IBV_WC_RDMA_READ;
    wc.wr_id = posted.front().id;
    ASSERT_EQ(0, rq->HandleCompletion(wc));
    ExpectResult(&handle, 0, 1);
}

TEST_F(RdmaReadSessionVerbsTest, publication_lifecycle_and_cursor_gc) {
    FLAGS_rdma_read_min_size = 1;
    remote.read_min_size = 1;
    ASSERT_EQ(0, AttachRq(2));
    ASSERT_NE(nullptr, session);

    auto publish_one = [&](uint64_t* out_id, std::weak_ptr<char>* life) {
        std::shared_ptr<char> buf = std::make_shared<char>('s');
        if (life != nullptr) {
            *life = buf;
        }
        butil::IOBuf rpc = MakeRpcHeader("PRPC", 1, 0);
        ASSERT_EQ(0, rpc.append_user_data_with_rdma_keys(buf.get(), 1, [buf](void*) {}, {1, 7}));
        ASSERT_EQ(0, rq->SetupWrite(1, &rpc));
        ReadFrame f;
        ASSERT_EQ(0, ParseReadFrameHeader(rpc, 1, 1, &f));
        *out_id = f.transfer_id;
    };

    uint64_t pinned_id = 0;
    std::weak_ptr<char> pinned_life;
    ASSERT_NO_FATAL_FAILURE(publish_one(&pinned_id, &pinned_life));
    EXPECT_EQ(-1, session->ReleasePublication(pinned_id ^ (UINT64_C(2) << 32), 0));
    EXPECT_EQ(EPROTO, errno);

    // Reclaim completed entries even with the oldest publication pinned.
    uint64_t a = 0, b = 0;
    for (int i = 0; i < 100; ++i) {
        ASSERT_NO_FATAL_FAILURE(publish_one(&a, nullptr));
        ASSERT_NO_FATAL_FAILURE(publish_one(&b, nullptr));
        ASSERT_EQ(0, session->ReleasePublication(b, 0));
        ASSERT_EQ(0, session->ReleasePublication(a, EAGAIN));
    }
    EXPECT_EQ(-1, session->ReleasePublication(a, 0));
    EXPECT_EQ(EPROTO, errno);
    EXPECT_LT(session->_publication_ids.size(), 25u);
    size_t live_pubs = 0;
    for (uint64_t id : session->_publication_ids) {
        if (session->FindPublication(id) != nullptr) {
            ++live_pubs;
        }
    }
    EXPECT_EQ(1u, live_pubs);
    EXPECT_EQ(1, socket->_unwritten_bytes.load());
    EXPECT_FALSE(pinned_life.expired());

    rq->_resource = nullptr;
    rq->Close(0);
    EXPECT_TRUE(pinned_life.expired());
    EXPECT_EQ(0, socket->_unwritten_bytes.load());
}

TEST_F(RdmaReadSessionVerbsTest, splits_read_at_segment_sge_and_message_limits) {
    // Custom 4-segment target allocator to exercise scatter/gather splitting across
    // 2 remote segments, 4 local SGEs, max_read_sge=2, max_read_message_size=10,
    // and _read_depth=2.
    struct FourSegAllocator : ReadTargetAllocator {
        char buf[30]{};
        ReadTargetFuture Allocate(size_t bytes, uint64_t) override {
            EXPECT_EQ(30u, bytes);
            ReadTarget out;
            size_t lens[4] = {3, 5, 12, 10};
            size_t off = 0;
            for (size_t i = 0; i < 4; ++i) {
                EXPECT_EQ(0, out.Append(buf + off, lens[i], {uint32_t(4 + i), 0}, IgnoreDeleter));
                off += lens[i];
            }
            return ReadTargetFuture::Ready(std::move(out));
        }
    };
    std::shared_ptr<FourSegAllocator> four_seg = std::make_shared<FourSegAllocator>();
    session->SetAllocatorForTesting(four_seg);

    ReadFrame multi;
    multi.transfer_id = 42;
    multi.inline_size = policy::RpcHeader::SIZE;
    multi.bulk_size = 30;
    multi.segments = {{100, 13, 11}, {800, 17, 22}};
    butil::IOBuf wire;
    ASSERT_EQ(0, AppendReadFrameHeader(multi, &wire));
    wire.append(MakeRpcHeader("PRPC", 30, 0));
    ASSERT_NO_FATAL_FAILURE(ReceiveWire(wire));

    ReadInputBatch batch;
    ASSERT_EQ(0, session->Progress(false, &batch));
    ASSERT_EQ(1u, batch.parts.size());
    ReadReceiveHandle handle = std::move(batch.parts[0].handle);
    ASSERT_TRUE(handle.valid());

    // The first WR hits the SGE limit, the next ends the first remote
    // segment. The last two cross the message-size limit and resume mid-SGE.
    const auto base = reinterpret_cast<uintptr_t>(four_seg->buf);
    auto check_wr = [&](size_t index, uint64_t addr, uint32_t rkey,
                        std::initializer_list<ibv_sge> expected) {
        SCOPED_TRACE(index);
        const PostedWr& wr = posted[index];
        EXPECT_EQ(IBV_WR_RDMA_READ, wr.opcode);
        EXPECT_EQ(addr, wr.remote_addr);
        EXPECT_EQ(rkey, wr.rkey);
        EXPECT_EQ(index % 2 ? static_cast<uint32_t>(IBV_SEND_SIGNALED) : 0u, wr.flags);
        ASSERT_EQ(expected.size(), wr.sges.size());
        size_t i = 0;
        for (const auto& sge : expected) {
            EXPECT_EQ(sge.addr, wr.sges[i].addr);
            EXPECT_EQ(sge.length, wr.sges[i].length);
            EXPECT_EQ(sge.lkey, wr.sges[i].lkey);
            ++i;
        }
    };
    ASSERT_EQ(2u, posted.size());
    check_wr(0, 100, 11, {{base, 3, 4}, {base + 3, 5, 5}});
    check_wr(1, 108, 11, {{base + 8, 5, 6}});

    ibv_wc wc{};
    wc.opcode = IBV_WC_RDMA_READ;
    wc.wr_id = posted[1].id;
    ASSERT_EQ(0, rq->HandleCompletion(wc));
    ASSERT_EQ(4u, posted.size());
    EXPECT_EQ(ReceiveSlot::SLOT_PENDING,
              handle.get()->status_butex->load(butil::memory_order_acquire));
    check_wr(2, 800, 22, {{base + 13, 7, 6}, {base + 20, 3, 7}});
    check_wr(3, 810, 22, {{base + 23, 7, 7}});
    wc.wr_id = posted[3].id;
    ASSERT_EQ(0, rq->HandleCompletion(wc));
    ExpectResult(&handle, 0, 30);
    EXPECT_EQ(0u, session->active_receive_count());
}

TEST_F(RdmaReadSessionVerbsTest, rejects_duplicate_live_id_before_allocating) {
    // The only page is held, so both out-of-order IDs remain live.
    ReadReceiveHandle first, second;
    ASSERT_NO_FATAL_FAILURE(ReceiveRead(9, 1, &first));
    ASSERT_NO_FATAL_FAILURE(ReceiveRead(3, 1, &second));
    EXPECT_EQ(2u, session->active_receive_count());

    struct CountingAllocator final : ReadTargetAllocator {
        int calls{0};
        ReadTargetFuture Allocate(size_t, uint64_t) override {
            ++calls;
            return ReadTargetFuture::Error(ENOMEM);
        }
    };
    auto counting = std::make_shared<CountingAllocator>();
    session->SetAllocatorForTesting(counting);
    ASSERT_NO_FATAL_FAILURE(ReceiveWire(BuildReadWire(9, 1)));
    ReadInputBatch batch;
    EXPECT_EQ(-1, session->Progress(false, &batch));
    EXPECT_EQ(EPROTO, errno);
    EXPECT_EQ(0, counting->calls);
}

TEST(RdmaReadConfigTest, private_queue_requires_explicit_read_opt_in) {
    GFLAGS_NAMESPACE::FlagSaver saver;
    GFLAGS_NAMESPACE::CommandLineFlagInfo info;
    ASSERT_TRUE(GFLAGS_NAMESPACE::GetCommandLineFlagInfo("rdma_enable_read", &info));
    EXPECT_EQ("false", info.default_value);

    RdmaReadCapabilities caps{};
    caps.max_message_size = 4096;
    caps.max_sge = 1;
    caps.initiator_depth = 4;
    caps.responder_depth = 4;
    caps.max_qp_wr = 20;
    caps.max_cqe = 36;
    FLAGS_rdma_enable_read = false;
    EXPECT_EQ(0u, RqConnection::ReadQueueDepth(caps, 16, 16));
    FLAGS_rdma_enable_read = true;
    EXPECT_EQ(4u, RqConnection::ReadQueueDepth(caps, 16, 16));
}

TEST(RdmaReadConfigTest, rejects_zero_allocation_timeout) {
    GFLAGS_NAMESPACE::FlagSaver saver;
    FLAGS_rdma_read_allocation_timeout_ms = 0;
    EXPECT_EQ(-1, RqConnection::GlobalInitialize());
    EXPECT_EQ(EINVAL, errno);
}

TEST_F(RdmaReadSessionVerbsTest, inline_budget_refuses_only_excess_requests) {
    FLAGS_rdma_read_max_pending_inline_bytes = 2 * policy::RpcHeader::SIZE;
    ReadReceiveHandle first, second;
    ASSERT_NO_FATAL_FAILURE(ReceiveRead(1, 1, &first));
    ASSERT_NO_FATAL_FAILURE(ReceiveRead(2, 1, &second));
    ASSERT_NO_FATAL_FAILURE(ReceiveWire(BuildReadWire(3, 1)));
    ReadInputBatch batch;
    ASSERT_EQ(0, session->Progress(false, &batch));
    ASSERT_EQ(1u, batch.parts.size());
    EXPECT_EQ(ENOBUFS, batch.parts[0].allocation_error);
    EXPECT_FALSE(batch.parts[0].handle.valid());
    EXPECT_EQ(2u, session->pending_allocation_count());
    EXPECT_EQ(2 * policy::RpcHeader::SIZE, session->pending_inline_bytes());
    EXPECT_FALSE(socket->Failed());
}

TEST_F(RdmaReadSessionVerbsTest, allocation_timer_rearms_for_next_waiter) {
    FLAGS_rdma_read_allocation_timeout_ms = 60000;
    ReadReceiveHandle first, second;
    ASSERT_NO_FATAL_FAILURE(ReceiveRead(1, 1, &first));
    ASSERT_NO_FATAL_FAILURE(ReceiveRead(2, 1, &second));
    ASSERT_TRUE(session->_has_alloc_timer);

    // Bring the head deadline forward only after both requests are queued.
    // The real timer callback wakes Progress without relying on a sleep gap.
    auto expire_head = [&] {
        const int64_t now = butil::gettimeofday_us();
        ASSERT_FALSE(session->_waiting_allocs.empty());
        session->_waiting_allocs.front()->deadline_us = now;
        ASSERT_EQ(0, session->ArmAllocTimer(now, now));
        ASSERT_TRUE(WaitUntil([&] { return rq->_read_wakeup.exchange(false); }));
        ReadInputBatch batch;
        ASSERT_EQ(0, session->Progress(true, &batch));
    };
    ASSERT_NO_FATAL_FAILURE(expire_head());
    EXPECT_EQ(1u, session->pending_allocation_count());
    EXPECT_TRUE(session->_has_alloc_timer);
    ASSERT_EQ(1u, session->_waiting_allocs.size());
    EXPECT_EQ(session->_waiting_allocs.front()->deadline_us, session->_armed_deadline_us);
    ExpectResult(&first, ENOBUFS, 0);

    ASSERT_NO_FATAL_FAILURE(expire_head());
    EXPECT_EQ(0u, session->pending_allocation_count());
    EXPECT_FALSE(session->_has_alloc_timer);
    ExpectResult(&second, ENOBUFS, 0);
    EXPECT_FALSE(socket->Failed());
}

class RdmaReadPromiseTest : public RdmaReadSessionVerbsTest {
protected:
    struct CustomAsyncAllocator final : ReadTargetAllocator {
        char buf[16]{};
        std::vector<ReadTargetPromise> pending;
        butil::atomic<int> cancel_hooks{0};
        bool prefill_ready{false};
        int prefill_error{0};
        std::function<void()> on_cancel_extra;

        ReadTargetFuture Allocate(size_t bytes, uint64_t) override {
            auto pair = MakeReadTargetPromise();
            if (prefill_ready) {
                ReadTarget out;
                EXPECT_EQ(0, out.Append(buf, bytes, {33, 0}, IgnoreDeleter));
                EXPECT_TRUE(pair.first.SetValue(std::move(out)));
                return std::move(pair.second);
            }
            if (prefill_error != 0) {
                EXPECT_TRUE(pair.first.SetError(prefill_error));
                return std::move(pair.second);
            }
            std::function<void()> extra = on_cancel_extra;
            pair.first.OnCancel([this, extra] {
                cancel_hooks.fetch_add(1, butil::memory_order_relaxed);
                if (extra != nullptr) {
                    extra();
                }
            });
            pending.push_back(std::move(pair.first));
            return std::move(pair.second);
        }
    };
    std::shared_ptr<CustomAsyncAllocator> custom = std::make_shared<CustomAsyncAllocator>();

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(RdmaReadSessionVerbsTest::SetUp());
        session->SetAllocatorForTesting(custom);
        FLAGS_rdma_read_allocation_timeout_ms = 60000;
    }

    void GrantLast() {
        ASSERT_FALSE(custom->pending.empty());
        ReadTarget granted;
        ASSERT_EQ(0, granted.Append(custom->buf, 8, {33, 0}, IgnoreDeleter));
        posted.clear();
        ASSERT_TRUE(custom->pending.back().SetValue(std::move(granted)));
        ASSERT_TRUE(rq->_read_wakeup.exchange(false));
        ReadInputBatch batch;
        ASSERT_EQ(0, session->Progress(true, &batch));
        EXPECT_EQ(8u, batch.new_bytes);
    }

    void CompleteRead(ReadReceiveHandle* handle) {
        ASSERT_EQ(1u, posted.size());
        ASSERT_EQ(IBV_WR_RDMA_READ, posted[0].opcode);
        ibv_wc wc{};
        wc.opcode = IBV_WC_RDMA_READ;
        wc.wr_id = posted[0].id;
        ASSERT_EQ(0, rq->HandleCompletion(wc));
        ExpectResult(handle, 0, 8);
    }
};

TEST_F(RdmaReadPromiseTest, back_to_back_grants_reuse_unfired_timer) {
    bthread_timer_t first_timer{};
    for (uint64_t id : {11, 12}) {
        SCOPED_TRACE(id);
        ReadReceiveHandle handle;
        ASSERT_NO_FATAL_FAILURE(ReceiveRead(id, 8, &handle));
        EXPECT_EQ(1u, session->pending_allocation_count());
        ASSERT_TRUE(session->_has_alloc_timer);
        if (id == 11) {
            first_timer = session->_alloc_timer;
            EXPECT_TRUE(posted.empty());
        } else {
            EXPECT_EQ(first_timer, session->_alloc_timer);
        }
        ASSERT_NO_FATAL_FAILURE(GrantLast());
        EXPECT_EQ(0u, session->pending_allocation_count());
        EXPECT_TRUE(session->_has_alloc_timer);
        ASSERT_NO_FATAL_FAILURE(CompleteRead(&handle));
    }
}

TEST_F(RdmaReadPromiseTest, timeout_cancels_promise_and_clears_fired_timer) {
    FLAGS_rdma_read_allocation_timeout_ms = 100;
    ReadReceiveHandle handle;
    ASSERT_NO_FATAL_FAILURE(ReceiveRead(12, 8, &handle));
    ASSERT_TRUE(WaitUntil([&] { return rq->_read_wakeup.exchange(false); }));
    ReadInputBatch batch;
    ASSERT_EQ(0, session->Progress(true, &batch));
    EXPECT_FALSE(session->_has_alloc_timer);
    EXPECT_EQ(1, custom->cancel_hooks.load(butil::memory_order_relaxed));
    ASSERT_EQ(1u, custom->pending.size());
    EXPECT_TRUE(custom->pending.back().IsCancelled());
    ExpectResult(&handle, ENOBUFS, 0);
}

TEST_F(RdmaReadPromiseTest, resolved_promises_bypass_pending_inline_budget) {
    constexpr size_t inline_bytes = policy::RpcHeader::SIZE;
    FLAGS_rdma_read_max_pending_inline_bytes = inline_bytes;
    ReadReceiveHandle slow, ready;
    ASSERT_NO_FATAL_FAILURE(ReceiveRead(13, 8, &slow));
    EXPECT_EQ(1u, session->pending_allocation_count());
    EXPECT_EQ(inline_bytes, session->pending_inline_bytes());

    custom->prefill_ready = true;
    ASSERT_NO_FATAL_FAILURE(ReceiveRead(14, 8, &ready));
    ASSERT_NO_FATAL_FAILURE(CompleteRead(&ready));

    custom->prefill_ready = false;
    uint64_t id = 15;
    for (int error : {EAGAIN, ENOMEM}) {
        SCOPED_TRACE(error);
        custom->prefill_error = error;
        ASSERT_NO_FATAL_FAILURE(ReceiveWire(BuildReadWire(id++, 8)));
        ReadInputBatch batch;
        ASSERT_EQ(0, session->Progress(false, &batch));
        ASSERT_EQ(1u, batch.parts.size());
        EXPECT_EQ(error, batch.parts.front().allocation_error);
    }
    EXPECT_EQ(1u, session->pending_allocation_count());
    EXPECT_EQ(inline_bytes, session->pending_inline_bytes());
}

TEST_F(RdmaReadPromiseTest, releases_completed_slot_behind_slow_head) {
    ReadReceiveHandle slow, second;
    ASSERT_NO_FATAL_FAILURE(ReceiveRead(13, 8, &slow));
    ASSERT_NO_FATAL_FAILURE(ReceiveRead(17, 8, &second));
    ASSERT_EQ(2u, session->pending_allocation_count());
    ASSERT_EQ(2u, session->_waiting_allocs.size());
    std::weak_ptr<ReceiveSlot> second_slot = session->_waiting_allocs.back();

    ASSERT_NO_FATAL_FAILURE(GrantLast());
    EXPECT_EQ(1u, session->pending_allocation_count());
    EXPECT_EQ(1u, session->_waiting_allocs.size());
    ASSERT_NO_FATAL_FAILURE(CompleteRead(&second));
    EXPECT_TRUE(second_slot.expired());

    ASSERT_TRUE(custom->pending.front().SetError(ECANCELED));
    ReadInputBatch batch;
    ASSERT_EQ(0, session->Progress(true, &batch));
    ExpectResult(&slow, ECANCELED, 0);
    EXPECT_TRUE(session->_waiting_allocs.empty());
}

TEST_F(RdmaReadPromiseTest, expiry_takes_precedence_over_late_allocator_error) {
    ReadReceiveHandle handle;
    ASSERT_NO_FATAL_FAILURE(ReceiveRead(18, 8, &handle));
    ASSERT_EQ(1u, session->_waiting_allocs.size());
    session->_waiting_allocs.front()->deadline_us = butil::gettimeofday_us() - 1;
    ASSERT_EQ(1u, custom->pending.size());
    ASSERT_TRUE(custom->pending.back().SetError(ENOMEM));
    ReadInputBatch batch;
    ASSERT_EQ(0, session->Progress(true, &batch));
    ExpectResult(&handle, ENOBUFS, 0);
}

TEST_F(RdmaReadPromiseTest, failure_wakes_all_consumers_before_cancel_hooks) {
    auto consumers_woken = std::make_shared<bthread::CountdownEvent>(2);
    auto cancel_wait_ok = std::make_shared<butil::atomic<int>>(0);
    custom->on_cancel_extra = [consumers_woken, cancel_wait_ok] {
        if (consumers_woken->timed_wait(butil::seconds_from_now(3)) == 0) {
            cancel_wait_ok->fetch_add(1, butil::memory_order_release);
        }
    };
    ReadReceiveHandle first, second;
    ASSERT_NO_FATAL_FAILURE(ReceiveRead(19, 8, &first));
    ASSERT_NO_FATAL_FAILURE(ReceiveRead(20, 8, &second));
    ASSERT_EQ(2u, session->_waiting_allocs.size());
    const auto slot1 = session->_waiting_allocs.front();
    const auto slot2 = session->_waiting_allocs.back();
    auto wait = [consumers_woken](ReadReceiveHandle* handle) {
        butil::IOBuf payload;
        int error = 0;
        bool ok = handle->WaitAndTake(&payload, &error);
        consumers_woken->signal();
        return ok;
    };
    auto w1 = std::async(std::launch::async, wait, &first);
    auto w2 = std::async(std::launch::async, wait, &second);
    // Ensure the futures can join even if a wakeup assertion fails.
    BRPC_SCOPE_EXIT {
        slot1->Signal(ReceiveSlot::SLOT_FAILED);
        slot2->Signal(ReceiveSlot::SLOT_FAILED);
    };
    ASSERT_TRUE(WaitUntil([&] {
        return slot1->status_butex->load(butil::memory_order_acquire) ==
                   ReceiveSlot::SLOT_WAITING &&
               slot2->status_butex->load(butil::memory_order_acquire) ==
                   ReceiveSlot::SLOT_WAITING;
    }));
    session->Fail(ECONNRESET);
    ASSERT_EQ(std::future_status::ready, w1.wait_for(std::chrono::seconds(3)));
    ASSERT_EQ(std::future_status::ready, w2.wait_for(std::chrono::seconds(3)));
    EXPECT_FALSE(w1.get());
    EXPECT_FALSE(w2.get());
    EXPECT_EQ(2, cancel_wait_ok->load(butil::memory_order_acquire));
}

TEST_F(RdmaReadSessionVerbsTest, socket_failure_wakes_consumer_and_unblocks_fifo_before_close) {
    auto shared_pool = NewBuddyReadTargetAllocator(MakePoolOptions(2));
    ASSERT_NE(nullptr, shared_pool);
    session->SetAllocatorForTesting(shared_pool);
    session->_local_read_max_size = 2 * TEST_PAGE;
    ReadTarget occupied;
    ASSERT_EQ(0, AllocateImmediate(shared_pool.get(), TEST_PAGE, 0, &occupied));

    DestroyingPtr<policy::RpcMessage> msg(policy::RpcMessage::Get());
    ASSERT_NO_FATAL_FAILURE(ReceiveRead(1, 2 * TEST_PAGE, &msg->read_handle));
    ASSERT_EQ(1u, session->_waiting_allocs.size());
    const auto slot = session->_waiting_allocs.front();

    // The healthy request fits in the free page but cannot bypass the head.
    ReadTargetFuture healthy = shared_pool->Allocate(TEST_PAGE, 0);
    ASSERT_FALSE(healthy.IsImmediate());
    auto waiter = std::async(std::launch::async, [&] {
        return msg->WaitForRead(socket.get());
    });
    BRPC_SCOPE_EXIT { slot->Signal(ReceiveSlot::SLOT_FAILED); };
    ASSERT_TRUE(WaitUntil([&] {
        return slot->status_butex->load(butil::memory_order_acquire) ==
               ReceiveSlot::SLOT_WAITING;
    }));
    ASSERT_EQ(0, socket->SetFailed(ECONNRESET, "peer closed"));
    ASSERT_EQ(std::future_status::ready, waiter.wait_for(std::chrono::seconds(3)));
    EXPECT_FALSE(waiter.get());

    // The live socket reference delays Close(), but the failed head must
    // already have been removed from the allocator queue.
    ReadTarget healthy_target;
    ASSERT_EQ(0, WaitFuture(&healthy, &healthy_target));
    EXPECT_EQ(TEST_PAGE, healthy_target.size());
}

TEST_F(RdmaReadSessionVerbsTest, failed_qp_destroy_releases_sources_only_after_reset) {
    // Exercise both endpoint detach and direct shared_ptr destruction.
    struct TeardownCase {
        int reset_err;
        bool via_detach;
    };
    const TeardownCase cases[] = {
        {0, true},
        {EIO, true},
        {EIO, false},
    };
    for (const TeardownCase& tc : cases) {
        SCOPED_TRACE(tc.reset_err);
        SCOPED_TRACE(tc.via_detach);
        SocketOptions sock_opts;
        sock_opts.socket_mode = SOCKET_MODE_RDMA;
        SocketId sid;
        ASSERT_EQ(0, Socket::Create(sock_opts, &sid));
        SocketUniquePtr s;
        ASSERT_EQ(0, Socket::Address(sid, &s));
        RdmaEndpoint* sub_ep = static_cast<RdmaTransport*>(s->_transport.get())->GetRdmaEp();
        std::shared_ptr<RqConnection> conn(new RqConnection(s.get()), &RqConnection::Destroy);
        if (tc.via_detach) {
            sub_ep->_connection = conn;
        }

        // This QP only exercises teardown and can outlive the fixture.
        auto test_qp = new ibv_qp{};
        conn->_resource = new RdmaResource;
        conn->_resource->qp = test_qp;
        conn->_resource->read_wr_capacity = 2;
        conn->_sq_size = remote.sq_size;
        conn->_rq_size = remote.rq_size;
        conn->_read_depth = 2;
        FLAGS_rdma_read_min_size = 1;
        remote.read_min_size = 1;
        ASSERT_EQ(0, conn->ApplyRemoteHello(remote, {allocator, 1024 * 1024}));

        std::shared_ptr<char> src_mem = std::make_shared<char>('p');
        std::weak_ptr<char> src_life = src_mem;
        butil::IOBuf rpc = MakeRpcHeader("PRPC", 1, 0);
        ASSERT_EQ(0, rpc.append_user_data_with_rdma_keys(
            src_mem.get(), 1, [src_mem](void*) {}, {17, 23}));
        src_mem.reset();
        ASSERT_EQ(0, conn->SetupWrite(1, &rpc));
        EXPECT_EQ(1, s->_unwritten_bytes.load());

        static int s_reset_rc = 0;
        static int s_destroy_calls = 0;
        s_reset_rc = tc.reset_err;
        s_destroy_calls = 0;
        int (*orig_destroy)(ibv_qp*) = IbvDestroyQp;
        int (*orig_modify)(ibv_qp*, ibv_qp_attr*, ibv_qp_attr_mask) = IbvModifyQp;
        BRPC_SCOPE_EXIT {
            IbvDestroyQp = orig_destroy;
            IbvModifyQp = orig_modify;
        };
        IbvDestroyQp = [](ibv_qp*) {
            return (++s_destroy_calls == 1) ? EBUSY : 0;
        };
        IbvModifyQp = [](ibv_qp*, ibv_qp_attr* attr, ibv_qp_attr_mask) {
            EXPECT_EQ(IBV_QPS_RESET, attr->qp_state);
            return s_reset_rc;
        };

        std::weak_ptr<RqConnection> weak_conn = conn;
        conn.reset();
        if (tc.via_detach) {
            sub_ep->Reset();
        }
        EXPECT_EQ(0, s->_unwritten_bytes.load());
        EXPECT_TRUE(weak_conn.expired());
        if (tc.reset_err == 0) {
            EXPECT_EQ(2, s_destroy_calls);
            EXPECT_TRUE(src_life.expired());
            delete test_qp;
        } else {
            EXPECT_EQ(1, s_destroy_calls);
            EXPECT_FALSE(src_life.expired());
        }
        s->SetFailed();
    }
}

}  // namespace
}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_WITH_RDMA

int main(int argc, char** argv) {
    return brpc::rdma_test::RunRdmaReadTests(argc, argv);
}
