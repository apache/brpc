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

#include "butil/config.h"
#if BRPC_WITH_FLATBUFFERS
#include <gtest/gtest.h>
#include <gflags/gflags.h>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <thread>
#include <type_traits>
#include <vector>
#include "brpc/flatbuffers/message.h"
#include "brpc/flatbuffers/service.h"
#include <flatbuffers_message_generated.h>

#if !BRPC_WITH_GLOG
namespace logging {
DECLARE_bool(crash_on_fatal_log);
}
#endif

namespace {
using brpc::flatbuffers::Message;
using brpc::flatbuffers::MessageBuilder;
using brpc::flatbuffers::SlabAllocator;
using brpc::flatbuffers::ServiceDescriptor;
using brpc::flatbuffers::BrpcDescriptorTable;
using brpc::flatbuffers::kBufferAlignment;
using brpc_fbtest::Payload;

static_assert(!std::is_copy_constructible<MessageBuilder>::value);
static_assert(!std::is_copy_assignable<MessageBuilder>::value);
static_assert(!std::is_move_constructible<MessageBuilder>::value);
static_assert(!std::is_move_assignable<MessageBuilder>::value);

constexpr uint8_t kInvalidAlignments[] = {0, 3, 24, 128};

void FinishPayload(::flatbuffers::FlatBufferBuilder& builder,
                   const std::string& text, int64_t value = 42) {
    auto str = builder.CreateString(text);
    std::vector<int32_t> numbers = {1, -2, 3, 4000};
    auto values = builder.CreateVector(numbers);
    builder.Finish(brpc_fbtest::CreatePayload(builder, value, str, values));
}

Message MakeMessage(size_t length = 16, int64_t value = 42) {
    MessageBuilder builder(8);
    FinishPayload(builder, std::string(length, 'x'), value);
    return builder.ReleaseMessage();
}

void ExpectPayload(const Message& msg, size_t length, int64_t value = 42) {
    ASSERT_TRUE(msg.Verify<Payload>());
    const Payload* root = msg.GetRoot<Payload>();
    ASSERT_NE(nullptr, root);
    EXPECT_EQ(value, root->value());
    ASSERT_NE(nullptr, root->message());
    EXPECT_EQ(std::string(length, 'x'), root->message()->str());
    ASSERT_NE(nullptr, root->values());
    ASSERT_EQ(4u, root->values()->size());
    EXPECT_EQ(-2, root->values()->Get(1));
}

TEST(FlatbuffersTest, EmptyAndClear) {
    Message msg;
    EXPECT_EQ(nullptr, msg.data());
    EXPECT_EQ(nullptr, msg.GetRoot<Payload>());
    EXPECT_EQ(nullptr, msg.GetMutableRoot<Payload>());
    EXPECT_EQ(nullptr, msg.reduce_meta_size_and_get_buf(0));
    EXPECT_FALSE(msg.Verify<Payload>());
    EXPECT_EQ(0u, msg.size());
    butil::IOBuf wire;
    EXPECT_FALSE(brpc::flatbuffers::SerializeFbToIOBUF(&msg, wire));
    EXPECT_FALSE(brpc::flatbuffers::SerializeFbToIOBUF(nullptr, wire));
    EXPECT_FALSE(brpc::flatbuffers::ParseFbFromIOBUF(nullptr, 0, wire));
    msg = MakeMessage();
    msg.Clear();
    msg.Clear();
    EXPECT_EQ(nullptr, msg.data());
    EXPECT_EQ(0u, msg.get_meta_size());
    EXPECT_EQ(0u, msg.size());
}

TEST(FlatbuffersTest, ReleaseLifetimeAndGrowth) {
    for (size_t length : {0u, 16u, 63u, 1024u, 8192u, 32768u}) {
        SCOPED_TRACE(length);
        Message msg;
        const uint8_t* payload = nullptr;
        {
            MessageBuilder builder(8);
            FinishPayload(builder, std::string(length, 'x'));
            payload = builder.GetBufferPointer();
            msg = builder.ReleaseMessage();
            EXPECT_EQ(payload, msg.data());
            EXPECT_EQ(0u, builder.GetSize());
            FinishPayload(builder, "replacement");
        }
        ExpectPayload(msg, length);
        EXPECT_EQ(std::string(brpc::flatbuffers::kDefaultMetaSize, '\0'),
                  std::string(static_cast<const char*>(msg.mutable_buf_begin()),
                              msg.get_meta_size()));
    }
}

TEST(FlatbuffersTest, MessageMoveAndSwap) {
    Message first = MakeMessage(16, 1);
    const uint8_t* ptr = first.data();
    Message second(std::move(first));
    EXPECT_EQ(ptr, second.data());
    EXPECT_EQ(nullptr, first.data());
    EXPECT_EQ(0u, first.size());
    EXPECT_EQ(0u, first.get_meta_size());
    EXPECT_FALSE(first.Verify<Payload>());
    first = MakeMessage(8192, 2);
    second = std::move(first);
    EXPECT_EQ(nullptr, first.data());
    ExpectPayload(second, 8192, 2);
    Message* alias = &second;
    second = std::move(*alias);
    ExpectPayload(second, 8192, 2);
    first = MakeMessage(16, 3);
    first.Swap(second);
    ExpectPayload(first, 8192, 2);
    ExpectPayload(second, 16, 3);
    Message empty;
    second = std::move(empty);
    EXPECT_EQ(nullptr, second.data());
    EXPECT_EQ(nullptr, empty.data());
}

TEST(FlatbuffersTest, MergeFromAndCopyFromShareStorage) {
    Message source = MakeMessage(128, 7);
    Message merged = MakeMessage(16, 1);
    merged.MergeFrom(source);
    ExpectPayload(merged, 128, 7);
    EXPECT_EQ(source.data(), merged.data());
    merged.MergeFrom(merged);
    ExpectPayload(merged, 128, 7);

    Message copied = MakeMessage(32, 2);
    copied.CopyFrom(source);
    ExpectPayload(copied, 128, 7);
    EXPECT_EQ(source.data(), copied.data());

    uint8_t* buffer = static_cast<uint8_t*>(copied.mutable_data());
    uint8_t* table = buffer + ::flatbuffers::ReadScalar<::flatbuffers::uoffset_t>(buffer);
    const ::flatbuffers::soffset_t vtable_offset =
        ::flatbuffers::ReadScalar<::flatbuffers::soffset_t>(table);
    uint8_t* vtable = table - vtable_offset;
    const ::flatbuffers::voffset_t value_offset =
        ::flatbuffers::ReadScalar<::flatbuffers::voffset_t>(
            vtable + Payload::VT_VALUE);
    ASSERT_NE(0, value_offset);
    ::flatbuffers::WriteScalar<int64_t>(table + value_offset, 9);
    ExpectPayload(source, 128, 9);
    ExpectPayload(merged, 128, 9);
    ExpectPayload(copied, 128, 9);

    source.Clear();
    ExpectPayload(merged, 128, 9);
    ExpectPayload(copied, 128, 9);

    Message empty;
    merged.MergeFrom(empty);
    EXPECT_EQ(nullptr, merged.data());
    EXPECT_EQ(0u, merged.size());
}

TEST(FlatbuffersTest, BuilderGrowthAndReusePreserveReleasedMessages) {
    MessageBuilder builder(8);
    std::vector<Message> messages;
    for (int round = 0; round < 3; ++round) {
        // Grow the buffer again after caching the shared string's offset.
        const std::string text(128, 'a' + round);
        auto str = builder.CreateSharedString(text);
        auto values = builder.CreateVector(std::vector<int32_t>(4096, round));
        EXPECT_EQ(str.o, builder.CreateSharedString(text).o);
        builder.Finish(brpc_fbtest::CreatePayload(builder, round, str, values));
        const uint8_t* data = builder.GetBufferPointer();
        messages.push_back(builder.ReleaseMessage());
        EXPECT_EQ(data, messages.back().data());
        EXPECT_EQ(0u, builder.GetSize());
    }
    for (size_t i = 0; i < messages.size(); ++i) {
        const Message& msg = messages[i];
        ASSERT_TRUE(msg.Verify<Payload>());
        const Payload* root = msg.GetRoot<Payload>();
        EXPECT_EQ(static_cast<int64_t>(i), root->value());
        ASSERT_NE(nullptr, root->message());
        EXPECT_EQ(std::string(128, 'a' + i), root->message()->str());
        ASSERT_NE(nullptr, root->values());
        ASSERT_EQ(4096u, root->values()->size());
        EXPECT_EQ(static_cast<int32_t>(i), root->values()->Get(4095));
    }
}

TEST(FlatbuffersTest, SerializeConstAndRetainWireStorage) {
    butil::IOBuf wire;
    {
        const Message msg = MakeMessage(8192);
        ASSERT_TRUE(brpc::flatbuffers::SerializeFbToIOBUF(&msg, wire));
        EXPECT_EQ(msg.size() + msg.get_meta_size(), wire.size());
    }
    Message parsed;
    const size_t meta = brpc::flatbuffers::kDefaultMetaSize;
    ASSERT_TRUE(brpc::flatbuffers::ParseFbFromIOBUF(
        &parsed, wire.size() - meta, wire, meta));
    wire.clear();
    ExpectPayload(parsed, 8192);
}

TEST(FlatbuffersTest, ParseAlignedStorageIsSharedAndRetained) {
    Message source = MakeMessage();
    void* raw = nullptr;
    ASSERT_EQ(0, posix_memalign(&raw, brpc::flatbuffers::kBufferAlignment,
                               source.size()));
    memcpy(raw, source.data(), source.size());
    int frees = 0;
    butil::IOBuf wire;
    ASSERT_EQ(0, wire.append_user_data(raw, source.size(), [&frees](void* p) {
        ++frees;
        free(p);
    }));
    Message parsed;
    ASSERT_TRUE(parsed.parse_msg_from_iobuf(wire, source.size(), 0));
    EXPECT_EQ(raw, parsed.data());
    wire.clear();
    EXPECT_EQ(0, frees);
    ExpectPayload(parsed, 16);
    parsed.Clear();
    EXPECT_EQ(1, frees);
}

TEST(FlatbuffersTest, ParseUsesPayloadAlignmentAfterMetadata) {
    for (size_t alignment : {4u, 8u, 16u, 32u, 64u}) {
        SCOPED_TRACE(alignment);
        // Omit the int64 field for the four-byte case.
        const int64_t value = alignment == 4 ? 0 : 42;
        Message source = MakeMessage(16, value);
        for (size_t meta : {alignment, alignment / 2}) {
            SCOPED_TRACE(meta);
            void* raw = nullptr;
            const size_t total = meta + source.size();
            ASSERT_EQ(0, posix_memalign(&raw, kBufferAlignment, total));
            auto* payload = static_cast<uint8_t*>(raw) + meta;
            memset(raw, 'h', meta);
            memcpy(payload, source.data(), source.size());
            butil::IOBuf wire;
            ASSERT_EQ(0, wire.append_user_data(raw, total, free));
            Message parsed;
            ASSERT_TRUE(parsed.parse_msg_from_iobuf(
                wire, source.size(), meta, alignment));
            if (meta == alignment) {
                ASSERT_EQ(payload, parsed.data());
            } else {
                ASSERT_NE(payload, parsed.data());
                ASSERT_EQ(0u, reinterpret_cast<uintptr_t>(parsed.data()) %
                                  kBufferAlignment);
            }
            ASSERT_EQ(meta, parsed.get_meta_size());
            ASSERT_EQ(source.size(), parsed.size());
            EXPECT_EQ(0, memcmp(raw, parsed.mutable_buf_begin(), total));
            wire.clear();
            ExpectPayload(parsed, 16, value);
        }
    }
}

TEST(FlatbuffersTest, ParseByteAndWordAlignedStorage) {
    alignas(kBufferAlignment) uint8_t bytes[16] = {};
    for (size_t alignment : {1u, 2u}) {
        butil::IOBuf wire;
        ASSERT_EQ(0, wire.append_user_data(bytes + alignment, 8, [](void*) {}));
        Message parsed;
        ASSERT_TRUE(parsed.parse_msg_from_iobuf(wire, 8, 0, alignment));
        EXPECT_EQ(bytes + alignment, parsed.data());
    }
}

TEST(FlatbuffersTest, ParseLegacyOverloadsRequireFullAlignment) {
    alignas(kBufferAlignment) uint8_t bytes[64] = {};
    auto* payload = bytes + 32;
    butil::IOBuf wire;
    ASSERT_EQ(0, wire.append_user_data(payload, 32, [](void*) {}));
    Message parsed;
    ASSERT_TRUE(parsed.parse_msg_from_iobuf(wire, 32, 0));
    EXPECT_NE(payload, parsed.data());
    ASSERT_TRUE(brpc::flatbuffers::ParseFbFromIOBUF(&parsed, 32, wire));
    EXPECT_NE(payload, parsed.data());
    ASSERT_TRUE(brpc::flatbuffers::ParseFbFromIOBUF(&parsed, 32, wire, 0, 32));
    EXPECT_EQ(payload, parsed.data());
}

TEST(FlatbuffersTest, ParseRejectsInvalidAlignmentWithoutChangingMessage) {
    Message msg = MakeMessage();
    const uint8_t* data = msg.data();
    Message source = MakeMessage(32);
    butil::IOBuf wire;
    ASSERT_TRUE(source.append_msg_to_iobuf(wire));
    for (size_t alignment : kInvalidAlignments) {
        SCOPED_TRACE(alignment);
        EXPECT_FALSE(msg.parse_msg_from_iobuf(
            wire, source.size(), source.get_meta_size(), alignment));
        EXPECT_EQ(data, msg.data());
        ExpectPayload(msg, 16);
    }
}

TEST(FlatbuffersTest, ParseFragmentedUnalignedAndReplace) {
    for (size_t length : {16u, 8192u, 32768u}) {
        Message source = MakeMessage(length);
        butil::IOBuf wire;
        const size_t split = source.size() / 2;
        void* first = malloc(split);
        void* second = malloc(source.size() - split);
        memcpy(first, source.data(), split);
        memcpy(second, source.data() + split, source.size() - split);
        ASSERT_EQ(0, wire.append_user_data(first, split, free));
        ASSERT_EQ(0, wire.append_user_data(second, source.size() - split, free));
        ASSERT_EQ(2u, wire.backing_block_num());
        Message parsed = MakeMessage(1);
        ASSERT_TRUE(parsed.parse_msg_from_iobuf(wire, source.size(), 0));
        // Even an 8-byte aligned first block cannot hold the entire payload.
        ASSERT_TRUE(parsed.parse_msg_from_iobuf(wire, source.size(), 0, 8));
        EXPECT_NE(first, parsed.data());
        wire.clear();
        ExpectPayload(parsed, length);
        EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(parsed.data()) %
                      brpc::flatbuffers::kBufferAlignment);

        char* bytes = static_cast<char*>(malloc(source.size() + 1));
        bytes[0] = 'h';
        memcpy(bytes + 1, source.data(), source.size());
        ASSERT_EQ(0, wire.append_user_data(bytes, source.size() + 1, free));
        ASSERT_TRUE(parsed.parse_msg_from_iobuf(wire, source.size(), 1));
        EXPECT_NE(bytes + 1, reinterpret_cast<const char*>(parsed.data()));
        wire.clear();
        ExpectPayload(parsed, length);
        EXPECT_EQ(1u, parsed.get_meta_size());
    }
}

