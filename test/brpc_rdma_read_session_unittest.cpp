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

#include <limits.h>
#include <sys/socket.h>
#include <unistd.h>
#include <initializer_list>
#include "brpc/global.h"
#include "brpc/handshake/rdma_handshake.h"
#include "brpc/input_messenger.h"

DEFINE_bool(rdma_test_enable, false, "Enable tests requiring RDMA hardware.");

namespace brpc {
namespace rdma {
DECLARE_bool(rdma_recv_zerocopy);
DECLARE_bool(rdma_memory_pool_user_specified_memory);
DECLARE_int32(rdma_memory_pool_buckets);
DECLARE_int64(rdma_read_max_pending_inline_bytes);
void DestroyBlockPool();
extern int (*IbvModifyQp)(ibv_qp*, ibv_qp_attr*, ibv_qp_attr_mask);
extern int (*IbvDestroyQp)(ibv_qp*);
extern uint32_t g_rdma_recv_block_size;
extern butil::atomic<bool> g_rdma_available;

namespace {

constexpr size_t kRecvBufferSize = 2048;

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
        SetUpWithBlockType(0);
    }

    void SetUpWithBlockType(int block_type) {
        if (!FLAGS_rdma_test_enable) {
            FLAGS_rdma_memory_pool_user_specified_memory = true;
            auto register_region = [](void*, size_t, RdmaAccess, MemoryRegistration* keys) {
                *keys = {11, 0};
                return true;
            };
            ASSERT_TRUE(InitBlockPool(register_region, RdmaAccess::LOCAL_ONLY));
            owns_block_pool = true;
            void* region = nullptr;
            ASSERT_EQ(0, posix_memalign(&region, 4096, 1024 * 1024));
            ASSERT_EQ(region, UserExtendBlockPool(region, 1, block_type));
        }
        recv_buffer = static_cast<char*>(AllocBlock(GetBlockSize(block_type)));
        ASSERT_NE(nullptr, recv_buffer);

        ReadTargetPoolOptions opts;
        opts.page_size = opts.arena_size = 4096;
        opts.arena_count = 1;
        allocator = MakeTestBuddyPool(opts);
        ASSERT_NE(nullptr, allocator);
        ASSERT_EQ(0, AllocateImmediate(allocator.get(), 1, 0, &held_page));

        FLAGS_rdma_read_min_size = 64 * 1024;
        SocketOptions sock_opts;
        sock_opts.socket_mode = SOCKET_MODE_RDMA;
        SocketId sid;
        ASSERT_EQ(0, Socket::Create(sock_opts, &sid));
        ASSERT_EQ(0, Socket::Address(sid, &socket));
        ep = RdmaTransport::Get(socket)->GetRdmaEp();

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

        g_rdma_recv_block_size = kRecvBufferSize;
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
        if (recv_buffer != nullptr) {
            EXPECT_EQ(0, DeallocBlock(recv_buffer));
            recv_buffer = nullptr;
        }
        if (owns_block_pool) {
            DestroyBlockPool();
        }
    }

