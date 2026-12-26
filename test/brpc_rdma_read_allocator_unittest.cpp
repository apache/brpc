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

#include <type_traits>
#include "butil/containers/flat_map.h"

DEFINE_bool(rdma_test_enable, false, "Enable tests requiring RDMA hardware.");

namespace brpc {
DECLARE_uint64(max_body_size);
namespace rdma {

DECLARE_bool(rdma_enable_read);
DECLARE_uint32(rdma_read_source_pool_initial_mb);
DECLARE_uint32(rdma_read_source_pool_mb);
DECLARE_uint32(rdma_read_source_pool_arena_mb);
extern butil::atomic<bool> g_rdma_available;
butil::FlatMap<void*, ibv_mr*>* SetUserMrsForTest(
        butil::FlatMap<void*, ibv_mr*>* registrations);
extern ibv_mr* (*IbvRegMr)(ibv_pd*, void*, size_t, int);
extern int (*IbvDeregMr)(ibv_mr*);

namespace {

static_assert(!std::is_copy_constructible<ReadTarget>::value &&
              !std::is_copy_assignable<ReadTarget>::value,
              "READ targets must own their writable extents exclusively");

class RdmaReadSourceAppenderTest : public ::testing::Test {
protected:
    using Access = RdmaAccess;
    struct Provider final : RegisteredBlockProvider {
        char blocks[2][8]{};
        size_t available = 2;
        Access access = Access::REMOTE_READ;
        std::vector<size_t> requests;
        std::vector<void*> released;

        int Allocate(size_t size, MemoryBlock* out) override {
            size_t index = requests.size();
            requests.push_back(size);
            if (index >= available || size > sizeof(blocks[0])) {
                return EAGAIN;
            }
            *out = {blocks[index], sizeof(blocks[index]), {17, 27}, access};
            return 0;
        }

        void Deallocate(void* data, size_t capacity) override {
            EXPECT_EQ(sizeof(blocks[0]), capacity);
            released.push_back(data);
        }
    };

    void SetUp() override {
        // Exercise the provider path without registering any hardware memory.
        _was_available = g_rdma_available.exchange(true, butil::memory_order_acq_rel);
    }
    void TearDown() override {
        g_rdma_available.store(_was_available, butil::memory_order_release);
    }

    bool _was_available = false;
    std::shared_ptr<Provider> provider = std::make_shared<Provider>();
};

TEST_F(RdmaReadSourceAppenderTest, zero_block_size_skips_provider) {
    auto out = MakeReadSourceAppender(0, provider);
    ASSERT_EQ(0, out.append("data"));
    EXPECT_EQ("data", out.buf().to_string());
    EXPECT_TRUE(provider->requests.empty());
}

TEST_F(RdmaReadSourceAppenderTest, null_block_is_never_deallocated) {
    struct NullProvider final : RegisteredBlockProvider {
        int requests = 0;
        int Allocate(size_t size, MemoryBlock* out) override {
            ++requests;
            out->size = size;
            out->data = nullptr;
            return 0;
        }
        void Deallocate(void*, size_t) override { ADD_FAILURE() << "Released a null block"; }
    };
    auto null_provider = std::make_shared<NullProvider>();
    auto allocator = MakeSyncReadTargetAllocator(null_provider);
    ReadTarget target;
    EXPECT_EQ(EINVAL, AllocateImmediate(allocator.get(), 4, 0, &target));
    EXPECT_TRUE(target.empty());
    auto out = MakeReadSourceAppender(4, null_provider);
    ASSERT_EQ(0, out.append("data"));
    EXPECT_EQ("data", out.buf().to_string());
    EXPECT_EQ(2, null_provider->requests);
}

TEST_F(RdmaReadSourceAppenderTest, requested_size_bounds_payload_and_slices_keep_blocks) {
    auto out = MakeReadSourceAppender(4, provider);
    EXPECT_TRUE(provider->requests.empty());
    ASSERT_EQ(0, out.append("ab"));
    ASSERT_EQ(0, out.append("cdefg"));
    butil::IOBuf payload;
    out.move_to(payload);
    EXPECT_EQ((std::vector<size_t>{4, 4}), provider->requests);
    ASSERT_EQ(2u, payload.backing_block_num());
    EXPECT_EQ("abcdefg", payload.to_string());
    EXPECT_EQ(4u, payload.backing_block(0).size());
    EXPECT_EQ(3u, payload.backing_block(1).size());

    butil::IOBuf slice;
    ASSERT_EQ(2u, payload.append_to(&slice, 2, 1));
    EXPECT_TRUE(provider->released.empty());
    payload.clear();
    EXPECT_EQ("bc", slice.to_string());
    ASSERT_EQ(1u, provider->released.size());
    EXPECT_EQ(provider->blocks[1], provider->released[0]);
    slice.clear();
    ASSERT_EQ(2u, provider->released.size());
    EXPECT_EQ(provider->blocks[0], provider->released[1]);
}

TEST_F(RdmaReadSourceAppenderTest, miss_keeps_registered_prefix_and_stops_retrying) {
    provider->available = 1;
    auto out = MakeReadSourceAppender(4, provider);
    ASSERT_EQ(0, out.append("abcde"));
    // Commit the partial TLS block so the next write must call add_block() again.
    EXPECT_EQ("abcde", out.buf().to_string());
    ASSERT_EQ(0, out.append("fgh"));
    butil::IOBuf& payload = out.buf();
    EXPECT_EQ((std::vector<size_t>{4, 4}), provider->requests);
    EXPECT_EQ("abcdefgh", payload.to_string());
    butil::StringPiece bytes;
    uint32_t rkey = 0;
    ASSERT_TRUE(GetBackingBlockRKey(payload, 0, &bytes, &rkey));
    EXPECT_EQ(provider->blocks[0], bytes.data());
    EXPECT_EQ(4u, bytes.size());
    EXPECT_EQ(27u, rkey);
}

TEST_F(RdmaReadSourceAppenderTest, local_only_cannot_publish_read_even_with_rkey) {
    for (Access access : {Access::REMOTE_READ, Access::LOCAL_ONLY}) {
        provider->access = access;
        auto out = MakeReadSourceAppender(4, provider);
        ASSERT_EQ(0, out.append("data"));
        butil::IOBuf rpc;
        rpc.append("header");
        rpc.append(out.buf());
        ReadFrame frame;
        EXPECT_EQ(access == Access::REMOTE_READ,
                  SelectReadSuffix(rpc, 4, 1, 4, 0, 1, &frame));
    }
    EXPECT_EQ(2u, provider->released.size());
}

TEST_F(RdmaReadSourceAppenderTest, repack_send_blocks_for_read_echo) {
    char data[] = "abcdefg";
    butil::IOBuf request;
    for (size_t offset : {0u, 3u, 6u}) {
        ASSERT_EQ(0, AppendRegisteredMemory(
            &request, data + offset, offset == 6 ? 1 : 3, IgnoreDeleter, {11, 12},
            Access::LOCAL_ONLY));
    }
    ASSERT_EQ(3u, request.backing_block_num());
    auto out = MakeReadSourceAppender(4, provider);
    for (size_t i = 0; i < request.backing_block_num(); ++i) {
        ASSERT_EQ(0, out.append(request.backing_block(i)));
    }
    butil::IOBuf echo;
    out.move_to(echo);
    EXPECT_TRUE(echo.equals(request));
    EXPECT_EQ(2u, echo.backing_block_num());
    butil::IOBuf rpc;
    rpc.append("header");
    rpc.append(echo);
    ReadFrame frame;
    ASSERT_TRUE(SelectReadSuffix(rpc, 7, 1, 7, 0, 2, &frame));
    EXPECT_EQ(2u, frame.segments.size());
}

TEST(RdmaReadSourcePoolTest, budgets_are_independent_of_rpc_limit) {
    GFLAGS_NAMESPACE::FlagSaver saver;
    FLAGS_rdma_read_source_pool_initial_mb = 256;
    FLAGS_rdma_read_source_pool_mb = 1024;
    FLAGS_rdma_read_source_pool_arena_mb = 64;
    ReadTargetPoolOptions options;
    for (uint32_t body_mb : {8u, 1024u}) {
        FLAGS_max_body_size = body_mb << 20;
        ASSERT_EQ(0, detail::GetReadSourcePoolOptions(&options));
        EXPECT_EQ(64u << 20, options.arena_size);
        EXPECT_EQ(4u, options.arena_count);
        EXPECT_EQ(16u, options.max_arena_count);
    }

    FLAGS_rdma_read_source_pool_mb = 128;
    FLAGS_rdma_read_source_pool_arena_mb = 32;
    ASSERT_EQ(0, detail::GetReadSourcePoolOptions(&options));
    EXPECT_EQ(32u << 20, options.arena_size);
    EXPECT_EQ(4u, options.arena_count);
    EXPECT_EQ(4u, options.max_arena_count);
}

TEST(RdmaReadSourcePoolTest, enabled_pool_requires_whole_arenas) {
    GFLAGS_NAMESPACE::FlagSaver saver;
    ReadTargetPoolOptions options;
    struct {
        uint32_t initial_mb;
        uint32_t limit_mb;
        uint32_t arena_mb;
    } invalid[] = {
        {64, 128, 0}, {6, 12, 3}, {4096, 4096, 4096},
        {0, 128, 64}, {65, 128, 64}, {64, 129, 64}
    };
    for (auto& config : invalid) {
        FLAGS_rdma_read_source_pool_initial_mb = config.initial_mb;
        FLAGS_rdma_read_source_pool_mb = config.limit_mb;
        FLAGS_rdma_read_source_pool_arena_mb = config.arena_mb;
        EXPECT_EQ(EINVAL, detail::GetReadSourcePoolOptions(&options));
    }
}

TEST(RdmaReadSourcePoolTest, zero_budget_disables_registration) {
    GFLAGS_NAMESPACE::FlagSaver saver;
    FLAGS_rdma_read_source_pool_mb = 0;
    EXPECT_EQ(0, WarmUpDefaultReadSourcePool());
    EXPECT_EQ(nullptr, GetDefaultReadSourceBlockProvider());
}

class RdmaReadPoolRegistrationTest : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_EQ(0, mrs.init(16));
        saved_mrs = SetUserMrsForTest(&mrs);
        g_rdma_available.store(true, butil::memory_order_release);
    }