TEST(FlatbuffersTest, ParseRejectsBadFramingWithoutChangingMessage) {
    Message msg = MakeMessage(16);
    const uint8_t* data = msg.data();
    butil::IOBuf buf;
    buf.append("abcd");
    EXPECT_FALSE(msg.parse_msg_from_iobuf(buf, 0, 4));
    EXPECT_FALSE(msg.parse_msg_from_iobuf(buf, 4, 1));
    EXPECT_FALSE(msg.parse_msg_from_iobuf(buf, 5, 0));
    EXPECT_FALSE(msg.parse_msg_from_iobuf(buf, 1, 5));
    EXPECT_FALSE(msg.parse_msg_from_iobuf(buf, std::numeric_limits<size_t>::max(), 5));
    EXPECT_FALSE(msg.parse_msg_from_iobuf(buf, 5, std::numeric_limits<size_t>::max()));
    EXPECT_EQ(data, msg.data());
    ExpectPayload(msg, 16);
}

TEST(FlatbuffersTest, InvalidPayloadAndOptionalString) {
    Message msg;
    for (size_t size : {1u, 3u, 4u, 16u, 64u}) {
        butil::IOBuf buf;
        buf.append(std::string(size, '\xff'));
        ASSERT_TRUE(msg.parse_msg_from_iobuf(buf, size, 0));
        EXPECT_FALSE(msg.Verify<Payload>());
    }
    MessageBuilder builder;
    builder.Finish(brpc_fbtest::CreatePayload(builder));
    msg = builder.ReleaseMessage();
    ASSERT_TRUE(msg.Verify<Payload>());
    EXPECT_EQ(nullptr, msg.GetRoot<Payload>()->message());
    // The schema allows an absent string; callers must not dereference it.
    msg = MakeMessage();
    memset(msg.mutable_data(), 0xff, sizeof(::flatbuffers::uoffset_t));
    EXPECT_FALSE(msg.Verify<Payload>());
}

