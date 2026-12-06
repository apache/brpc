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

#include <iostream>
#include "butil/time.h"
#include "butil/logging.h"
#include <brpc/memcache.h>
#include <brpc/channel.h>
#include <brpc/policy/memcache_binary_header.h>
#include <brpc/policy/memcache_binary_protocol.h>
#include <brpc/socket.h>
#include <butil/iobuf.h>
#include <butil/sys_byteorder.h>
#include <gflags/gflags.h>
#include <gtest/gtest.h>

namespace brpc {
DECLARE_int32(idle_timeout_second);
DECLARE_uint64(max_body_size);
} 

int main(int argc, char* argv[]) {
    brpc::FLAGS_idle_timeout_second = 0;
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

namespace {

TEST(MemcacheParserTest, RejectOversizedResponseBeforeBufferingBody) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_max_body_size = 1024;

    brpc::SocketId id;
    brpc::SocketOptions options;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
    ASSERT_EQ(0, socket->ReleaseAdditionalReference());

    brpc::policy::MemcacheResponseHeader header = {};
    header.magic = brpc::policy::MC_MAGIC_RESPONSE;
    header.total_body_length = butil::HostToNet32(1025);
    butil::IOBuf buf;
    buf.append(&header, sizeof(header));
    EXPECT_EQ(brpc::PARSE_ERROR_TOO_BIG_DATA,
              brpc::policy::ParseMemcacheMessage(
                  &buf, socket.get(), false, nullptr).error());

    socket.reset();
    EXPECT_EQ(-1, brpc::Socket::Status(id));
}

TEST(MemcacheParserTest, PopStoreRejectsNegativeValueSize) {
    // A STORE error response whose extras_length + key_length exceeds
    // total_body_length makes value_size negative. PopStore used to pass that
    // straight to cutn(&_err, value_size); the negative value became a huge
    // size_t and drained the rest of the (pipelined) buffer into the error
    // string. The sibling parsers PopGet/PopCounter/PopVersion already guard
    // value_size < 0; PopStore must do the same.
    brpc::policy::MemcacheResponseHeader header = {};
    header.magic = brpc::policy::MC_MAGIC_RESPONSE;
    header.command = brpc::policy::MC_BINARY_SET;
    header.status = 1;                 // non-zero: error response
    header.extras_length = 1;          // claims extras...
    header.key_length = 0;
    header.total_body_length = 0;      // ...but body carries none -> value_size = -1

    brpc::MemcacheResponse response;
    response.raw_buffer().append(&header, sizeof(header));
    // Bytes of a following pipelined response that must not leak into _err.
    const char next_response[] = "SECRET-NEXT-RESPONSE";
    response.raw_buffer().append(next_response, sizeof(next_response) - 1);

    uint64_t cas_value = 0;
    ASSERT_FALSE(response.PopSet(&cas_value));
    ASSERT_EQ("value_size=-1 is negative", response.LastError());
    ASSERT_EQ(std::string::npos, response.LastError().find("RESPONSE"));
    // Only the declared message (header + total_body_length) is dropped, so the
    // following pipelined response is still intact at the head of the buffer.
    ASSERT_EQ(sizeof(next_response) - 1, response.raw_buffer().size());
    ASSERT_EQ(next_response, response.raw_buffer().to_string());
}

// A MemcacheResponse holds every response of a pipelined batch back to back, and
// each Pop* must consume exactly the one message its header declares. These four
// cases are the ones where PopCounter/PopVersion did not: a response whose
// extras_length + key_length exceeds total_body_length made them pop past the end
// of their own message, and the paths that reject the body left it behind. Either
// way the next Pop* in the batch starts mid-message and reads server-chosen body
// bytes as a response header.
TEST(MemcacheParserTest, PopCounterDoesNotEatTheNextResponse) {
    brpc::policy::MemcacheResponseHeader header = {};
    header.magic = brpc::policy::MC_MAGIC_RESPONSE;
    header.command = brpc::policy::MC_BINARY_INCREMENT;
    header.status = 0;                 // success
    header.extras_length = 8;          // claims 8 bytes of extras...
    header.key_length = 0;
    header.total_body_length = 0;      // ...but declares an empty body

    brpc::MemcacheResponse response;
    response.raw_buffer().append(&header, sizeof(header));
    const char next_response[] = "NEXT-RESPONSE-IN-BATCH";
    response.raw_buffer().append(next_response, sizeof(next_response) - 1);

    uint64_t new_value = 0;
    uint64_t cas_value = 0;
    ASSERT_FALSE(response.PopIncrement(&new_value, &cas_value));
    ASSERT_EQ("value_size=-8 is negative", response.LastError());
    ASSERT_EQ(sizeof(next_response) - 1, response.raw_buffer().size());
    ASSERT_EQ(next_response, response.raw_buffer().to_string());
}

TEST(MemcacheParserTest, PopCounterDropsBodyThatIsNotACounter) {
    brpc::policy::MemcacheResponseHeader header = {};
    header.magic = brpc::policy::MC_MAGIC_RESPONSE;
    header.command = brpc::policy::MC_BINARY_INCREMENT;
    header.status = 0;                 // success
    header.extras_length = 0;
    header.key_length = 0;
    header.total_body_length = 4;      // a counter value must be 8 bytes

    brpc::MemcacheResponse response;
    response.raw_buffer().append(&header, sizeof(header));
    response.raw_buffer().append("ABCD", 4);
    const char next_response[] = "NEXT-RESPONSE-IN-BATCH";
    response.raw_buffer().append(next_response, sizeof(next_response) - 1);

    uint64_t new_value = 0;
    uint64_t cas_value = 0;
    ASSERT_FALSE(response.PopIncrement(&new_value, &cas_value));
    ASSERT_EQ("value_size=4 is not 8", response.LastError());
    ASSERT_EQ(sizeof(next_response) - 1, response.raw_buffer().size());
    ASSERT_EQ(next_response, response.raw_buffer().to_string());
}

TEST(MemcacheParserTest, PopVersionDoesNotEatTheNextResponse) {
    brpc::policy::MemcacheResponseHeader header = {};
    header.magic = brpc::policy::MC_MAGIC_RESPONSE;
    header.command = brpc::policy::MC_BINARY_VERSION;
    header.status = 0;                 // success
    header.extras_length = 4;          // claims 4 bytes of extras...
    header.key_length = 0;
    header.total_body_length = 0;      // ...but declares an empty body

    brpc::MemcacheResponse response;
    response.raw_buffer().append(&header, sizeof(header));
    const char next_response[] = "NEXT-RESPONSE-IN-BATCH";
    response.raw_buffer().append(next_response, sizeof(next_response) - 1);

    std::string version = "untouched";
    ASSERT_FALSE(response.PopVersion(&version));
    ASSERT_EQ("value_size=-4 is negative", response.LastError());
    ASSERT_EQ("untouched", version);
    ASSERT_EQ(sizeof(next_response) - 1, response.raw_buffer().size());
    ASSERT_EQ(next_response, response.raw_buffer().to_string());
}

TEST(MemcacheParserTest, PopVersionConsumesValueWithoutOutput) {
    brpc::policy::MemcacheResponseHeader header = {};
    header.magic = brpc::policy::MC_MAGIC_RESPONSE;
    header.command = brpc::policy::MC_BINARY_VERSION;
    header.status = 0;                 // success
    header.extras_length = 0;
    header.key_length = 0;
    header.total_body_length = 5;

    brpc::MemcacheResponse response;
    response.raw_buffer().append(&header, sizeof(header));
    response.raw_buffer().append("1.6.9", 5);
    const char next_response[] = "NEXT-RESPONSE-IN-BATCH";
    response.raw_buffer().append(next_response, sizeof(next_response) - 1);

    // A caller that does not want the string still gets the message consumed.
    ASSERT_TRUE(response.PopVersion(NULL));
    ASSERT_EQ(sizeof(next_response) - 1, response.raw_buffer().size());
    ASSERT_EQ(next_response, response.raw_buffer().to_string());
}

TEST(MemcacheParserTest, SaslAuthDoesNotReadHeaderAfterPop) {
    // ParseMemcacheMessage fetched the 24-byte response header (a pointer into
    // source's front block), popped those bytes with source->pop_front(), and
    // then still dereferenced header->command / header->status on the SASL_AUTH
    // path. Once the header sat alone in the front block, pop_front released it
    // and the two reads became a use-after-free. Put the header in a heap block
    // that is freed the moment its bytes are popped so the stale read is a
    // definite UAF (ASAN heap-use-after-free on the unpatched tree); the fix
    // reads the already byte-swapped local_header instead.
    brpc::SocketId id;
    brpc::SocketOptions options;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));

    // PopPipelinedInfo() must succeed to reach the SASL_AUTH branch.
    brpc::PipelinedInfo pi;
    pi.count = 1;
    socket->PushPipelinedInfo(pi);

    brpc::policy::MemcacheResponseHeader* header =
        (brpc::policy::MemcacheResponseHeader*)malloc(sizeof(*header));
    ASSERT_TRUE(header != NULL);
    memset(header, 0, sizeof(*header));
    header->magic = brpc::policy::MC_MAGIC_RESPONSE;
    header->command = brpc::policy::MC_BINARY_SASL_AUTH;
    header->status = butil::HostToNet16(1);  // non-zero: auth failure
    header->total_body_length = 0;           // no body: header is the whole front block

    butil::IOBuf buf;
    buf.append_user_data(header, sizeof(*header), [](void* p) { free(p); });

    brpc::ParseResult r = brpc::policy::ParseMemcacheMessage(
        &buf, socket.get(), false, nullptr);
    ASSERT_EQ(brpc::PARSE_ERROR_NO_RESOURCE, r.error());
}