    void TearDown() override {
        g_rdma_available.store(saved_available, butil::memory_order_release);
        SetUserMrsForTest(saved_mrs);
        IbvRegMr = saved_reg_mr;
        IbvDeregMr = saved_dereg_mr;
    }

    bool saved_available = IsRdmaAvailable();
    butil::FlatMap<void*, ibv_mr*>* saved_mrs{nullptr};
    decltype(IbvRegMr) saved_reg_mr = IbvRegMr;
    decltype(IbvDeregMr) saved_dereg_mr = IbvDeregMr;
    butil::FlatMap<void*, ibv_mr*> mrs;
};

TEST_F(RdmaReadPoolRegistrationTest, registration_without_errno_reports_io_error) {
    IbvRegMr = [](ibv_pd*, void* base, size_t, int access) -> ibv_mr* {
        EXPECT_EQ(0, errno);
        int& attempts = *static_cast<int*>(base);
        ++attempts;
        if (attempts == 1) {
            EXPECT_NE(0, access & IBV_ACCESS_RELAXED_ORDERING);
            errno = EOPNOTSUPP;
        } else {
            EXPECT_EQ(0, access & IBV_ACCESS_RELAXED_ORDERING);
            // Some providers return nullptr without setting errno.
        }
        return nullptr;
    };
    int attempts = 0;
    MemoryRegistration keys{};
    errno = EAGAIN;
    EXPECT_EQ(EIO, RegisterMemoryForRdma(&attempts, sizeof(attempts),
                                         RdmaAccess::REMOTE_READ, &keys));
    EXPECT_EQ(EIO, errno);
    EXPECT_EQ(2, attempts);
    EXPECT_TRUE(mrs.empty());
}

TEST_F(RdmaReadPoolRegistrationTest, disabled_read_skips_default_registration) {
    GFLAGS_NAMESPACE::FlagSaver saver;
    FLAGS_rdma_enable_read = false;
    FLAGS_rdma_read_source_pool_initial_mb = 1;
    FLAGS_rdma_read_source_pool_mb = 1;
    FLAGS_rdma_read_source_pool_arena_mb = 1;
    FLAGS_max_body_size = 1u << 20;
    IbvRegMr = [](ibv_pd*, void*, size_t, int) -> ibv_mr* {
        ADD_FAILURE() << "Registered a source MR with READ disabled";
        errno = EIO;
        return nullptr;
    };
    EXPECT_EQ(0, WarmUpDefaultReadSourcePool());
    EXPECT_EQ(nullptr, GetDefaultReadSourceBlockProvider());
    auto out = MakeReadSourceAppender(4);
    ASSERT_EQ(0, out.append("data"));
    EXPECT_EQ("data", out.buf().to_string());
}

TEST_F(RdmaReadPoolRegistrationTest, public_pools_manage_remote_read_registration) {
    IbvRegMr = [](ibv_pd*, void*, size_t, int access) {
        EXPECT_EQ(IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_READ,
                  access & ~IBV_ACCESS_RELAXED_ORDERING);
        auto* mr = new ibv_mr{};
        mr->lkey = 17;
        mr->rkey = 27;
        return mr;
    };
    IbvDeregMr = [](ibv_mr* mr) {
        delete mr;
        return 0;
    };
    for (auto factory : {NewBuddyReadTargetAllocator, NewContiguousReadTargetAllocator}) {
        auto pool = factory(MakePoolOptions(1));
        ASSERT_NE(nullptr, pool);
        ASSERT_EQ(1u, mrs.size());
        ReadTarget target;
        ASSERT_EQ(0, AllocateImmediate(pool.get(), 4, 0, &target));
        EXPECT_EQ(17u, target.SegmentAt(0).lkey);
        butil::IOBuf payload;
        target.MoveTo(&payload);
        butil::StringPiece bytes;
        uint32_t rkey = 0;
        ASSERT_TRUE(GetBackingBlockRKey(payload, 0, &bytes, &rkey));
        EXPECT_EQ(27u, rkey);
        payload.clear();
        pool.reset();
        EXPECT_TRUE(mrs.empty());
    }
}

TEST(RdmaReadAllocatorTest, target_moves_registered_extents_to_payload) {
    char data[16]{};
    int released = 0;
    ReadTarget target;
    auto release = [&](void*) { ++released; };
    ASSERT_EQ(0, target.Append(data, 8, {0, 0}, release));
    ASSERT_EQ(0, target.Append(data + 8, 8, {7, 0}, release,
                               RdmaAccess::REMOTE_READ));
    ASSERT_EQ(2u, target.segment_count());
    EXPECT_EQ(data, target.SegmentAt(0).data);
    EXPECT_EQ(0u, target.SegmentAt(0).lkey);
    EXPECT_EQ(data + 8, target.SegmentAt(1).data);
    EXPECT_EQ(7u, target.SegmentAt(1).lkey);
    EXPECT_EQ(nullptr, target.SegmentAt(2).data);

    butil::IOBuf payload;
    payload.append("old contents");
    target.MoveTo(&payload);
    EXPECT_TRUE(target.empty());
    EXPECT_EQ(nullptr, target.SegmentAt(0).data);
    EXPECT_EQ(sizeof(data), payload.size());
    EXPECT_EQ(data, payload.backing_block(0).data());
    butil::StringPiece bytes;
    uint32_t rkey = 1;
    EXPECT_FALSE(GetBackingBlockRKey(payload, 0, &bytes, &rkey));
    ASSERT_TRUE(GetBackingBlockRKey(payload, 1, &bytes, &rkey));
    EXPECT_EQ(data + 8, bytes.data());
    EXPECT_EQ(0u, rkey);
    EXPECT_EQ(0, released);
    payload.clear();
    EXPECT_EQ(2, released);
}

TEST(RdmaReadAllocatorTest, buddy_and_contiguous_pools) {
    std::shared_ptr<butil::atomic<int>> deregistrations =
        std::make_shared<butil::atomic<int>>(0);
    ReadTargetPoolOptions cfg = MakePoolOptions(4);
    PoolRegistrationHooks hooks = MakeTestRegistrationHooks();
    hooks.deregister_memory = [deregistrations](void*) {
        deregistrations->fetch_add(1, butil::memory_order_release);
        return 0;
    };
    std::shared_ptr<ReadTargetAllocator> buddy = MakeTestBuddyPool(cfg, hooks);
    auto contig = MakeSyncReadTargetAllocator(detail::CreateFixedBlockPool(cfg, hooks));
    ASSERT_NE(nullptr, buddy);
    ASSERT_NE(nullptr, contig);
    EXPECT_EQ(4 * TEST_PAGE, buddy->MaxReadSize());
    EXPECT_EQ(4 * TEST_PAGE, contig->MaxReadSize());

    // Fragment the buddy arena by freeing every other page, then allocate 2 pages.
    ReadTarget pages[4];
    for (ReadTarget& p : pages) {
        ASSERT_EQ(0, AllocateImmediate(buddy.get(), TEST_PAGE, 0, &p));
    }
    ReadTarget extra;
    EXPECT_EQ(-EWOULDBLOCK, AllocateImmediate(buddy.get(), TEST_PAGE, 0, &extra));
    pages[0].clear();
    pages[2].clear();

    // Contiguous pool rejects fragmented 2-page request; buddy pool gathers 2 blocks.
    ReadTarget c_pages[4];
    for (ReadTarget& p : c_pages) {
        ASSERT_EQ(0, AllocateImmediate(contig.get(), TEST_PAGE, 0, &p));
    }
    c_pages[0].clear();
    c_pages[2].clear();
    EXPECT_EQ(EAGAIN, AllocateImmediate(contig.get(), 2 * TEST_PAGE, 0, &extra));
    for (ReadTarget& p : c_pages) {
        p.clear();
    }
    ASSERT_EQ(0, AllocateImmediate(contig.get(), 4 * TEST_PAGE, 0, &extra));
    EXPECT_EQ(1u, extra.segment_count());
    extra.clear();

    ReadTarget fragmented;
    ASSERT_EQ(0, AllocateImmediate(buddy.get(), 2 * TEST_PAGE, 0, &fragmented));
    ASSERT_EQ(2u, fragmented.segment_count());
    EXPECT_EQ(17u, fragmented.SegmentAt(0).lkey);

    // Popping the first page returns it immediately while the second outlives the pool.
    butil::IOBuf payload;
    fragmented.MoveTo(&payload);
    payload.pop_front(TEST_PAGE);
    ReadTarget reused;
    ASSERT_EQ(0, AllocateImmediate(buddy.get(), TEST_PAGE, 0, &reused));
    for (ReadTarget& p : pages) {
        p.clear();
    }
    reused.clear();
    buddy.reset();
    contig.reset();
    EXPECT_EQ(1, deregistrations->load(butil::memory_order_acquire));
    payload.clear();
    ASSERT_TRUE(WaitUntil([&] {
        return deregistrations->load(butil::memory_order_acquire) == 2;
    }));
}

TEST(RdmaReadAllocatorTest, buddy_single_arena_stitch_and_cross_arena_fallback) {
    ReadTargetPoolOptions cfg = MakePoolOptions(8, 2);
    std::shared_ptr<ReadTargetAllocator> buddy = MakeTestBuddyPool(cfg);
    ASSERT_NE(nullptr, buddy);

    ReadTarget full0, full1;
    ASSERT_EQ(0, AllocateImmediate(buddy.get(), 8 * TEST_PAGE, 0, &full0));
    ASSERT_EQ(0, AllocateImmediate(buddy.get(), 8 * TEST_PAGE, 1, &full1));
    ASSERT_EQ(1u, full0.segment_count());
    ASSERT_EQ(1u, full1.segment_count());
    const uintptr_t base0 = reinterpret_cast<uintptr_t>(full0.SegmentAt(0).data);
    const uintptr_t base1 = reinterpret_cast<uintptr_t>(full1.SegmentAt(0).data);
    ASSERT_NE(base0, base1);
    full0.clear();
    full1.clear();

    bool (*in_arena)(void*, uintptr_t) = [](void* ptr, uintptr_t base) {
        uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
        return addr >= base && addr - base < 8 * TEST_PAGE;
    };

    ReadTarget a0[8], a1[8];
    for (int i = 0; i < 8; ++i) {
        ASSERT_EQ(0, AllocateImmediate(buddy.get(), TEST_PAGE, 0, &a0[i]));
        ASSERT_TRUE(in_arena(a0[i].SegmentAt(0).data, base0));
    }
    for (int i = 0; i < 8; ++i) {
        ASSERT_EQ(0, AllocateImmediate(buddy.get(), TEST_PAGE, 1, &a1[i]));
        ASSERT_TRUE(in_arena(a1[i].SegmentAt(0).data, base1));
    }

    // 1) Affinity arena has 3 scattered single pages while arena 1 has 4 contiguous pages:
    //    contiguous-first pass should still prefer the single-segment extent in arena 1.
    a0[0].clear();
    a0[2].clear();
    a0[4].clear();
    for (int i = 0; i < 4; ++i) {
        a1[i].clear();
    }
    ReadTarget prefer_contig;
    ASSERT_EQ(0, AllocateImmediate(buddy.get(), 3 * TEST_PAGE, 0, &prefer_contig));
    ASSERT_EQ(1u, prefer_contig.segment_count());
    EXPECT_TRUE(in_arena(prefer_contig.SegmentAt(0).data, base1));
    prefer_contig.clear();

    // 2) Affinity arena has 3 scattered order-0 pages (0, 2, 4), while arena 1 has a
    //    larger contiguous order-1 block (pages 0..1, 2 free pages total). Neither arena
    //    can supply 3 contiguous pages. Single-arena stitch must take all 3 pages from
    //    arena 0 instead of pulling the order-1 block from arena 1 as cross-arena does.
    for (int i = 0; i < 4; ++i) {
        ASSERT_EQ(0, AllocateImmediate(buddy.get(), TEST_PAGE, 1, &a1[i]));
        ASSERT_TRUE(in_arena(a1[i].SegmentAt(0).data, base1));
    }
    a1[0].clear();
    a1[1].clear();

    ReadTarget stitched0;
    ASSERT_EQ(0, AllocateImmediate(buddy.get(), 3 * TEST_PAGE, 0, &stitched0));
    ASSERT_EQ(3u, stitched0.segment_count());
    EXPECT_TRUE(in_arena(stitched0.SegmentAt(0).data, base0));
    EXPECT_TRUE(in_arena(stitched0.SegmentAt(1).data, base0));
    EXPECT_TRUE(in_arena(stitched0.SegmentAt(2).data, base0));

    // Arena 1's 2-page contiguous block must remain untouched.
    ReadTarget contig1;
    ASSERT_EQ(0, AllocateImmediate(buddy.get(), 2 * TEST_PAGE, 1, &contig1));
    ASSERT_EQ(1u, contig1.segment_count());
    EXPECT_TRUE(in_arena(contig1.SegmentAt(0).data, base1));

    ReadTarget empty_check;
    EXPECT_EQ(-EWOULDBLOCK, AllocateImmediate(buddy.get(), TEST_PAGE, 0, &empty_check));

    // 3) Free 1 single page in each arena: cross-arena slow path stitches 1 page from each.
    butil::IOBuf payload;
    stitched0.MoveTo(&payload);
    payload.pop_front(TEST_PAGE);
    a1[2].clear();
    ReadTarget cross;
    ASSERT_EQ(0, AllocateImmediate(buddy.get(), 2 * TEST_PAGE, 0, &cross));
    ASSERT_EQ(2u, cross.segment_count());
    bool has0 = in_arena(cross.SegmentAt(0).data, base0) || in_arena(cross.SegmentAt(1).data, base0);
    bool has1 = in_arena(cross.SegmentAt(0).data, base1) || in_arena(cross.SegmentAt(1).data, base1);
    EXPECT_TRUE(has0 && has1);
}

TEST(RdmaReadAllocatorTest, release_dispatches_waiters_off_the_releasing_thread) {
    for (bool fragmented_release : {false, true}) {
        SCOPED_TRACE(fragmented_release);
        std::shared_ptr<ReadTargetAllocator> pool = MakeTestBuddyPool(
            MakePoolOptions(fragmented_release ? 16 : 8));
        ASSERT_NE(nullptr, pool);

        ReadTarget held;
        ReadTarget odd_pages[8];
        if (!fragmented_release) {
            ASSERT_EQ(0, AllocateImmediate(pool.get(), 8 * TEST_PAGE, 0, &held));
            ASSERT_EQ(1u, held.segment_count());
        } else {
            ReadTarget all[16];
            for (ReadTarget& p : all) {
                ASSERT_EQ(0, AllocateImmediate(pool.get(), TEST_PAGE, 0, &p));
            }
            for (size_t i = 0; i < 8; ++i) {
                all[2 * i].clear();
                odd_pages[i].swap(all[2 * i + 1]);
            }
            ASSERT_EQ(0, AllocateImmediate(pool.get(), 8 * TEST_PAGE, 0, &held));
            ASSERT_EQ(8u, held.segment_count());
        }

        const bthread_t releaser_bt = bthread_self();
        const pthread_t releaser_pt = pthread_self();
        auto callbacks_on_releaser = std::make_shared<butil::atomic<int>>(0);

        ReadTargetFuture futures[8];
        auto done = std::make_shared<bthread::CountdownEvent>(8);
        for (ReadTargetFuture& fut : futures) {
            fut = pool->Allocate(TEST_PAGE, 0);
            ASSERT_FALSE(fut.IsImmediate());
            fut.OnReady([releaser_bt, releaser_pt, callbacks_on_releaser, done] {
                const bool same_context = releaser_bt != 0
                    ? (bthread_self() == releaser_bt)
                    : (bthread_self() == 0 && pthread_equal(pthread_self(), releaser_pt));
                if (same_context) {
                    callbacks_on_releaser->fetch_add(1, butil::memory_order_relaxed);
                }
                done->signal();
            });
        }

        held.clear();
        ASSERT_EQ(0, done->timed_wait(butil::seconds_from_now(3)));
        for (ReadTargetFuture& fut : futures) {
            ReadTarget target;
            ASSERT_EQ(0, fut.TakeAsync(&target));
            EXPECT_EQ(TEST_PAGE, target.size());
        }
        EXPECT_EQ(0, callbacks_on_releaser->load(butil::memory_order_relaxed));
    }
}

// The waiting allocation completes only after the caller releases its page.
void EnqueueOnTagOne(ReadTargetAllocator* pool, ReadTargetFuture* future) {
    ASSERT_GE(FLAGS_task_group_ntags, 2);
    struct Args {
        ReadTargetAllocator* pool;
        ReadTargetFuture* future;
    } args{pool, future};
    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    attr.tag = 1;
    bthread_t tid;
    ASSERT_EQ(0, bthread_start_background(&tid, &attr, [](void* raw) -> void* {
        auto* a = static_cast<Args*>(raw);
        EXPECT_EQ(1, bthread_self_tag());
        *a->future = a->pool->Allocate(TEST_PAGE, 0);
        return nullptr;
    }, &args));
    ASSERT_EQ(0, bthread_join(tid, nullptr));
    ASSERT_FALSE(future->IsImmediate());
}

bool ServeIdle(BuddyReadTargetAllocator* pool) {
    std::lock_guard<butil::Mutex> lock(pool->_wait_mutex);
    return pool->_serve_state == BuddyReadTargetAllocator::ServeState::IDLE;
}

// Model a task submitted to a blocked worker. The test controls when it runs.
uint64_t ScheduleWithoutRunning(BuddyReadTargetAllocator* pool, bthread_tag_t tag) {
    std::lock_guard<butil::Mutex> lock(pool->_wait_mutex);
    EXPECT_EQ(BuddyReadTargetAllocator::ServeState::IDLE, pool->_serve_state);
    pool->_serve_state = BuddyReadTargetAllocator::ServeState::SCHEDULED;
    pool->_serve_tag = tag;
    return ++pool->_serve_epoch;
}

std::shared_ptr<butil::atomic<bthread_tag_t>> ObserveReadyTag(ReadTargetFuture* future) {
    auto tag = std::make_shared<butil::atomic<bthread_tag_t>>(BTHREAD_TAG_INVALID);
    future->OnReady([tag] {
        tag->store(bthread_self_tag(), butil::memory_order_release);
    });
    return tag;
}

TEST(RdmaReadAllocatorTest, release_schedules_on_waiter_tag) {
    auto pool = MakeTestBuddyPool(MakePoolOptions(1));
    ASSERT_NE(nullptr, pool);
    ReadTarget held;
    ASSERT_EQ(0, AllocateImmediate(pool.get(), TEST_PAGE, 0, &held));

    ReadTargetFuture future;
    ASSERT_NO_FATAL_FAILURE(EnqueueOnTagOne(pool.get(), &future));
    auto ready_tag = ObserveReadyTag(&future);
    // Trigger a fresh ServeLoop from the default tag after the first one exits.
    ASSERT_TRUE(WaitUntil([&] { return ServeIdle(pool.get()); }));
    held.clear();
    ASSERT_TRUE(WaitUntil([&] {
        return ready_tag->load(butil::memory_order_acquire) != BTHREAD_TAG_INVALID;
    }));
    EXPECT_EQ(1, ready_tag->load(butil::memory_order_acquire));
    ReadTarget got;
    ASSERT_EQ(0, future.TakeAsync(&got));
    EXPECT_EQ(TEST_PAGE, got.size());
}

TEST(RdmaReadAllocatorTest, cancel_reschedules_on_new_head_tag_and_invalidates_stale_task) {
    auto pool = MakeTestBuddyPool(MakePoolOptions(1));
    ASSERT_NE(nullptr, pool);
    ReadTarget held;
    ASSERT_EQ(0, AllocateImmediate(pool.get(), TEST_PAGE, 0, &held));

    ReadTargetFuture head;
    ASSERT_NO_FATAL_FAILURE(EnqueueOnTagOne(pool.get(), &head));
    ReadTargetFuture next = pool->Allocate(TEST_PAGE, 0);
    ASSERT_FALSE(next.IsImmediate());
    auto ready_tag = ObserveReadyTag(&next);
    ASSERT_TRUE(WaitUntil([&] { return ServeIdle(pool.get()); }));

    const uint64_t stale_epoch = ScheduleWithoutRunning(pool.get(), 1);
    held.clear();
    EXPECT_EQ(BTHREAD_TAG_INVALID, ready_tag->load(butil::memory_order_acquire));
    head.Cancel();
    ASSERT_TRUE(WaitUntil([&] {
        return ready_tag->load(butil::memory_order_acquire) != BTHREAD_TAG_INVALID;
    }));
    EXPECT_EQ(BTHREAD_TAG_DEFAULT, ready_tag->load(butil::memory_order_acquire));
    ReadTarget got;
    ASSERT_EQ(0, next.TakeAsync(&got));
    EXPECT_EQ(TEST_PAGE, got.size());

    ASSERT_TRUE(WaitUntil([&] { return ServeIdle(pool.get()); }));
    {
        std::lock_guard<butil::Mutex> lock(pool->_wait_mutex);
        EXPECT_GT(pool->_serve_epoch, stale_epoch);
        EXPECT_EQ(BTHREAD_TAG_DEFAULT, pool->_serve_tag);
    }
    const uint64_t newer_epoch = ScheduleWithoutRunning(pool.get(), BTHREAD_TAG_DEFAULT);
    pool->ServeLoop(stale_epoch);
    {
        std::lock_guard<butil::Mutex> lock(pool->_wait_mutex);
        EXPECT_EQ(BuddyReadTargetAllocator::ServeState::SCHEDULED, pool->_serve_state);
        EXPECT_EQ(newer_epoch, pool->_serve_epoch);
        pool->_serve_state = BuddyReadTargetAllocator::ServeState::IDLE;
    }
}

TEST(RdmaReadAllocatorTest, negative_growth_registration_error_rejects_waiter) {
    ReadTargetPoolOptions cfg = MakePoolOptions(1);
    cfg.max_arena_count = 2;
    PoolRegistrationHooks hooks = MakeTestRegistrationHooks();
    hooks.register_memory = [initial = true](void*, size_t, RdmaKeys* keys) mutable {
        if (!initial) {
            return -1;
        }
        initial = false;
        *keys = {17, 27};
        return 0;
    };
    auto pool = MakeTestBuddyPool(cfg, hooks);
    ASSERT_NE(nullptr, pool);
    ReadTargetFuture future = pool->Allocate(2 * TEST_PAGE, 0);
    ASSERT_FALSE(future.IsImmediate());
    ReadTarget target;
    EXPECT_EQ(EINVAL, WaitFuture(&future, &target));
    EXPECT_TRUE(target.empty());
    EXPECT_EQ(1u, pool->_pool.arena_count());
}

TEST(RdmaReadAllocatorTest, growth_failure_releases_last_pool_owner_on_bthread) {
    ReadTargetPoolOptions cfg = MakePoolOptions(1);
    cfg.max_arena_count = 2;
    auto fail_growth = std::make_shared<bthread::CountdownEvent>();
    auto deregistered = std::make_shared<bthread::CountdownEvent>();
    PoolRegistrationHooks hooks;
    hooks.register_memory = [initial = true, fail_growth](void*, size_t, RdmaKeys* keys) mutable {
        if (!initial) {
            fail_growth->wait();
            return ENOMEM;
        }
        initial = false;
        *keys = {17, 27};
        return 0;
    };
    hooks.deregister_memory = [deregistered](void*) {
        deregistered->signal();
        return 0;
    };
    auto pool = MakeTestBuddyPool(cfg, hooks);
    ASSERT_NE(nullptr, pool);
    std::weak_ptr<ReadTargetAllocator> weak = pool;
    auto future = pool->Allocate(2 * TEST_PAGE, 0);
    future.OnReady([pool] { EXPECT_NE(0u, bthread_self()); });
    pool.reset();  // Only the callback owns an external reference when growth fails.
    fail_growth->signal();

    // Deregistration follows the join of the growth thread.
    ASSERT_EQ(0, deregistered->timed_wait(butil::seconds_from_now(3)));
    EXPECT_TRUE(weak.expired());
    ReadTarget target;
    EXPECT_EQ(ENOMEM, future.TakeAsync(&target));
}

TEST(RdmaReadAllocatorTest, growth_recovers_after_rejecting_oversized_request) {
    ReadTargetPoolOptions cfg = MakePoolOptions(1);
    cfg.max_arena_count = 4;
    auto allow_growth = std::make_shared<butil::atomic<bool>>(false);
    auto calls = std::make_shared<butil::atomic<int>>(0);
    PoolRegistrationHooks hooks = MakeTestRegistrationHooks();
    hooks.register_memory = [allow_growth, calls](void*, size_t, RdmaKeys* keys) {
        int n = ++(*calls);
        if (n > 1 && !allow_growth->load(butil::memory_order_acquire)) {
            return ENOMEM;
        }
        *keys = {9, 10};
        return 0;
    };
    auto pool = MakeTestBuddyPool(cfg, hooks);
    ASSERT_NE(nullptr, pool);

    // Request 3 pages while growth fails: rejected asynchronously with ENOMEM.
    ReadTargetFuture oversized = pool->Allocate(3 * TEST_PAGE, 0);
    ReadTarget target;
    ASSERT_FALSE(oversized.IsImmediate());
    ASSERT_EQ(ENOMEM, WaitFuture(&oversized, &target));
    EXPECT_EQ(1u, pool->_pool.arena_count());

    // Allow growth: a single 3-page request continuously grows from 1 to 3 arenas.
    allow_growth->store(true, butil::memory_order_release);
    ReadTargetFuture grown = pool->Allocate(3 * TEST_PAGE, 0);
    ASSERT_EQ(0, WaitFuture(&grown, &target));
    EXPECT_EQ(3 * TEST_PAGE, target.size());
    EXPECT_EQ(3u, pool->_pool.arena_count());
}

TEST(RdmaReadAllocatorTest, growth_batches_registrations_by_initial_arena_count) {
    for (bool multi_waiters : {false, true}) {
        SCOPED_TRACE(multi_waiters);
        ReadTargetPoolOptions cfg = MakePoolOptions(1, 4);
        cfg.max_arena_count = 16;
        auto reg_calls = std::make_shared<butil::atomic<int>>(0);
        auto first_grow_entered = std::make_shared<bthread::CountdownEvent>(1);
        auto allow_first_grow = std::make_shared<bthread::CountdownEvent>(1);
        PoolRegistrationHooks hooks = MakeTestRegistrationHooks();
        hooks.register_memory = [reg_calls, first_grow_entered, allow_first_grow, multi_waiters](
                                  void*, size_t, RdmaKeys* keys) {
            int call = reg_calls->fetch_add(1, butil::memory_order_acq_rel) + 1;
            if (multi_waiters && call == 2) {
                first_grow_entered->signal();
                allow_first_grow->wait();
            }
            *keys = {9, 10};
            return 0;
        };
        auto pool = MakeTestBuddyPool(cfg, hooks);
        ASSERT_NE(nullptr, pool);
        ASSERT_EQ(1, reg_calls->load(butil::memory_order_acquire));

        ReadTarget held[4];
        for (ReadTarget& h : held) {
            ASSERT_EQ(0, AllocateImmediate(pool.get(), TEST_PAGE, 0, &h));
        }

        if (!multi_waiters) {
            ReadTargetFuture big = pool->Allocate(8 * TEST_PAGE, 0);
            ReadTarget out;
            ASSERT_EQ(0, WaitFuture(&big, &out));
            EXPECT_EQ(8 * TEST_PAGE, out.size());
            EXPECT_EQ(12u, pool->_pool.arena_count());
            // 1 initial 4-arena MR + 2 batched 4-arena MRs = 3 registrations (vs 9).
            EXPECT_EQ(3, reg_calls->load(butil::memory_order_acquire));
        } else {
            bool released_grow = false;
            BRPC_SCOPE_EXIT {
                if (!released_grow) {
                    allow_first_grow->signal();
                }
            };
            ReadTargetFuture waiters[9];
            waiters[0] = pool->Allocate(TEST_PAGE, 0);
            ASSERT_FALSE(waiters[0].IsImmediate());
            ASSERT_EQ(0, first_grow_entered->timed_wait(butil::seconds_from_now(3)));

            // Accumulate 8 more 1-page waiters while the 1st growth call is parked;
            // once released, the remaining 8 arenas must register in 2 batches of 4.
            for (size_t i = 1; i < 9; ++i) {
                waiters[i] = pool->Allocate(TEST_PAGE, 0);
                ASSERT_FALSE(waiters[i].IsImmediate());
            }
            EXPECT_EQ(13u, pool->_pool.requested_arenas());
            released_grow = true;
            allow_first_grow->signal();

            ReadTarget acquired[9];
            for (size_t i = 0; i < 9; ++i) {
                ASSERT_EQ(0, WaitFuture(&waiters[i], &acquired[i]));
                EXPECT_EQ(TEST_PAGE, acquired[i].size());
            }
            EXPECT_EQ(13u, pool->_pool.arena_count());
            // 1 initial + 1 parked first grow + 2 batched 4-arena MRs = 4 (vs 10).
            EXPECT_EQ(4, reg_calls->load(butil::memory_order_acquire));
        }
    }
}

TEST(RdmaReadAllocatorTest, cancel_blocked_heads_preserves_fifo_and_returns_all_pages) {
    for (size_t head_count : {1u, 2u}) {
        SCOPED_TRACE(head_count);
        auto pool = MakeTestBuddyPool(MakePoolOptions(4));
        ASSERT_NE(nullptr, pool);
        ReadTarget held;
        ASSERT_EQ(0, AllocateImmediate(pool.get(), 2 * TEST_PAGE, 0, &held));

        std::vector<ReadTargetFuture> heads(head_count);
        for (auto& head : heads) {
            head = pool->Allocate(4 * TEST_PAGE, 0);
            ASSERT_FALSE(head.IsImmediate());
        }
        ReadTargetFuture next = pool->Allocate(2 * TEST_PAGE, 0);
        ASSERT_FALSE(next.IsImmediate());

        // Neither the two-page waiter nor a new one-page probe may jump the queue.
        ReadTarget got;
        EXPECT_EQ(-EWOULDBLOCK, AllocateImmediate(pool.get(), TEST_PAGE, 0, &got));
        for (auto& head : heads) {
            int err = 0;
            ASSERT_FALSE(next.TryTake(&got, &err));
            head.Cancel();
        }
        ASSERT_EQ(0, WaitFuture(&next, &got));
        EXPECT_EQ(2 * TEST_PAGE, got.size());
        got.clear();
        held.clear();

        ReadTarget full;
        ASSERT_EQ(0, AllocateImmediate(pool.get(), 4 * TEST_PAGE, 0, &full));
        EXPECT_EQ(4 * TEST_PAGE, full.size());
    }
}

TEST(RdmaReadAllocatorTest, cancel_waiters_out_of_order_preserves_survivor) {
    auto pool = MakeTestBuddyPool(MakePoolOptions(2));
    ASSERT_NE(nullptr, pool);

    ReadTarget held;
    ASSERT_EQ(0, AllocateImmediate(pool.get(), TEST_PAGE, 0, &held));

    ReadTargetFuture head = pool->Allocate(2 * TEST_PAGE, 0);
    ASSERT_FALSE(head.IsImmediate());
    std::vector<ReadTargetFuture> middle(32);
    for (auto& waiter : middle) {
        waiter = pool->Allocate(TEST_PAGE, 0);
        ASSERT_FALSE(waiter.IsImmediate());
    }
    ReadTargetFuture survivor = pool->Allocate(TEST_PAGE, 0);
    ASSERT_FALSE(survivor.IsImmediate());
    ReadTargetFuture tail = pool->Allocate(TEST_PAGE, 0);
    ASSERT_FALSE(tail.IsImmediate());
    tail.Cancel();

    // Unlink alternating entries, then the remaining entries in reverse order.
    for (size_t i = 0; i < middle.size(); i += 2) {
        middle[i].Cancel();
    }
    for (size_t i = middle.size(); i >= 2; i -= 2) {
        middle[i - 1].Cancel();
    }
    head.Cancel();

    ReadTarget got;
    ASSERT_EQ(0, WaitFuture(&survivor, &got));
    EXPECT_EQ(TEST_PAGE, got.size());
    got.clear();
    held.clear();

    ReadTarget full;
    ASSERT_EQ(0, AllocateImmediate(pool.get(), 2 * TEST_PAGE, 0, &full));
    EXPECT_EQ(2 * TEST_PAGE, full.size());
}

TEST(RdmaReadAllocatorTest, dropping_pending_promise_notifies_waiter) {
    auto done = std::make_shared<bthread::CountdownEvent>(1);
    auto pair = MakeReadTargetPromise();
    pair.second.OnReady([done] { done->signal(); });
    {
        ReadTargetPromise dropped = std::move(pair.first);
    }
    ASSERT_EQ(0, done->timed_wait(butil::seconds_from_now(3)));
    ReadTarget out;
    EXPECT_EQ(ECANCELED, pair.second.TakeAsync(&out));
}

TEST(RdmaReadAllocatorTest, taking_consumed_future_preserves_output) {
    ReadTargetFuture empty_fut;
    empty_fut.Cancel();

    char buf[16]{};
    ReadTarget inline_src;
    ASSERT_EQ(0, inline_src.Append(buf, sizeof(buf), {5, 0}, IgnoreDeleter));
    ReadTargetFuture inline_fut = ReadTargetFuture::Ready(std::move(inline_src));
    ReadTarget out;
    ASSERT_EQ(0, inline_fut.TakeImmediate(&out));
    ASSERT_EQ(sizeof(buf), out.size());
    EXPECT_EQ(EINVAL, inline_fut.TakeImmediate(&out));
    EXPECT_EQ(sizeof(buf), out.size());
    EXPECT_EQ(EINVAL, empty_fut.TakeImmediate(&out));
    EXPECT_EQ(sizeof(buf), out.size());

    ReadTarget cancelled_src;
    ASSERT_EQ(0, cancelled_src.Append(buf, sizeof(buf), {5, 0}, IgnoreDeleter));
    ReadTargetFuture cancelled_inline = ReadTargetFuture::Ready(std::move(cancelled_src));
    cancelled_inline.Cancel();
    EXPECT_EQ(EINVAL, cancelled_inline.TakeImmediate(&out));
    EXPECT_EQ(sizeof(buf), out.size());

    auto async_val = MakeReadTargetPromise();
    ReadTarget async_src;
    ASSERT_EQ(0, async_src.Append(buf, sizeof(buf), {6, 0}, IgnoreDeleter));
    ASSERT_TRUE(async_val.first.SetValue(std::move(async_src)));
    ReadTarget async_out;
    ASSERT_EQ(0, async_val.second.TakeAsync(&async_out));
    ASSERT_EQ(sizeof(buf), async_out.size());
    EXPECT_EQ(EINVAL, async_val.second.TakeAsync(&async_out));
    EXPECT_EQ(sizeof(buf), async_out.size());
    int err = 0;
    EXPECT_TRUE(async_val.second.TryTake(&async_out, &err));
    EXPECT_EQ(EINVAL, err);
    EXPECT_EQ(sizeof(buf), async_out.size());
}

TEST(RdmaReadAllocatorTest, cancel_marks_future_consumed_before_reentrant_deleter) {
    char buf[16]{};
    ReadTarget reentrant_src;
    ReadTargetFuture reentrant_fut;
    int reentrant_rc = 0;
    ReadTarget stolen;
    ASSERT_EQ(0, reentrant_src.Append(buf, sizeof(buf), {5, 0}, [&](void*) {
        reentrant_fut.TryTake(&stolen, &reentrant_rc);
    }));
    reentrant_fut = ReadTargetFuture::Ready(std::move(reentrant_src));
    reentrant_fut.Cancel();
    EXPECT_EQ(EINVAL, reentrant_rc);
    EXPECT_TRUE(stolen.empty());
}

TEST(RdmaReadAllocatorTest, try_take_distinguishes_pending_from_eagain) {
    auto pair = MakeReadTargetPromise();
    ReadTarget err_out;
    int err = 0;
    EXPECT_FALSE(pair.second.TryTake(&err_out, &err));
    ASSERT_TRUE(pair.first.SetError(EAGAIN));
    EXPECT_TRUE(pair.second.TryTake(&err_out, &err));
    EXPECT_EQ(EAGAIN, err);
    EXPECT_TRUE(pair.second.TryTake(&err_out, &err));
    EXPECT_EQ(EINVAL, err);
}

TEST(RdmaReadAllocatorTest, cancel_notifies_promise_and_releases_late_target) {
    auto pair = MakeReadTargetPromise();
    bool on_cancel_ran = false;
    pair.first.OnCancel([&] { on_cancel_ran = true; });
    pair.second.Cancel();
    EXPECT_TRUE(on_cancel_ran);
    EXPECT_TRUE(pair.first.IsCancelled());

    bool target_freed = false;
    char buf[16]{};
    ReadTarget target;
    ASSERT_EQ(0, target.Append(buf, sizeof(buf), {5, 0},
                               [&](void*) { target_freed = true; }));
    EXPECT_FALSE(pair.first.SetValue(std::move(target)));
    EXPECT_TRUE(target_freed);
}

TEST(RdmaReadAllocatorTest, buddy_no_spurious_growth_when_free_pages_cover_queue) {
    ReadTargetPoolOptions cfg = MakePoolOptions(8, 2);
    cfg.max_arena_count = 4;
    auto reg_calls = std::make_shared<butil::atomic<int>>(0);
    PoolRegistrationHooks hooks = MakeTestRegistrationHooks();
    hooks.register_memory = [reg_calls](void*, size_t, RdmaKeys* keys) {
        reg_calls->fetch_add(1, butil::memory_order_release);
        *keys = {17, 27};
        return 0;
    };
    auto pool = MakeTestBuddyPool(cfg, hooks);
    ASSERT_NE(nullptr, pool);
    ASSERT_EQ(1, reg_calls->load(butil::memory_order_acquire));

    // Keep the first waiter queued while returning enough pages for both requests.
    ReadTarget held;
    ASSERT_EQ(0, AllocateImmediate(pool.get(), 16 * TEST_PAGE, 0, &held));
    const uint64_t epoch = ScheduleWithoutRunning(pool.get(), BTHREAD_TAG_DEFAULT);
    ReadTargetFuture f1 = pool->Allocate(TEST_PAGE, 0);
    ASSERT_FALSE(f1.IsImmediate());
    held.clear();
    ReadTargetFuture f2 = pool->Allocate(TEST_PAGE, 0);
    ASSERT_FALSE(f2.IsImmediate());
    EXPECT_EQ(2u, pool->_pool.requested_arenas());

    pool->ServeLoop(epoch);
    ReadTarget t1, t2;
    ASSERT_EQ(0, WaitFuture(&f1, &t1));
    ASSERT_EQ(0, WaitFuture(&f2, &t2));
    EXPECT_EQ(TEST_PAGE, t1.size());
    EXPECT_EQ(TEST_PAGE, t2.size());
    EXPECT_EQ(1, reg_calls->load(butil::memory_order_acquire));
    EXPECT_EQ(2u, pool->_pool.arena_count());
}

TEST(RdmaReadAllocatorTest, new_waiter_retries_growth_after_transient_registration_failure) {
    ReadTargetPoolOptions cfg = MakePoolOptions(1, 1);
    cfg.max_arena_count = 2;
    auto reg_calls = std::make_shared<butil::atomic<int>>(0);
    PoolRegistrationHooks hooks = MakeTestRegistrationHooks();
    hooks.register_memory = [reg_calls](void*, size_t, RdmaKeys* keys) {
        int call = reg_calls->fetch_add(1, butil::memory_order_acq_rel) + 1;
        if (call == 2) {
            return ENOMEM;
        }
        *keys = {17, 27};
        return 0;
    };
    auto pool = MakeTestBuddyPool(cfg, hooks);
    ASSERT_NE(nullptr, pool);
    ASSERT_EQ(1, reg_calls->load(butil::memory_order_acquire));

    ReadTarget held;
    ASSERT_EQ(0, AllocateImmediate(pool.get(), TEST_PAGE, 0, &held));

    ReadTargetFuture f1 = pool->Allocate(TEST_PAGE, 0);
    ASSERT_FALSE(f1.IsImmediate());
    ASSERT_TRUE(WaitUntil([&] {
        if (reg_calls->load(butil::memory_order_acquire) < 2 ||
            pool->_pool.requested_arenas() != 1u) {
            return false;
        }
        return ServeIdle(pool.get());
    }));
    EXPECT_EQ(1u, pool->_pool.arena_count());

    ReadTargetFuture f2 = pool->Allocate(TEST_PAGE, 0);
    ASSERT_FALSE(f2.IsImmediate());
    ReadTarget t1;
    ASSERT_EQ(0, WaitFuture(&f1, &t1));
    EXPECT_EQ(TEST_PAGE, t1.size());
    EXPECT_EQ(3, reg_calls->load(butil::memory_order_acquire));
    EXPECT_EQ(2u, pool->_pool.arena_count());

    held.clear();
    ReadTarget t2;
    ASSERT_EQ(0, WaitFuture(&f2, &t2));
    EXPECT_EQ(TEST_PAGE, t2.size());
}

TEST(RdmaReadAllocatorTest, failed_deregistration_pins_region_without_free) {
    for (int err : {EBUSY, ENODEV}) {
        SCOPED_TRACE(err);
        ReadTargetPoolOptions cfg = MakePoolOptions(1);
        std::shared_ptr<std::vector<char>> storage =
            std::make_shared<std::vector<char>>(2 * TEST_PAGE);
        std::weak_ptr<std::vector<char>> weak_storage = storage;
        auto freed = std::make_shared<bool>(false);
        int dereg_calls = 0;
        cfg.memory_backend.allocate = [storage](size_t) -> void* { return storage->data(); };
        cfg.memory_backend.free = [storage, freed](void* base) {
            EXPECT_EQ(storage->data(), base);
            *freed = true;
        };
        PoolRegistrationHooks hooks = MakeTestRegistrationHooks();
        hooks.deregister_memory = [&](void*) {
            ++dereg_calls;
            return err;
        };
        std::shared_ptr<ReadTargetAllocator> pool = MakeTestBuddyPool(cfg, hooks);
        ASSERT_NE(nullptr, pool);
        // Drop the test's owners so only the pinned deleter can keep the region alive.
        cfg.memory_backend = {};
        storage.reset();
        pool.reset();
        EXPECT_EQ(1, dereg_calls);
        EXPECT_FALSE(*freed);
        EXPECT_FALSE(weak_storage.expired());
    }
}

}  // namespace
}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_WITH_RDMA

int main(int argc, char** argv) {
    return brpc::rdma_test::RunRdmaReadTests(argc, argv);
}