TEST(FlatbuffersTest, ShrinkMetadataDoesNotMovePayload) {
    Message msg = MakeMessage(16);
    const uint8_t* data = msg.data();
    EXPECT_EQ(nullptr, msg.reduce_meta_size_and_get_buf(65));
    ASSERT_NE(nullptr, msg.reduce_meta_size_and_get_buf(36));
    memset(msg.mutable_buf_begin(), 'm', 36);
    EXPECT_EQ(data, msg.data());
    ExpectPayload(msg, 16);
    EXPECT_EQ(data, msg.reduce_meta_size_and_get_buf(0));
    EXPECT_EQ(data, msg.reduce_meta_size_and_get_buf(0));
    EXPECT_EQ(nullptr, msg.reduce_meta_size_and_get_buf(1));
    EXPECT_EQ(0u, msg.get_meta_size());
    butil::IOBuf wire;
    ASSERT_TRUE(msg.append_msg_to_iobuf(wire));
    EXPECT_EQ(msg.size(), wire.size());
}

TEST(FlatbuffersTest, DeallocateNullIsAlwaysANoOp) {
    SlabAllocator allocator;
    allocator.deallocate(nullptr, 0);
    uint8_t* first = allocator.allocate(64);
    allocator.deallocate(nullptr, 0);
    uint8_t* second = allocator.allocate(64);
    allocator.deallocate(nullptr, 0);
    allocator.deallocate(first, 64);
    allocator.deallocate(second, 64);
}