    void ReceiveWire(const butil::IOBuf& wire) {
        ASSERT_LE(wire.size(), kRecvBufferSize);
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
    bool owns_block_pool{false};
    char* recv_buffer{nullptr};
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
        qp.qp_num = 1;
        auto& caps = const_cast<RdmaReadCapabilities&>(GetRdmaReadCapabilities());
        caps.responder_depth = 2;
        RdmaHandshakeProtocol client(ep, 3, true);
        RdmaHandshakeProtocol server(ep, 3, false);
        std::string payload;
        ASSERT_EQ(handshake::STEP_OK, client.BuildHello(true, &payload));
        ASSERT_EQ(handshake::STEP_OK, server.ParseHello(payload));
        remote = server.remote();
        ASSERT_EQ(2u, remote.read_depth);
        ASSERT_EQ(4u, remote.read_max_size);
        ASSERT_EQ(0, AttachRq(2));
        ASSERT_NE(nullptr, session);

        char bytes[5]{};
        butil::IOBuf rpc = MakeRpcHeader("PRPC", 5, 0);
        ASSERT_EQ(0, AppendRegisteredMemory(&rpc, bytes, 5, IgnoreDeleter, {1, 7},
                                            RdmaAccess::REMOTE_READ));
        butil::IOBuf original = rpc;
        auto* adapter = AdapterTransport::Get(socket.get());
        ASSERT_TRUE(ep->CommitUpgrade());
        adapter->handshake_session()->set_phase(handshake::ESTABLISHED);
        ASSERT_EQ(0, adapter->SetupWrite(5, &rpc));
        EXPECT_TRUE(rpc.equals(original));
        EXPECT_TRUE(session->_publication_ids.empty());

        rpc = MakeRpcHeader("PRPC", 4, 0);
        ASSERT_EQ(0, AppendRegisteredMemory(&rpc, bytes, 4, IgnoreDeleter, {1, 7},
                                            RdmaAccess::REMOTE_READ));
        ASSERT_EQ(0, adapter->SetupWrite(4, &rpc));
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

TEST_F(RdmaReadSessionVerbsTest, negotiated_read_requires_a_receive_allocator) {
    RqConnection conn(socket.get());
    conn._resource = &resource;
    BRPC_SCOPE_EXIT { conn._resource = nullptr; };
    conn._read_depth = 2;
    errno = 0;
    EXPECT_EQ(-1, conn.ApplyRemoteHello(remote, {}));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_FALSE(conn.one_sided_enabled());
}

TEST_F(RdmaReadSessionVerbsTest, zero_peer_receive_limit_only_disables_outbound_read) {
    FLAGS_rdma_read_min_size = 1;
    remote.read_min_size = 1;
    remote.read_max_size = 0;
    ASSERT_EQ(0, AttachRq(2));
    ASSERT_NE(nullptr, session);

    auto buf = std::make_shared<char>('s');
    butil::IOBuf rpc = MakeRpcHeader("PRPC", 1, 0);
    ASSERT_EQ(0, AppendRegisteredMemory(&rpc, buf.get(), 1, [buf](void*) {}, {1, 7},
                                        RdmaAccess::REMOTE_READ));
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
        ASSERT_EQ(0, AppendRegisteredMemory(&rpc, buf.get(), 1, [buf](void*) {}, {1, 7},
                                            RdmaAccess::REMOTE_READ));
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
    rq->Close();
    EXPECT_TRUE(pinned_life.expired());
    EXPECT_EQ(0, socket->_unwritten_bytes.load());
}

TEST_F(RdmaReadSessionVerbsTest, read_results_validate_records_and_count_only_completed_bytes) {
    using Session = RqConnection::ReadSession;
    const uint32_t bytes = remote.read_min_size;
    for (uint32_t kind : {Session::READ_DONE_IMM, Session::READ_REJECTED_IMM}) {
        SCOPED_TRACE(kind);
        auto data = std::make_shared<std::vector<char>>(bytes);
        butil::IOBuf rpc = MakeRpcHeader("PRPC", bytes, 0);
        ASSERT_EQ(0, AppendRegisteredMemory(
            &rpc, data->data(), bytes, [data](void*) {}, {1, 7}, RdmaAccess::REMOTE_READ));
        ASSERT_EQ(0, rq->SetupWrite(bytes, &rpc));
        ReadFrame frame;
        ASSERT_EQ(0, ParseReadFrameHeader(rpc, 1, bytes, &frame));
        const uint64_t id = frame.transfer_id;
        const size_t size = Session::ReadResultSize(kind);
        uint32_t record[3];
        auto expect_invalid = [&](size_t len) {
            errno = 0;
            EXPECT_EQ(-1, session->HandleReadResults(kind, record, len));
            EXPECT_EQ(EPROTO, errno);
        };
        butil::RawPacker(record).pack64(id).pack32(EAGAIN);
        expect_invalid(0);
        expect_invalid(size - 1);
        butil::RawPacker(record).pack64(id ^ (UINT64_C(2) << 32)).pack32(EAGAIN);
        expect_invalid(size);  // Unknown transfer.
        if (kind == Session::READ_REJECTED_IMM) {
            butil::RawPacker(record).pack64(id).pack32(0);
            expect_invalid(size);
            butil::RawPacker(record).pack64(id).pack32(uint32_t(INT_MAX) + 1);
            expect_invalid(size);
        }
        ASSERT_EQ(bytes, socket->_unwritten_bytes.load());
        butil::RawPacker(record).pack64(id).pack32(EAGAIN);
        ASSERT_EQ(0, session->HandleReadResults(kind, record, size));
        EXPECT_EQ(0, socket->_unwritten_bytes.load());
        expect_invalid(size);  // Duplicate transfer.
        socket->UpdateStatsEverySecond(butil::monotonic_time_ms());
        SocketStat stat;
        socket->GetStat(&stat);
        EXPECT_EQ(kind == Session::READ_DONE_IMM ? bytes : 0u, stat.out_size_s);
    }
}

class RdmaReadLargeBlockTest : public RdmaReadSessionVerbsTest {
protected:
    void SetUp() override {
        if (FLAGS_rdma_test_enable) {
            // Hardware initialization owns the block pool and IOBuf hooks.
            GTEST_SKIP();
        }
        FLAGS_rdma_memory_pool_buckets = 1;
        SetUpWithBlockType(1);
        g_rdma_recv_block_size = GetBlockSize(1) - IOBUF_BLOCK_HEADER_LEN;
    }
};

TEST_F(RdmaReadLargeBlockTest, control_slot_reuses_large_block_for_rejections) {
    using Session = RqConnection::ReadSession;
    const auto allocate = butil::iobuf::blockmem_allocate.load(butil::memory_order_acquire);
    const auto deallocate = butil::iobuf::blockmem_deallocate.load(butil::memory_order_acquire);
    InstallIOBufHooksForTest();
    BRPC_SCOPE_EXIT {
        rq->_resource = nullptr;
        rq->Close();
        butil::iobuf::blockmem_allocate.store(allocate, butil::memory_order_release);
        butil::iobuf::blockmem_deallocate.store(deallocate, butil::memory_order_release);
    };

    const Session::ReadResult done{1, 0};
    ASSERT_EQ(1, session->SendReadResults(&done, 1));
    ASSERT_EQ(1u, posted.size());
    ASSERT_EQ(1u, posted[0].sges.size());
    EXPECT_EQ(11u, posted[0].sges[0].lkey);
    EXPECT_EQ(Session::ReadResultSize(Session::READ_DONE_IMM), posted[0].sges[0].length);
    EXPECT_EQ(g_rdma_recv_block_size, session->_control_slots[0].size());

    ibv_wc sent{};
    sent.opcode = IBV_WC_SEND;
    sent.wr_id = posted[0].id;
    ASSERT_EQ(0, rq->HandleCompletion(sent));
    const Session::ReadResult rejected[] = {{2, EAGAIN}, {3, ENOMEM}};
    ASSERT_EQ(2, session->SendReadResults(rejected, 2));
    ASSERT_EQ(2u, posted.size());
    ASSERT_EQ(1u, posted[1].sges.size());
    EXPECT_EQ(posted[0].id, posted[1].id);
    EXPECT_EQ(posted[0].sges[0].addr, posted[1].sges[0].addr);
    EXPECT_EQ(2 * Session::ReadResultSize(Session::READ_REJECTED_IMM),
              posted[1].sges[0].length);
}

TEST_F(RdmaReadSessionVerbsTest, reposts_receive_before_returning_credits) {
    rq->_remote_rq_window_size.store(0);
    session->_remote_control_credits = 0;
    const int wakeups = socket->_epollout_butex->load();
    qp.qp_context = rq.get();
    context.ops.post_recv = [](ibv_qp* qp, ibv_recv_wr*, ibv_recv_wr**) {
        auto* conn = static_cast<RqConnection*>(qp->qp_context);
        EXPECT_EQ(0, conn->_remote_rq_window_size.load());
        EXPECT_EQ(0u, conn->_read_session->_remote_control_credits);
        return 0;
    };

    ibv_wc ack{};
    ack.opcode = IBV_WC_RECV;
    ack.wc_flags = IBV_WC_WITH_IMM;
    ack.imm_data = butil::HostToNet32((1u << 16) | 1u);
    ASSERT_EQ(0, rq->HandleCompletion(ack));
    EXPECT_EQ(1u, rq->_rq_received);
    EXPECT_EQ(1, rq->_remote_rq_window_size.load());
    EXPECT_EQ(1u, session->_remote_control_credits);
    EXPECT_EQ(wakeups + 1, socket->_epollout_butex->load());
}

TEST_F(RdmaReadSessionVerbsTest, control_send_completions_resume_read_admission) {
    using Session = RqConnection::ReadSession;
    constexpr size_t slots = Session::MAX_CONTROL_SLOTS;
    constexpr size_t limit = Session::MAX_PENDING_RESULTS;
    FLAGS_rdma_recv_zerocopy = false;
    session->SetAllocatorForTesting(
        MakeSyncReadTargetAllocator(std::make_shared<BusyBlockProvider>()));

    // Force one rejection per SEND and leave all local slots in flight.
    ReadInputBatch batch;
    for (size_t i = 0; i < slots; ++i) {
        ASSERT_NO_FATAL_FAILURE(ReceiveWire(BuildReadWire(i + 1, 1)));
        ASSERT_EQ(0, session->Progress(false, &batch));
        ASSERT_EQ(i + 1, posted.size());
        ASSERT_EQ(IBV_WR_SEND_WITH_IMM, posted.back().opcode);
    }
    EXPECT_EQ(0u, session->_remote_control_credits);

    // Fill the pending result queue and leave one frame undecoded.
    butil::IOBuf burst;
    for (size_t i = 0; i <= limit; ++i) {
        burst.append(BuildReadWire(slots + i + 1, 1));
    }
    ASSERT_NO_FATAL_FAILURE(ReceiveWire(burst));
    ASSERT_EQ(0, session->Progress(false, &batch));
    EXPECT_EQ(limit, batch.parts.size());
    EXPECT_EQ(limit, session->_pending_read_results.size());
    EXPECT_TRUE(session->_waiting_for_control);
    EXPECT_EQ(1u, session->_held_data_credits);
    EXPECT_FALSE(rq->_received.empty());

    // Remote credits alone cannot release local SEND buffers.
    ibv_wc ack{};
    ack.opcode = IBV_WC_RECV;
    ack.wc_flags = IBV_WC_WITH_IMM;
    ack.imm_data = butil::HostToNet32(slots << 16);
    ASSERT_EQ(0, rq->HandleCompletion(ack));
    ASSERT_EQ(0, session->Progress(false, &batch));
    EXPECT_EQ(slots, session->_remote_control_credits);
    EXPECT_EQ(slots, posted.size());
    EXPECT_TRUE(session->_waiting_for_control);
    EXPECT_TRUE(batch.parts.empty());

    // Reuse the first slot to batch the queued results, then the second
    // slot to send the result of the newly admitted frame.
    ibv_wc sent{};
    sent.opcode = IBV_WC_SEND;
    sent.wr_id = posted[0].id;
    ASSERT_EQ(0, rq->HandleCompletion(sent));
    ASSERT_EQ(0, session->Progress(false, &batch));
    ASSERT_EQ(slots + 1, posted.size());
    ASSERT_EQ(1u, posted.back().sges.size());
    EXPECT_EQ(limit * Session::ReadResultSize(Session::READ_REJECTED_IMM),
              posted.back().sges[0].length);
    EXPECT_FALSE(session->_waiting_for_control);
    EXPECT_EQ(0u, session->_held_data_credits);
    EXPECT_TRUE(rq->_received.empty());
    ASSERT_EQ(1u, batch.parts.size());
    EXPECT_EQ(EAGAIN, batch.parts[0].allocation_error);
    ASSERT_EQ(1u, session->_pending_read_results.size());
    EXPECT_EQ(slots + limit + 1, session->_pending_read_results.front().id);

    sent.wr_id = posted[1].id;
    ASSERT_EQ(0, rq->HandleCompletion(sent));
    ASSERT_EQ(0, session->Progress(false, &batch));
    EXPECT_EQ(slots + 2, posted.size());
    EXPECT_TRUE(session->_pending_read_results.empty());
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

TEST(RdmaReadConfigTest, minimum_size_is_positive_and_startup_only) {
    GFLAGS_NAMESPACE::FlagSaver saver;
    GFLAGS_NAMESPACE::CommandLineFlagInfo info;
    ASSERT_TRUE(GFLAGS_NAMESPACE::GetCommandLineFlagInfo("rdma_read_min_size", &info));
    EXPECT_FALSE(info.has_validator_fn);
    FLAGS_rdma_read_min_size = 0;
    errno = 0;
    EXPECT_EQ(-1, RdmaEndpoint::GlobalInitialize());
    EXPECT_EQ(EINVAL, errno);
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
    ASSERT_EQ(1u, session->pending_allocation_count());
    EXPECT_TRUE(session->_has_alloc_timer);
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
    std::weak_ptr<ReceiveSlot> second_slot = session->_waiting_allocs.back();

    ASSERT_NO_FATAL_FAILURE(GrantLast());
    EXPECT_EQ(1u, session->pending_allocation_count());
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
    auto shared_pool = MakeTestBuddyPool(MakePoolOptions(2));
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

TEST_F(RdmaReadSessionVerbsTest, postponed_tcp_eof_wakes_waiter_and_preserves_ready_response) {
    GlobalInitializeOrDie();
    socket->set_user(get_client_side_messenger());
    BRPC_SCOPE_EXIT { socket->set_user(nullptr); };
    ASSERT_TRUE(socket->CreatedByConnect());
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    ASSERT_EQ(0, socket->ResetFileDescriptor(fds[0]));
    close(fds[1]);

    auto pool = MakeTestBuddyPool(MakePoolOptions(2));
    session->SetAllocatorForTesting(pool);
    session->_local_read_max_size = 2 * TEST_PAGE;
    DestroyingPtr<policy::RpcMessage> ready(policy::RpcMessage::Get());
    ASSERT_NO_FATAL_FAILURE(ReceiveRead(1, 8, &ready->read_handle));
    ASSERT_EQ(1u, posted.size());
    ibv_wc wc{};
    wc.opcode = IBV_WC_RDMA_READ;
    wc.wr_id = posted.front().id;
    ASSERT_EQ(0, rq->HandleCompletion(wc));
    socket->ReAddress(&ready->_socket);
    socket->PostponeEOF();

    // The ready response holds one page. A two-page READ blocks the FIFO.
    DestroyingPtr<policy::RpcMessage> waiting(policy::RpcMessage::Get());
    ASSERT_NO_FATAL_FAILURE(ReceiveRead(2, 2 * TEST_PAGE, &waiting->read_handle));
    socket->ReAddress(&waiting->_socket);
    socket->PostponeEOF();
    ASSERT_EQ(1u, session->pending_allocation_count());
    ReadTargetFuture healthy = pool->Allocate(TEST_PAGE, 0);
    ASSERT_FALSE(healthy.IsImmediate());
    const auto slot = session->_waiting_allocs.front();
    auto waiter = std::async(std::launch::async, [&] {
        return waiting->WaitForRead(socket.get());
    });
    BRPC_SCOPE_EXIT { slot->Signal(ReceiveSlot::SLOT_FAILED); };
    ASSERT_TRUE(WaitUntil([&] {
        return slot->status_butex->load(butil::memory_order_acquire) == ReceiveSlot::SLOT_WAITING;
    }));

    ASSERT_TRUE(rq->IsWritable());
    ASSERT_TRUE(ep->CommitUpgrade());
    AdapterTransport::Get(socket.get())->handshake_session()->set_phase(handshake::ESTABLISHED);
    AdapterTransport::OnNewDataFromTcp(socket.get());
    ASSERT_TRUE(rq->_eof.load());
    ASSERT_FALSE(socket->Failed());
    ASSERT_EQ(ReceiveSlot::SLOT_FAILED, slot->status_butex->load());
    ASSERT_EQ(std::future_status::ready, waiter.wait_for(std::chrono::seconds(3)));
    EXPECT_FALSE(waiter.get());
    waiting.reset();
    ReadTarget granted;
    ASSERT_EQ(0, WaitFuture(&healthy, &granted));

    // An eligible READ must stay intact and queued until the last CheckEOF().
    const uint32_t bytes = remote.read_min_size;
    std::vector<char> data(bytes);
    butil::IOBuf rpc = MakeRpcHeader("PRPC", bytes, 0);
    ASSERT_EQ(0, AppendRegisteredMemory(&rpc, data.data(), bytes, IgnoreDeleter, {1, 7},
                                        RdmaAccess::REMOTE_READ));
    const butil::IOBuf original = rpc;
    ASSERT_EQ(0, rq->SetupWrite(bytes, &rpc));
    EXPECT_TRUE(session->_publication_ids.empty());
    EXPECT_FALSE(rq->IsWritable());
    const size_t before = posted.size();
    butil::IOBuf* from = &rpc;
    EXPECT_EQ(-1, rq->Send(&from, 1));
    EXPECT_EQ(EAGAIN, errno);
    EXPECT_EQ(before, posted.size());
    EXPECT_TRUE(rpc.equals(original));
    ASSERT_FALSE(socket->Failed());

    // A late allocation wakeup must not run Progress() and fail the socket with EPIPE.
    FLAGS_rdma_use_polling = true;
    SocketId sid;
    ASSERT_EQ(0, Socket::Create(SocketOptions(), &sid));
    SocketUniquePtr cq_socket;
    ASSERT_EQ(0, Socket::Address(sid, &cq_socket));
    cq_socket->set_user(new RqConnection::CqContext(rq));
    rq->_cq_sid = sid;
    ibv_cq cq{};
    cq.context = &context;
    resource.polling_cq = &cq;
    context.ops.poll_cq = [](ibv_cq*, int, ibv_wc*) { return 0; };
    rq->_read_wakeup = true;
    RqConnection::PollCq(cq_socket.get());
    resource.polling_cq = nullptr;
    cq_socket->SetFailed();
    EXPECT_TRUE(rq->_read_wakeup.load());
    ASSERT_FALSE(socket->Failed());
    ASSERT_EQ(ReceiveSlot::SLOT_READY, ready->read_handle.get()->status_butex->load());
    ASSERT_TRUE(ready->WaitForRead(socket.get()));
    EXPECT_EQ(8u, ready->payload.size());
    ready.reset();  // The last message calls CheckEOF().
    ASSERT_TRUE(socket->Failed());
    EXPECT_EQ(EEOF, socket->non_zero_error_code());
}

TEST_F(RdmaReadSessionVerbsTest, failed_read_repost_keeps_target_until_qp_fence) {
    struct FenceCase {
        int destroy_error;
        int reset_error;
        bool reset_called{false};
        uint64_t completion_id{0};
        std::shared_ptr<BuddyReadTargetAllocator> pool{MakeTestBuddyPool(MakePoolOptions(1))};
    };
    auto destroy = IbvDestroyQp;
    auto modify = IbvModifyQp;
    BRPC_SCOPE_EXIT {
        IbvDestroyQp = destroy;
        IbvModifyQp = modify;
    };
    IbvDestroyQp = [](ibv_qp* qp) {
        auto& tc = *static_cast<FenceCase*>(qp->qp_context);
        if (!tc.reset_called) {
            EXPECT_EQ(0u, tc.pool->_pool.free_pages().load());
            if (tc.destroy_error != 0) {
                return tc.destroy_error;
            }
        }
        delete qp;
        return 0;
    };
    IbvModifyQp = [](ibv_qp* qp, ibv_qp_attr* attr, ibv_qp_attr_mask) {
        auto& tc = *static_cast<FenceCase*>(qp->qp_context);
        EXPECT_EQ(IBV_QPS_RESET, attr->qp_state);
        EXPECT_EQ(0u, tc.pool->_pool.free_pages().load());
        tc.reset_called = true;
        return tc.reset_error;
    };
    context.ops.post_send = [](ibv_qp* qp, ibv_send_wr* first, ibv_send_wr** bad) {
        auto& tc = *static_cast<FenceCase*>(qp->qp_context);
        EXPECT_EQ(IBV_WR_RDMA_READ, first->opcode);
        EXPECT_NE(nullptr, first->next);
        EXPECT_EQ(0u, first->send_flags);
        if (tc.completion_id == 0) {
            tc.completion_id = first->next->wr_id;
            return 0;
        }
        // The first unsignaled WR of the second batch can still DMA.
        *bad = first->next;
        return EIO;
    };

    FenceCase cases[] = {{0, 0}, {EBUSY, 0}, {EBUSY, EIO}};
    for (auto& tc : cases) {
        SCOPED_TRACE(tc.destroy_error);
        SCOPED_TRACE(tc.reset_error);
        std::shared_ptr<RqConnection> conn(new RqConnection(socket.get()), &RqConnection::Destroy);
        conn->_resource = new RdmaResource;
        conn->_resource->qp = new ibv_qp{};
        conn->_resource->qp->context = &context;
        conn->_resource->qp->qp_context = &tc;
        conn->_resource->read_wr_capacity = conn->_read_depth = 2;
        conn->_resource->max_read_message_size = 10;
        conn->_resource->max_read_sge = 1;
        ASSERT_EQ(0, conn->ApplyRemoteHello(remote, {tc.pool, TEST_PAGE}));

        conn->_received = BuildReadWire(1, 40);
        ReadInputBatch batch;
        ASSERT_EQ(0, conn->_read_session->Progress(false, &batch));
        ASSERT_EQ(1u, batch.parts.size());
        ASSERT_TRUE(batch.parts.front().handle.valid());
        ASSERT_NE(0u, tc.completion_id);
        ibv_wc wc{};
        wc.opcode = IBV_WC_RDMA_READ;
        wc.wr_id = tc.completion_id;
        ASSERT_EQ(-1, conn->HandleCompletion(wc));
        EXPECT_EQ(EIO, errno);
        conn->_read_session->Fail(EIO);
        batch.parts.clear();  // Drop the consumer's reference before teardown.
        EXPECT_EQ(0u, tc.pool->_pool.free_pages().load());
        conn.reset();
        EXPECT_EQ(tc.destroy_error != 0, tc.reset_called);
        EXPECT_EQ(tc.reset_error == 0 ? 1u : 0u, tc.pool->_pool.free_pages().load());
    }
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
        RdmaEndpoint* sub_ep = RdmaTransport::Get(s)->GetRdmaEp();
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
        ASSERT_EQ(0, AppendRegisteredMemory(
            &rpc, src_mem.get(), 1, [src_mem](void*) {}, {17, 23}, RdmaAccess::REMOTE_READ));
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
