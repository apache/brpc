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

#include <climits>

DEFINE_bool(rdma_test_enable, false, "Enable tests requiring RDMA hardware.");

namespace brpc {
namespace rdma {
DECLARE_int32(rdma_memory_pool_initial_size_mb);
DECLARE_int32(rdma_memory_pool_increase_size_mb);
DECLARE_int32(rdma_memory_pool_max_regions);
DECLARE_int32(rdma_memory_pool_buckets);
extern void DestroyBlockPool();

namespace {

void PatchNet32(size_t offset, uint32_t value, std::string* bytes) {
    uint32_t net = butil::HostToNet32(value);
    bytes->replace(offset, sizeof(net), reinterpret_cast<const char*>(&net), sizeof(net));
}

TEST(RdmaReadFrameTest, select_read_suffix) {
    char data[36]{};
    butil::IOBuf rpc;
    ASSERT_EQ(0, AppendRegisteredMemory(&rpc, data, 18, IgnoreDeleter, {17, 0},
                                        RdmaAccess::REMOTE_READ));
    ASSERT_EQ(0, AppendRegisteredMemory(&rpc, data + 18, 18, IgnoreDeleter, {17, 0},
                                        RdmaAccess::REMOTE_READ));

    ReadFrame frame;
    ASSERT_TRUE(SelectReadSuffix(rpc, 32, 32, 32, 32, 1, &frame));
    ASSERT_EQ(1u, frame.segments.size());
    EXPECT_EQ(reinterpret_cast<uintptr_t>(data + 4), frame.segments[0].address);
    EXPECT_EQ(32u, frame.segments[0].length);
    EXPECT_EQ(0u, frame.segments[0].rkey);
    EXPECT_EQ(4u, frame.inline_size);
    EXPECT_EQ(32u, frame.bulk_size);

    EXPECT_FALSE(SelectReadSuffix(rpc, 0, 1, INT32_MAX, 1, 1, &frame));
    EXPECT_FALSE(SelectReadSuffix(rpc, rpc.size(), 1, INT32_MAX, 1, 1, &frame));
    EXPECT_FALSE(SelectReadSuffix(rpc, 32, 33, INT32_MAX, 1, 1, &frame));
    EXPECT_FALSE(SelectReadSuffix(rpc, 32, 1, 31, 1, 1, &frame));

    butil::IOBuf local_only;
    local_only.append("head");
    ASSERT_EQ(0, AppendRegisteredMemory(
        &local_only, data, 32, IgnoreDeleter, {17, 23}, RdmaAccess::LOCAL_ONLY));
    EXPECT_FALSE(SelectReadSuffix(local_only, 32, 1, INT32_MAX, 1, 4, &frame));

    butil::StringPiece piece("untouched");
    uint32_t rkey = 99;
    EXPECT_TRUE(GetBackingBlockRKey(rpc, 0, &piece, &rkey));
    EXPECT_EQ(data, piece.data());
    EXPECT_EQ(18u, piece.size());
    EXPECT_EQ(0u, rkey);

    piece = "untouched";
    rkey = 99;
    EXPECT_FALSE(GetBackingBlockRKey(local_only, 1, &piece, &rkey));
    EXPECT_EQ("untouched", piece);
    EXPECT_EQ(99u, rkey);
    EXPECT_FALSE(GetBackingBlockRKey(rpc, 2, &piece, &rkey));
    EXPECT_FALSE(GetBackingBlockRKey(rpc, 0, nullptr, &rkey));
    EXPECT_FALSE(GetBackingBlockRKey(rpc, 0, &piece, nullptr));
}

TEST(RdmaReadFrameTest, read_unaligned_page_slices) {
    constexpr uint32_t page = 64 * 1024;
    constexpr uint32_t offset = 48 * 1024;
    std::vector<char> data(10 * page);
    butil::IOBuf pages;
    for (uint32_t i = 0; i < 10; ++i) {
        ASSERT_EQ(0, AppendRegisteredMemory(
            &pages, data.data() + i * page, page, IgnoreDeleter, {17, i},
            RdmaAccess::REMOTE_READ));
    }

    // Growing the same slice crosses a page boundary before reaching 576 KiB.
    for (uint32_t kib : {512u, 544u, 576u}) {
        SCOPED_TRACE(kib);
        const uint32_t bulk = kib * 1024;
        const uint32_t count = kib == 512 ? 9 : 10;
        butil::IOBuf rpc;
        ASSERT_EQ(offset + bulk, pages.append_to(&rpc, offset + bulk));
        ReadFrame frame;
        ASSERT_TRUE(SelectReadSuffix(rpc, bulk, 8 * page, bulk, page, count, &frame));
        ASSERT_EQ(count, frame.segments.size());
        EXPECT_EQ(offset, frame.inline_size);
        EXPECT_EQ(bulk, frame.bulk_size);
        EXPECT_EQ(reinterpret_cast<uintptr_t>(data.data() + offset),
                  frame.segments.front().address);
        EXPECT_EQ(page - offset, frame.segments.front().length);
        EXPECT_EQ((offset + bulk) % page, frame.segments.back().length);
        EXPECT_FALSE(SelectReadSuffix(rpc, bulk, 8 * page, bulk, page, count - 1, &frame));
    }
}

TEST(RdmaReadFrameTest, read_segment_cost_boundaries) {
    constexpr uint32_t cost = 64 * 1024;
    constexpr uint32_t min_size = 8 * cost;
    std::vector<char> data(cost);
    butil::IOBuf rpc;
    rpc.append("head");
    // Reuse the same starting address so successive ranges cannot coalesce.
    auto append = [&](uint32_t size) {
        return AppendRegisteredMemory(&rpc, data.data(), size, IgnoreDeleter, {17, 0},
                                      RdmaAccess::REMOTE_READ);
    };
    ReadFrame frame;
    ASSERT_EQ(0, append(cost / 2));
    EXPECT_TRUE(SelectReadSuffix(rpc, cost / 2, cost / 2, cost, cost, 1, &frame));
    ASSERT_EQ(0, append(64));
    EXPECT_TRUE(SelectReadSuffix(rpc, cost / 2 + 64, cost / 2, cost, cost, 2, &frame));
    EXPECT_FALSE(SelectReadSuffix(rpc, cost / 2 + 64, cost / 2, cost, cost, 0, &frame));

    // A 64 KiB pool block with a 32-byte header carries 65,504 bytes.
    // With two partial ends, 512 KiB allows 9 segments, one more byte allows 10.
    rpc.clear();
    rpc.append("head");
    ASSERT_EQ(0, append(1));
    for (int i = 0; i < 8; ++i) {
        ASSERT_EQ(0, append(cost - 32));
    }
    ASSERT_EQ(0, append(256));
    ASSERT_TRUE(SelectReadSuffix(rpc, min_size + 1, min_size, INT32_MAX, cost, 10, &frame));
    EXPECT_EQ(10u, frame.segments.size());
    rpc.pop_back(1);
    EXPECT_FALSE(SelectReadSuffix(rpc, min_size, min_size, INT32_MAX, cost, 10, &frame));
    EXPECT_EQ(rpc.size(), frame.inline_size);
    EXPECT_EQ(0u, frame.bulk_size);
    EXPECT_TRUE(frame.segments.empty());
    EXPECT_TRUE(SelectReadSuffix(rpc, min_size, min_size, INT32_MAX, 0, 10, &frame));
    EXPECT_FALSE(SelectReadSuffix(rpc, min_size, min_size, INT32_MAX, 0, 9, &frame));
}

TEST(RdmaReadFrameTest, parse_and_encode_headers) {
    // Fragmented READ frame header + inner PRPC header.
    ReadFrame frame;
    frame.transfer_id = UINT64_C(0x123456789abcdef0);
    frame.inline_size = policy::RpcHeader::SIZE + 10;
    frame.bulk_size = 16;
    // The last byte may be at UINT64_MAX.
    frame.segments.push_back({UINT64_MAX - 15, 16, 7});
    butil::IOBuf wire;
    ASSERT_EQ(0, AppendReadFrameHeader(frame, &wire));
    size_t outer_len = wire.size();
    wire.append(MakeRpcHeader("PRPC", 26, 2));

    std::string raw = wire.to_string();
    butil::IOBuf fragmented;
    ReadFrame decoded;
    for (size_t i = 0; i < raw.size(); ++i) {
        ASSERT_EQ(EAGAIN, ParseReadFrameHeader(fragmented, 1, 26, &decoded));
        fragmented.push_back(raw[i]);
    }
    ASSERT_EQ(0, ParseReadFrameHeader(fragmented, 1, 26, &decoded));
    EXPECT_EQ(PROTOCOL_BAIDU_STD, decoded.rpc_header.protocol);
    EXPECT_EQ(outer_len, decoded.header_size);
    EXPECT_EQ(frame.transfer_id, decoded.transfer_id);
    EXPECT_EQ(frame.bulk_size, decoded.bulk_size);
    ASSERT_EQ(1u, decoded.segments.size());
    EXPECT_EQ(frame.segments[0].address, decoded.segments[0].address);
    EXPECT_EQ(7u, decoded.segments[0].rkey);
    EXPECT_EQ(EMSGSIZE, ParseReadFrameHeader(fragmented, 1, 25, &decoded));

    // Ordinary RPCs and stream frames share the same SEND byte stream.
    std::function<void(const char (&)[5], ProtocolType)> check_native =
        [&](const char (&magic)[5], ProtocolType proto) {
        butil::IOBuf hdr = MakeRpcHeader(magic, 8, 2);
        ASSERT_EQ(0, ParseReadFrameHeader(hdr, 0, 8, &decoded));
        EXPECT_EQ(proto, decoded.rpc_header.protocol);
        EXPECT_EQ(0u, decoded.header_size);
        EXPECT_EQ(0u, decoded.transfer_id);
        EXPECT_EQ(policy::RpcHeader::SIZE + 8u, decoded.inline_size);
        EXPECT_EQ(EMSGSIZE, ParseReadFrameHeader(hdr, 0, 7, &decoded));
        EXPECT_EQ(EPROTO, ParseReadFrameHeader(MakeRpcHeader(magic, 4, 5), 0, 8, &decoded));
        hdr.pop_back(1);
        EXPECT_EQ(EAGAIN, ParseReadFrameHeader(hdr, 0, 8, &decoded));
    };
    check_native("PRPC", PROTOCOL_BAIDU_STD);
    check_native("STRM", PROTOCOL_STREAMING_RPC);
#if BRPC_WITH_FLATBUFFERS
    check_native("FRPC", PROTOCOL_FLATBUFFERS_RPC);
#endif

    // Malformed READ headers are rejected before allocation.
    auto expect_corrupt = [&](size_t offset, uint32_t bad_val, int expected = EPROTO) {
        std::string copy = raw;
        PatchNet32(offset, bad_val, &copy);
        butil::IOBuf bad;
        bad.append(copy);
        // Keep the RPC body limit above INT_MAX to exercise the bulk size check.
        EXPECT_EQ(expected, ParseReadFrameHeader(bad, 1, UINT32_MAX, &decoded))
                << "offset=" << offset << " value=" << bad_val;
    };
    expect_corrupt(0, 0x52440201);          // Unsupported version.
    expect_corrupt(8, policy::RpcHeader::SIZE - 1);  // Truncated inner header.
    expect_corrupt(8, 25);                  // Mismatched inline length.
    {
        std::string zero_id = raw;
        PatchNet32(12, 0, &zero_id);
        PatchNet32(16, 0, &zero_id);
        butil::IOBuf bad;
        bad.append(zero_id);
        EXPECT_EQ(EPROTO, ParseReadFrameHeader(bad, 1, 64, &decoded));
    }
    expect_corrupt(20, 17);                 // Segment sum != bulk_size.
    expect_corrupt(20, static_cast<uint32_t>(INT_MAX) + 1, EMSGSIZE);
    expect_corrupt(32, UINT32_MAX - 14);    // Last byte wraps past UINT64_MAX.
    expect_corrupt(outer_len, 0x5354524d);  // STRM is valid only as ordinary SEND.
    expect_corrupt(outer_len + 8, 12);      // READ overlaps metadata (body - meta < bulk_size).

    // Reject invalid counts before waiting for any descriptors.
    for (uint32_t count : {0u, 2u}) {
        std::string fields = raw.substr(0, 28);
        PatchNet32(24, count, &fields);
        butil::IOBuf bad;
        bad.append(fields);
        EXPECT_EQ(EPROTO, ParseReadFrameHeader(bad, 1, 26, &decoded)) << count;
    }

    // An extra empty segment keeps the segment sum equal to bulk_size.
    std::string empty_segment = raw;
    PatchNet32(24, 2, &empty_segment);
    empty_segment.insert(outer_len, 16, '\0');
    butil::IOBuf bad;
    bad.append(empty_segment);
    EXPECT_EQ(EPROTO, ParseReadFrameHeader(bad, 2, 26, &decoded));
}

TEST(RdmaReadFrameTest, pool_rkey_fallback_and_local_only_override) {
    if (FLAGS_rdma_test_enable) {
        // Live RDMA initialization owns the global block_pool; covered in RdmaOneSidedTest.
        GTEST_SKIP();
    }
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    FLAGS_rdma_memory_pool_initial_size_mb = 32;
    FLAGS_rdma_memory_pool_increase_size_mb = 32;
    FLAGS_rdma_memory_pool_max_regions = 1;
    FLAGS_rdma_memory_pool_buckets = 1;
    RegisterCallback register_region =
        [](void*, size_t, RdmaAccess access, MemoryRegistration* keys) {
        EXPECT_EQ(RdmaAccess::REMOTE_READ, access);
        *keys = {11, 29};
        return true;
    };
    ASSERT_TRUE(InitBlockPool(register_region, RdmaAccess::REMOTE_READ));

    static void (*s_orig_dealloc)(void*) = nullptr;
    void* (*orig_alloc)(size_t) = butil::iobuf::blockmem_allocate;
    void (*orig_dealloc)(void*) = butil::iobuf::blockmem_deallocate;
    s_orig_dealloc = orig_dealloc;
    butil::iobuf::blockmem_deallocate = [](void* p) {
        if (DeallocBlock(p) != 0 && errno == ERANGE) {
            s_orig_dealloc(p);
        }
    };
    BRPC_SCOPE_EXIT {
        butil::iobuf::blockmem_allocate = orig_alloc;
        butil::iobuf::blockmem_deallocate = orig_dealloc;
        s_orig_dealloc = nullptr;
        DestroyBlockPool();
    };

    {
        butil::IOBuf pool_backing;
        {
            // Hook blockmem_allocate only around the explicit-sized block creation
            // so MakeRpcHeader() below never caches a pool block in TLS.
            butil::iobuf::blockmem_allocate = AllocBlock;
            BRPC_SCOPE_EXIT { butil::iobuf::blockmem_allocate = orig_alloc; };
            butil::IOBufAsZeroCopyOutputStream stream(&pool_backing, GetRdmaBlockSize());
            void* raw = nullptr;
            int sz = 0;
            ASSERT_TRUE(stream.Next(&raw, &sz));
            ASSERT_GT(sz, 0);
            memset(raw, 'L', sz);
        }
        butil::StringPiece piece = pool_backing.backing_block(0);
        ASSERT_FALSE(piece.empty());
        uint32_t pool_rkey = 0;
        ASSERT_TRUE(GetPoolRKey(piece.data(), piece.size(), &pool_rkey));
        EXPECT_EQ(29u, pool_rkey);

        ASSERT_NO_FATAL_FAILURE(CheckPoolReadAccess(pool_backing, 11, pool_rkey));

        uint32_t pool_lkey = 0;
        ASSERT_TRUE(GetPoolLKey(piece.data(), piece.size(), &pool_lkey));
        EXPECT_EQ(11u, pool_lkey);
    }
}

}  // namespace
}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_WITH_RDMA

int main(int argc, char** argv) {
    return brpc::rdma_test::RunRdmaReadTests(argc, argv);
}