void* FailBlockAllocation(size_t) { return nullptr; }

class FlatbuffersDeathTest : public ::testing::Test {
protected:
    void SetUp() override {
        _old_style = GTEST_FLAG_GET(death_test_style);
        GTEST_FLAG_SET(death_test_style, "threadsafe");
#if !BRPC_WITH_GLOG
        _old = logging::FLAGS_crash_on_fatal_log;
        logging::FLAGS_crash_on_fatal_log = false;
#endif
    }
    void TearDown() override {
        GTEST_FLAG_SET(death_test_style, _old_style);
#if !BRPC_WITH_GLOG
        logging::FLAGS_crash_on_fatal_log = _old;
#endif
    }
private:
    bool _old = false;
    std::string _old_style;
};

TEST_F(FlatbuffersDeathTest, AllocationFailureIsChecked) {
    EXPECT_DEATH({
        butil::iobuf::blockmem_allocate.store(FailBlockAllocation,
                                              butil::memory_order_release);
        SlabAllocator allocator;
        allocator.allocate(1024 * 1024);
    }, "Fail to allocate");
    EXPECT_DEATH({
        MessageBuilder builder(8);
        builder.CreateString("first");
        butil::iobuf::blockmem_allocate.store(FailBlockAllocation,
                                              butil::memory_order_release);
        builder.CreateString(std::string(1024 * 1024, 'x'));
    }, "Fail to allocate");
}