static pthread_once_t download_memcached_once = PTHREAD_ONCE_INIT;
static pid_t g_mc_pid = -1;

static void RemoveMemcached() {
    puts("[Stopping memcached]");
    char cmd[256];
#if defined(BAIDU_INTERNAL)
    snprintf(cmd, sizeof(cmd), "kill %d; rm -rf memcached_for_test", g_mc_pid);
#else
    snprintf(cmd, sizeof(cmd), "kill %d", g_mc_pid);
#endif
    CHECK(0 == system(cmd));
    // Wait for mc to stop
    usleep(50000);
}

#define MEMCACHED_BIN "memcached"
#define MEMCACHED_PORT "11211"

static void RunMemcached() {
#if defined(BAIDU_INTERNAL)
    puts("Downloading memcached...");
    if (system("mkdir -p memcached_for_test && cd memcached_for_test && svn co https://svn.baidu.com/third-64/tags/memcached/memcached_1-4-15-100_PD_BL/bin") != 0) {
        puts("Fail to get memcached from svn");
        return;
    }
# undef MEMCACHED_BIN
# define MEMCACHED_BIN "memcached_for_test/bin/memcached";
#else
    if (system("which " MEMCACHED_BIN) != 0) {
        puts("Fail to find " MEMCACHED_BIN ", following tests will be skipped");
        return;
    }
#endif
    atexit(RemoveMemcached);

    g_mc_pid = fork();
    if (g_mc_pid < 0) {
        puts("Fail to fork");
        exit(1);
    } else if (g_mc_pid == 0) {
        puts("[Starting memcached]");
        char* const argv[] = { (char*)MEMCACHED_BIN,
                               (char*)"-p", (char*)MEMCACHED_PORT,
                               nullptr };
        if (execvp(MEMCACHED_BIN, argv) < 0) {
            puts("Fail to run " MEMCACHED_BIN);
            exit(1);
        }
    }
    // Wait for memcached to start.
    usleep(50000);
}

