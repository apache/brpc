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

#ifndef BRPC_TEST_RDMA_READ_TEST_COMMON_H
#define BRPC_TEST_RDMA_READ_TEST_COMMON_H

#include <gtest/gtest.h>

#if BRPC_WITH_RDMA

#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "brpc/adapter_transport.h"
#include "brpc/controller.h"
#include "brpc/errno.pb.h"
#include "brpc/policy/rpc_message.h"
#include "brpc/rdma/block_pool.h"
#include "brpc/rdma/memory_allocator.h"
#include "brpc/rdma/rdma_endpoint.h"
#include "brpc/rdma/rdma_helper.h"
#include "brpc/rdma/read_allocator.h"
#include "brpc/rdma/read_frame.h"
#include "brpc/rdma/read_session.h"
#include "brpc/rdma/rq_connection.h"
#include "brpc/rdma_transport.h"
#include "bthread/bthread.h"
#include "bthread/countdown_event.h"
#include "butil/atomicops.h"
#include "butil/iobuf.h"
#include "butil/memory/scope_guard.h"
#include "butil/raw_pack.h"
#include "butil/time.h"
#include "brpc_rdma_test_flags.h"

DECLARE_int32(task_group_ntags);

namespace brpc {
namespace rdma {
DECLARE_uint32(rdma_read_min_size);
DECLARE_uint32(rdma_read_allocation_timeout_ms);
void InstallIOBufHooksForTest();

inline butil::IOBuf MakeRpcHeader(const char (&magic)[5], uint32_t body, uint32_t meta) {
    uint32_t header[3];
    memcpy(header, magic, 4);
    butil::RawPacker(header + 1).pack32(body).pack32(meta);
    butil::IOBuf rpc;
    rpc.append(header, sizeof(header));
    return rpc;
}

inline void IgnoreDeleter(void*) {}

template <typename Pred>
bool WaitUntil(Pred pred, int64_t timeout_ms = 3000) {
    int64_t deadline = butil::monotonic_time_ms() + timeout_ms;
    while (!pred()) {
        if (butil::monotonic_time_ms() >= deadline) {
            return false;
        }
        bthread_usleep(500);
    }
    return true;
}

constexpr size_t TEST_PAGE = 64 * 1024;
using RdmaKeys = MemoryRegistration;

inline ReadTargetPoolOptions MakePoolOptions(size_t arena_pages, size_t arena_count = 1) {
    ReadTargetPoolOptions cfg;
    cfg.page_size = TEST_PAGE;
    cfg.arena_count = arena_count;
    cfg.arena_size = arena_pages * TEST_PAGE;
    return cfg;
}

inline PoolRegistrationHooks MakeTestRegistrationHooks() {
    PoolRegistrationHooks hooks;
    hooks.register_memory = [](void*, size_t, RdmaKeys* keys) {
        *keys = {17, 27};
        return 0;
    };
    hooks.deregister_memory = [](void*) { return 0; };
    return hooks;
}

inline std::shared_ptr<BuddyReadTargetAllocator> MakeTestBuddyPool(
        const ReadTargetPoolOptions& options,
        PoolRegistrationHooks registration = MakeTestRegistrationHooks()) {
    std::shared_ptr<BuddyReadTargetAllocator> pool;
    EXPECT_EQ(0, BuddyReadTargetAllocator::Create(options, &pool, std::move(registration)));
    return pool;
}

// Synchronously allocate via ReadTargetAllocator::Allocate().
// Returns 0 on immediate grant, -EWOULDBLOCK if asynchronous (cancelling the
// returned future), or a positive errno on immediate refusal.
inline int AllocateImmediate(ReadTargetAllocator* alloc, size_t bytes, uint64_t affinity,
                             ReadTarget* out) {
    ReadTargetFuture fut = alloc->Allocate(bytes, affinity);
    if (!fut.IsImmediate()) {
        fut.Cancel();
        return -EWOULDBLOCK;
    }
    return fut.TakeImmediate(out);
}

inline int WaitFuture(ReadTargetFuture* fut, ReadTarget* out) {
    if (fut->IsImmediate()) {
        return fut->TakeImmediate(out);
    }
    std::shared_ptr<bthread::CountdownEvent> done =
        std::make_shared<bthread::CountdownEvent>(1);
    fut->OnReady([done] { done->signal(); });
    if (done->timed_wait(butil::seconds_from_now(3)) != 0) {
        return ETIMEDOUT;
    }
    return fut->TakeAsync(out);
}

inline void CheckPoolReadAccess(const butil::IOBuf& pool_backing,
                                uint32_t lkey, uint32_t rkey) {
    butil::StringPiece piece = pool_backing.backing_block(0);
    butil::StringPiece queried;
    uint32_t queried_rkey = 0;
    // Ordinary block_pool blocks do not carry per-block user tags in IOBuf;
    // GetBackingBlockRKey resolves them via the RDMA block_pool.
    const butil::IOBuf::BlockRef* ref = butil::IOBufPrivateAccessor::block_ref(pool_backing, 0);
    ASSERT_NE(nullptr, ref);
    EXPECT_EQ(0, ref->block->flags & butil::IOBUF_BLOCK_FLAGS_USER_DATA);
    ASSERT_TRUE(GetBackingBlockRKey(pool_backing, 0, &queried, &queried_rkey));
    EXPECT_EQ(piece, queried);
    EXPECT_EQ(rkey, queried_rkey);

    butil::IOBuf local_only = MakeRpcHeader("PRPC", piece.size(), 0);
    ASSERT_EQ(0, AppendRegisteredMemory(
        &local_only, const_cast<char*>(piece.data()), piece.size(),
        [pool_backing](void*) {}, {lkey, rkey}, RdmaAccess::LOCAL_ONLY));
    EXPECT_FALSE(GetBackingBlockRKey(local_only, 1, &queried, &queried_rkey));
    ReadFrame f;
    EXPECT_FALSE(SelectReadSuffix(local_only, piece.size(), 1, 1u << 20, 1, 8, &f));

    butil::IOBuf legacy_lkey_wrap = MakeRpcHeader("PRPC", piece.size(), 0);
    ASSERT_EQ(0, legacy_lkey_wrap.append_user_data_with_meta(
        const_cast<char*>(piece.data()), piece.size(),
        [pool_backing](void*) {}, 42));
    EXPECT_FALSE(GetBackingBlockRKey(legacy_lkey_wrap, 1, &queried, &queried_rkey));
    EXPECT_FALSE(SelectReadSuffix(legacy_lkey_wrap, piece.size(), 1, 1u << 20, 1, 8, &f));

    butil::IOBuf legacy_wrap = MakeRpcHeader("PRPC", piece.size(), 0);
    ASSERT_EQ(0, legacy_wrap.append_user_data(
        const_cast<char*>(piece.data()), piece.size(), [pool_backing](void*) {}));
    ASSERT_TRUE(GetBackingBlockRKey(legacy_wrap, 1, &queried, &queried_rkey));
    EXPECT_EQ(rkey, queried_rkey);
    EXPECT_TRUE(SelectReadSuffix(legacy_wrap, piece.size(), 1, 1u << 20, 1, 8, &f));
}

}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_WITH_RDMA

namespace brpc {
namespace rdma_test {

inline int RunRdmaReadTests(int argc, char** argv) {
#if BRPC_WITH_RDMA
    ParseRdmaTestFlags(argc, argv);
    if (FLAGS_task_group_ntags < 2) {
        FLAGS_task_group_ntags = 2;
    }
#endif  // BRPC_WITH_RDMA
    testing::InitGoogleTest(&argc, argv);
#if BRPC_WITH_RDMA
    if (FLAGS_rdma_test_enable) {
        // Enable READ before the block pool and private QPs are initialized.
        // An explicit --rdma_enable_read=false still exercises the SEND path.
        GFLAGS_NAMESPACE::SetCommandLineOptionWithMode(
            "rdma_enable_read", "true", GFLAGS_NAMESPACE::SET_FLAG_IF_DEFAULT);
        brpc::rdma::GlobalRdmaInitializeOrDie();
    }
#endif  // BRPC_WITH_RDMA
    return RUN_ALL_TESTS();
}

}  // namespace rdma_test
}  // namespace brpc

#endif  // BRPC_TEST_RDMA_READ_TEST_COMMON_H