TEST_F(FlatbuffersDeathTest, RejectsUnsafeAllocatorInputsAndUnfinishedRelease) {
    EXPECT_DEATH({ MessageBuilder builder(0); }, "Invalid FlatBuffers initial size");
    EXPECT_DEATH({ SlabAllocator a; a.allocate(0); }, "");
    EXPECT_DEATH({ SlabAllocator a; a.allocate(std::numeric_limits<size_t>::max()); }, "");
    EXPECT_DEATH({
        SlabAllocator allocator;
        allocator.allocate(64);
        allocator.allocate(64);
        allocator.allocate(64);
    }, "No free FlatBuffers allocator slot");
    EXPECT_DEATH({ MessageBuilder builder; builder.ReleaseMessage(); }, "Finish");
}

TEST_F(FlatbuffersDeathTest, RejectsReleaseAfterBaseBuilderSwap) {
    EXPECT_DEATH({
        MessageBuilder builder;
        ::flatbuffers::FlatBufferBuilder& base = builder;
        ::flatbuffers::FlatBufferBuilder other;
        base.Swap(other);
        FinishPayload(builder, "foreign");
        builder.ReleaseMessage();
    }, "Expected exactly one active FlatBuffers allocator slot");
    EXPECT_DEATH({
        MessageBuilder builder;
        ::flatbuffers::FlatBufferBuilder& base = builder;
        ::flatbuffers::FlatBufferBuilder other;
        // The original slot stays active, but the new payload is outside it.
        FinishPayload(builder, "original");
        base.Swap(other);
        FinishPayload(builder, "foreign");
        builder.ReleaseMessage();
    }, "Invalid FlatBuffers storage|FlatBuffers message exceeds storage");
}