class MemcacheTest : public testing::Test {
protected:
    MemcacheTest() {}
    void SetUp() {
        pthread_once(&download_memcached_once, RunMemcached);
    }
    void TearDown() {
    }
};

TEST_F(MemcacheTest, sanity) {
    if (g_mc_pid < 0) {
        puts("Skipped due to absence of memcached");
        return;
    }
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_MEMCACHE;
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init("0.0.0.0:" MEMCACHED_PORT, &options));
    brpc::MemcacheRequest request;
    brpc::MemcacheResponse response;
    brpc::Controller cntl;

    // Clear all contents in MC which is still holding older data after
    // restarting in Ubuntu 18.04 (mc=1.5.6)
    request.Flush(0);
    channel.CallMethod(nullptr, &cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_TRUE(response.PopFlush());

    cntl.Reset();
    request.Clear();
    request.Get("hello");
    channel.CallMethod(nullptr, &cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    std::string value;
    uint32_t flags = 0;
    uint64_t cas_value = 0;
    ASSERT_FALSE(response.PopGet(&value, &flags, &cas_value));
    ASSERT_EQ("Not found", response.LastError());

    cntl.Reset();
    request.Clear();
    request.Set("hello", "world", 0xdeadbeef, 10, 0);
    channel.CallMethod(nullptr, &cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_TRUE(response.PopSet(&cas_value)) << response.LastError();
    ASSERT_EQ("", response.LastError());

    cntl.Reset();
    request.Clear();
    request.Get("hello");
    channel.CallMethod(nullptr, &cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed());
    ASSERT_TRUE(response.PopGet(&value, &flags, &cas_value));
    ASSERT_EQ("", response.LastError());
    ASSERT_EQ("world", value);
    ASSERT_EQ(0xdeadbeef, flags);
    std::cout << "cas_value=" << cas_value << std::endl;

    cntl.Reset();
    request.Clear();
    request.Set("hello", "world2", 0xdeadbeef, 10,
                cas_value/*intended match*/);
    channel.CallMethod(nullptr, &cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    uint64_t cas_value2 = 0;
    ASSERT_TRUE(response.PopSet(&cas_value2)) << response.LastError();

    cntl.Reset();
    request.Clear();
    request.Set("hello", "world3", 0xdeadbeef, 10,
                cas_value2 + 1/*intended unmatch*/);
    channel.CallMethod(nullptr, &cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    uint64_t cas_value3 = ~0;
    ASSERT_FALSE(response.PopSet(&cas_value3));
    std::cout << response.LastError() << std::endl;
    ASSERT_EQ(~0ul, cas_value3);
}

TEST_F(MemcacheTest, incr_and_decr) {
    if (g_mc_pid < 0) {
        puts("Skipped due to absence of memcached");
        return;
    }
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_MEMCACHE;
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init("0.0.0.0:" MEMCACHED_PORT, &options));
    brpc::MemcacheRequest request;
    brpc::MemcacheResponse response;
    brpc::Controller cntl;
    request.Increment("counter1", 2, 10, 10);
    request.Decrement("counter1", 1, 10, 10);
    request.Increment("counter1", 3, 10, 10);
    channel.CallMethod(nullptr, &cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    uint64_t new_value1 = 0;
    uint64_t cas_value1 = 0;
    ASSERT_TRUE(response.PopIncrement(&new_value1, &cas_value1));
    ASSERT_EQ(10ul, new_value1);
    uint64_t new_value2 = 0;
    uint64_t cas_value2 = 0;
    ASSERT_TRUE(response.PopDecrement(&new_value2, &cas_value2));
    ASSERT_EQ(9ul, new_value2);
    uint64_t new_value3 = 0;
    uint64_t cas_value3 = 0;
    ASSERT_TRUE(response.PopIncrement(&new_value3, &cas_value3));
    ASSERT_EQ(12ul, new_value3);
    std::cout << "cas1=" << cas_value1
              << " cas2=" << cas_value2
              << " cas3=" << cas_value3
              << std::endl;
}

TEST_F(MemcacheTest, version) {
    if (g_mc_pid < 0) {
        puts("Skipped due to absence of memcached");
        return;
    }
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_MEMCACHE;
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init("0.0.0.0:" MEMCACHED_PORT, &options));
    brpc::MemcacheRequest request;
    brpc::MemcacheResponse response;
    brpc::Controller cntl;
    request.Version();
    channel.CallMethod(nullptr, &cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    std::string version;
    ASSERT_TRUE(response.PopVersion(&version)) << response.LastError();
    std::cout << "version=" << version << std::endl;
}
} //namespace