TEST_F(FlatbuffersDeathTest, RejectsReleaseWithDetachedBufferStillAlive) {
    EXPECT_DEATH({
        MessageBuilder builder;
        ::flatbuffers::FlatBufferBuilder& base = builder;
        FinishPayload(builder, "first");
        auto detached = base.Release();
        builder.Clear();
        FinishPayload(builder, "second");
        builder.ReleaseMessage();
    }, "Expected exactly one active FlatBuffers allocator slot");
}

TEST(FlatbuffersDescriptorTest, SparseStableIDsAndCanonicalNames) {
    ServiceDescriptor first;
    ASSERT_EQ(0, first.init({"test.", "Benchmark", "One Two Three", {2, 5, 1}}));
    EXPECT_EQ("test.Benchmark", first.full_name());
    EXPECT_EQ(3, first.method_count());
    EXPECT_EQ(2, first.method(0)->index());
    EXPECT_EQ(5, first.method(1)->index());
    EXPECT_EQ("test.Benchmark.Two", first.method(1)->full_name());
    EXPECT_EQ(&first, first.method(0)->service());
    EXPECT_EQ(first.method(1), first.FindMethodByIndex(5));
    EXPECT_EQ(nullptr, first.FindMethodByIndex(3));
    EXPECT_EQ(nullptr, first.method(-1));
    EXPECT_EQ(nullptr, first.method(3));
    ServiceDescriptor reduced;
    ASSERT_EQ(0, reduced.init({"test", "Benchmark", "Three Two", {1, 5}}));
    EXPECT_EQ(first.index(), reduced.index());
    EXPECT_EQ(first.FindMethodByIndex(5)->index(), reduced.method(1)->index());
    EXPECT_EQ(first.FindMethodByIndex(5)->full_name(), reduced.method(1)->full_name());
    EXPECT_NE(0, first.init({"test", "Other", "Call", {3}}));
    EXPECT_EQ("test.Benchmark", first.full_name());
}

TEST(FlatbuffersDescriptorTest, LegacyGlobalAndWhitespace) {
    ServiceDescriptor desc;
    ASSERT_EQ(0, desc.init({"", "Global", " First\tSecond\n Third ", {}}));
    EXPECT_EQ("Global", desc.full_name());
    EXPECT_EQ(3, desc.method_count());
    EXPECT_EQ(0, desc.method(0)->index());
    EXPECT_EQ(2, desc.method(2)->index());
    EXPECT_EQ("Global.First", desc.method(0)->full_name());
    for (int i = 0; i < desc.method_count(); ++i) {
        EXPECT_EQ(kBufferAlignment, desc.method(i)->request_alignment());
        EXPECT_EQ(kBufferAlignment, desc.method(i)->response_alignment());
    }
    brpc::flatbuffers::MethodDescriptor legacy("First", &desc, 0);
    EXPECT_EQ(kBufferAlignment, legacy.request_alignment());
    EXPECT_EQ(kBufferAlignment, legacy.response_alignment());
}

TEST(FlatbuffersDescriptorTest, AlignmentsDefaultIndependently) {
    ServiceDescriptor requests;
    ASSERT_EQ(0, requests.init({"test", "Svc", "A B", {41, 7}, {8, 4}}));
    EXPECT_EQ(8u, requests.FindMethodByIndex(41)->request_alignment());
    EXPECT_EQ(4u, requests.FindMethodByIndex(7)->request_alignment());
    EXPECT_EQ(kBufferAlignment, requests.method(0)->response_alignment());

    ServiceDescriptor* output = nullptr;
    ASSERT_EQ(0, brpc::flatbuffers::parse_service_descriptors(
        {"test", "Svc", "A B", {41, 7}, {}, {32, 16}}, &output));
    std::unique_ptr<ServiceDescriptor> responses(output);
    EXPECT_EQ(kBufferAlignment, responses->method(1)->request_alignment());
    EXPECT_EQ(32u, responses->method(0)->response_alignment());
    EXPECT_EQ(16u, responses->method(1)->response_alignment());
}

TEST(FlatbuffersDescriptorTest, InvalidAlignments) {
    ServiceDescriptor desc;
    const auto reject = [&](const std::vector<uint8_t>& requests,
                            const std::vector<uint8_t>& responses) {
        const BrpcDescriptorTable table = {"test", "Svc", "A B", {}, requests, responses};
        errno = 0;
        EXPECT_EQ(-1, desc.init(table));
        EXPECT_EQ(EINVAL, errno);
        EXPECT_EQ(0, desc.method_count());
        ServiceDescriptor* output = &desc;
        errno = 0;
        EXPECT_EQ(-1, brpc::flatbuffers::parse_service_descriptors(
            table, &output));
        EXPECT_EQ(EINVAL, errno);
        EXPECT_EQ(&desc, output);
    };
    reject({8}, {});
    reject({}, {8, 4, 16});
    for (uint8_t alignment : kInvalidAlignments) {
        reject({4, alignment}, {});
        reject({}, {8, alignment});
    }
}

TEST(FlatbuffersDescriptorTest, InvalidTablesAndFailureOwnership) {
    const std::vector<BrpcDescriptorTable> invalid = {
        {"test", "", "A", {}}, {"test", "Service", "", {}},
        {"test", "Service", "A A", {1, 2}},
        {"test", "Service", "A B", {1, 1}},
        {"test", "Service", "A B", {1}},
        {"test", "Service", "A B", {-1, 2}},
        {"test..", "Service", "A", {}}, {".", "Service", "A", {}},
        {"test", "Bad.Name", "A", {}}, {"test", "Service", "1Bad", {}}
    };
    ServiceDescriptor desc;
    for (const auto& table : invalid) {
        errno = 0;
        EXPECT_EQ(-1, desc.init(table));
        EXPECT_EQ(EINVAL, errno);
        EXPECT_EQ(0, desc.method_count());
        ServiceDescriptor* output = &desc;
        EXPECT_NE(0, brpc::flatbuffers::parse_service_descriptors(table, &output));
        EXPECT_EQ(&desc, output);
    }
    ASSERT_EQ(0, desc.init({"test", "Service", "A", {0}}));
    EXPECT_NE(0, brpc::flatbuffers::parse_service_descriptors(
        {"test", "Service", "A", {0}}, nullptr));
    ServiceDescriptor* output = nullptr;
    ASSERT_EQ(0, brpc::flatbuffers::parse_service_descriptors(
        {"test", "Service", "A", {0}}, &output));
    std::unique_ptr<ServiceDescriptor> owner(output);
    EXPECT_EQ("test.Service", owner->full_name());
    EXPECT_EQ(kBufferAlignment, owner->method(0)->request_alignment());
    EXPECT_EQ(kBufferAlignment, owner->method(0)->response_alignment());
}

}  // namespace
#endif  // BRPC_WITH_FLATBUFFERS
