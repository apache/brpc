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

// brpc - A framework to host and access services throughout Baidu.

// Date: Sun Jul 13 15:04:18 CST 2014

#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
#include <gtest/gtest.h>
#include <memory>
#include "gperftools_helper.h"
#include "bthread/countdown_event.h"
#include "butil/atomicops.h"
#include "butil/time.h"
#include "butil/macros.h"
#include "butil/fd_utility.h"
#include "butil/fd_guard.h"
#include "butil/memory/scope_guard.h"
#include "butil/unix_socket.h"
#include "brpc/acceptor.h"
#include "brpc/errno.pb.h"
#include "brpc/global.h"
#include "brpc/policy/http_rpc_protocol.h"
#include "brpc/policy/hulu_pbrpc_protocol.h"
#include "brpc/policy/rpc_message.h"

void EmptyProcessHuluRequest(brpc::InputMessageBase* msg_base) {
    brpc::DestroyingPtr<brpc::InputMessageBase> a(msg_base);
}

int main(int argc, char* argv[]) {
    testing::InitGoogleTest(&argc, argv);
    brpc::Protocol dummy_protocol = 
                             { brpc::policy::ParseHuluMessage,
                               brpc::SerializeRequestDefault, 
                               brpc::policy::PackHuluRequest,
                               EmptyProcessHuluRequest, EmptyProcessHuluRequest,
                               nullptr, nullptr, nullptr,
                               brpc::CONNECTION_TYPE_ALL, "dummy_hulu" };
    // Private protocols must not reuse builtin IDs (30 is fb_rpc); use the
    // last slot of the protocol table.
    EXPECT_EQ(0,  RegisterProtocol((brpc::ProtocolType)127, dummy_protocol));
    return RUN_ALL_TESTS();
}

class MessengerTest : public ::testing::Test{
protected:
    MessengerTest(){
    };
    virtual ~MessengerTest(){};
    virtual void SetUp() {
    };
    virtual void TearDown() {
    };
};

TEST_F(MessengerTest, non_protocol_handlers_respect_capacity) {
    brpc::InputMessenger messenger(1);
    brpc::InputMessageHandler handler;
    handler.parse = brpc::policy::ParseHuluMessage;
    handler.process = EmptyProcessHuluRequest;
    handler.verify = nullptr;
    handler.arg = nullptr;
    handler.name = "dummy_hulu";
    ASSERT_EQ(0, messenger.AddNonProtocolHandler(handler));
    ASSERT_EQ(-1, messenger.AddNonProtocolHandler(handler));
}

TEST_F(MessengerTest, authentication_failure_rejects_subsequent_messages) {
    brpc::GlobalInitializeOrDie();
    struct AuthState {
        mutable int verify_calls = 0;
    } state;
    auto reject = [](const brpc::InputMessageBase* msg) {
        ++static_cast<const AuthState*>(msg->arg())->verify_calls;
        return false;
    };
    auto process = [](brpc::InputMessageBase* msg) {
        msg->Destroy();
        ADD_FAILURE() << "Dispatched a rejected message";
    };
    brpc::InputMessenger messenger(1);
    ASSERT_EQ(0, messenger.AddNonProtocolHandler(
        {brpc::policy::ParseHuluMessage, process, reject, &state, "dummy_hulu"}));
    brpc::SocketId id;
    ASSERT_EQ(0, messenger.Create(brpc::SocketOptions(), &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
    auto& input = socket->fd_input_processor();
    ASSERT_FALSE(socket->Failed());

    // Keep the original reference to exercise the cached authentication
    // error even after the first rejection prevents new socket lookups.
    const char frame[12] = "HULU";
    for (int i = 0; i < 2; ++i) {
        brpc::InputMessageClosure last_msg;
        input.read_buf().append(frame, sizeof(frame));
        ASSERT_EQ(-1, input.ProcessNewMessage(sizeof(frame), false, 0, 0, &last_msg));
        EXPECT_TRUE(input.read_buf().empty());
        EXPECT_EQ(1, state.verify_calls);
        EXPECT_TRUE(socket->Failed());
        EXPECT_EQ(brpc::ERPCAUTH, socket->non_zero_error_code());
        brpc::SocketUniquePtr lookup;
        EXPECT_EQ(-1, brpc::Socket::Address(id, &lookup));
    }
}

#if BRPC_WITH_RDMA || BRPC_WITH_URMA
TEST_F(MessengerTest, rpc_message_consumes_read_completion_once) {
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(brpc::SocketOptions(), &id));
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
    socket->ReleaseAdditionalReference();

    // Exercise the transport-independent completion without a device or a QP.
    for (int error : {ENOBUFS, 0}) {
        brpc::DestroyingPtr<brpc::policy::RpcMessage> msg(brpc::policy::RpcMessage::Get());
        ASSERT_NE(nullptr, msg.get());
        EXPECT_EQ(0u, msg->read_bulk_size);
        EXPECT_EQ(0, msg->read_allocation_error);
        EXPECT_FALSE(msg->read_handle.valid());
        msg->payload.append("body");
        msg->read_bulk_size = 4;
        auto completion = std::make_shared<brpc::ReadCompletion>();
        ASSERT_TRUE(completion->Init());
        msg->read_handle = brpc::ReadReceiveHandle(completion);
        completion->allocation_error = error;
        if (error == 0) {
            completion->target.append("bulk");
        }
        completion->Signal(brpc::ReadCompletion::SLOT_READY);
        std::weak_ptr<brpc::ReadCompletion> observer = completion;
        completion.reset();
        ASSERT_TRUE(msg->WaitForRead(socket.get()));
        EXPECT_TRUE(observer.expired());
        EXPECT_FALSE(msg->read_handle.valid());
        ASSERT_TRUE(msg->WaitForRead(socket.get()));
        EXPECT_EQ(error, msg->read_allocation_error);
        EXPECT_EQ(error == 0 ? "bodybulk" : "body", msg->payload.to_string());
    }
}
#endif

TEST_F(MessengerTest, pins_baidu_std_when_prefix_excludes_handshakes) {
    brpc::GlobalInitializeOrDie();
    brpc::InputMessenger messenger;
    for (brpc::ProtocolType type : {brpc::PROTOCOL_BAIDU_STD,
                                    brpc::PROTOCOL_RDMA_HANDSHAKE}) {
        const brpc::Protocol* protocol = brpc::FindProtocol(type);
        ASSERT_NE(nullptr, protocol);
        ASSERT_EQ(0, messenger.AddHandler({protocol->parse, protocol->process_request,
                                           nullptr, nullptr, protocol->name}));
    }
    brpc::SocketId id;
    ASSERT_EQ(0, messenger.Create(brpc::SocketOptions(), &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
    brpc::InputMessengerProcessor& input = socket->fd_input_processor();
    brpc::InputMessageClosure last_msg;

    // A partial PRPC magic already excludes both upgrade protocols.
    input.read_buf().append("P", 1);
    ASSERT_EQ(0, input.ProcessNewMessage(1, false, 0, 0, &last_msg));
    EXPECT_EQ(brpc::PROTOCOL_BAIDU_STD, socket->preferred_index());

    // The same parser handles the rest of the magic.
    input.read_buf().append("RPC", 3);
    ASSERT_EQ(0, input.ProcessNewMessage(3, false, 0, 0, &last_msg));
    EXPECT_EQ(brpc::PROTOCOL_BAIDU_STD, socket->preferred_index());
}

TEST_F(MessengerTest, tracks_message_boundary_after_consuming_http_headers) {
    brpc::GlobalInitializeOrDie();
    brpc::SocketOptions options;
    options.user = brpc::get_client_side_messenger();
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
    BRPC_SCOPE_EXIT { socket->SetFailed(); };
    socket->set_preferred_index(brpc::PROTOCOL_HTTP);
    auto& input = socket->fd_input_processor();
    brpc::InputMessageClosure last_msg;
    ASSERT_TRUE(input.AtMessageBoundary());

    // HTTP consumes the headers before the body arrives.
    const char headers[] = "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\n";
    input.read_buf().append(headers, sizeof(headers) - 1);
    ASSERT_EQ(0, input.ProcessNewMessage(sizeof(headers) - 1, false, 0, 0, &last_msg));
    EXPECT_TRUE(input.read_buf().empty());
    EXPECT_FALSE(input.AtMessageBoundary());
    EXPECT_EQ(0u, input.avg_msg_size());

    input.read_buf().append("body", 4);
    ASSERT_EQ(0, input.ProcessNewMessage(4, false, 0, 0, &last_msg));
    brpc::DestroyingPtr<brpc::InputMessageBase> message(last_msg.release());
    EXPECT_NE(nullptr, message.get());
    EXPECT_TRUE(input.AtMessageBoundary());
    EXPECT_EQ(sizeof(headers) - 1 + 4, input.avg_msg_size());
}

TEST_F(MessengerTest, tracks_progressive_http_message_boundary_and_size) {
    brpc::GlobalInitializeOrDie();
    struct HandlerState {
        mutable bthread::CountdownEvent pending{0};
        mutable butil::atomic<int> calls{0};
    } state;
    auto parse = [](butil::IOBuf* buf, brpc::Socket* socket, bool eof, const void* arg) {
        // ParseHttpMessage expects a null server argument for responses.
        auto result = brpc::policy::ParseHttpMessage(buf, socket, eof, nullptr);
        if (result.message() != nullptr) {
            static_cast<const HandlerState*>(arg)->pending.add_count();
        }
        return result;
    };
    auto process = [](brpc::InputMessageBase* msg) {
        const auto* state = static_cast<const HandlerState*>(msg->arg());
        ++state->calls;
        msg->Destroy();
        state->pending.signal();
    };
    brpc::InputMessenger messenger(1);
    ASSERT_EQ(0, messenger.AddNonProtocolHandler({parse, process, nullptr, &state, "http"}));
    brpc::SocketId id;
    ASSERT_EQ(0, messenger.Create(brpc::SocketOptions(), &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
    socket->read_will_be_progressive(brpc::CONNECTION_TYPE_SHORT);
    auto& input = socket->fd_input_processor();
    // Drain queued callbacks before releasing the socket, even on assertion failure.
    BRPC_SCOPE_EXIT {
        EXPECT_EQ(0, state.pending.wait());
        EXPECT_EQ(1, state.calls.load());
    };
    brpc::InputMessageClosure last_msg;
    EXPECT_TRUE(input.AtMessageBoundary());
    EXPECT_EQ(0u, input.avg_msg_size());

    const char headers[] = "HTTP/1.1 200 OK\r\nContent-Length: 8\r\n\r\n";
    input.read_buf().append(headers, sizeof(headers) - 1);
    ASSERT_EQ(0, input.ProcessNewMessage(sizeof(headers) - 1, false, 0, 0, &last_msg));
    EXPECT_TRUE(input.read_buf().empty());
    EXPECT_FALSE(input.AtMessageBoundary());
    EXPECT_EQ(sizeof(headers) - 1, input.avg_msg_size());

    input.read_buf().append("abcd", 4);
    ASSERT_EQ(0, input.ProcessNewMessage(4, false, 0, 0, &last_msg));
    EXPECT_TRUE(input.read_buf().empty());
    EXPECT_FALSE(input.AtMessageBoundary());
    EXPECT_EQ(sizeof(headers) - 1, input.avg_msg_size());

    input.read_buf().append("efgh", 4);
    ASSERT_EQ(0, input.ProcessNewMessage(4, false, 0, 0, &last_msg));
    EXPECT_TRUE(input.AtMessageBoundary());
    // The second sample includes both body fragments and excludes the header.
    EXPECT_EQ((9 * (sizeof(headers) - 1) + 8) / 10, input.avg_msg_size());

    socket->UpdateStatsEverySecond(butil::cpuwide_time_ms());
    brpc::SocketStat stat;
    socket->GetStat(&stat);
    EXPECT_EQ(2u, stat.in_num_messages_s);
    EXPECT_EQ(sizeof(headers) - 1 + 8, stat.in_size_s);
}

#if BRPC_WITH_FLATBUFFERS
TEST_F(MessengerTest, shared_client_selects_fragmented_responses_by_magic) {
    brpc::GlobalInitializeOrDie();
    auto messenger = brpc::get_client_side_messenger();
    brpc::SocketOptions options;
    options.user = messenger;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
    BRPC_SCOPE_EXIT { socket->SetFailed(); };
    auto& input = socket->fd_input_processor();
    size_t index = 0;
    auto cut = [&] { return input.CutInputMessage(messenger, false, &index); };

    // Another request can rewrite the hint before either piece arrives.
    for (auto incoming : {brpc::PROTOCOL_FLATBUFFERS_RPC, brpc::PROTOCOL_BAIDU_STD}) {
        auto hint = incoming == brpc::PROTOCOL_BAIDU_STD ? brpc::PROTOCOL_FLATBUFFERS_RPC
                                                        : brpc::PROTOCOL_BAIDU_STD;
        char header[12]{};
        memcpy(header, incoming == brpc::PROTOCOL_BAIDU_STD ? "PRPC" : "FRPC", 4);
        socket->set_preferred_index(hint);
        input.read_buf().append(header, 1);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, cut().error());
        EXPECT_EQ(static_cast<size_t>(incoming), index);
        socket->set_preferred_index(brpc::PROTOCOL_STREAMING_RPC);
        input.read_buf().append(header + 1, sizeof(header) - 1);
        auto result = cut();
        brpc::DestroyingPtr<brpc::InputMessageBase> message(result.message());
        ASSERT_TRUE(result.is_ok());
        EXPECT_NE(nullptr, message.get());
        EXPECT_EQ(static_cast<size_t>(incoming), index);
        EXPECT_TRUE(input.read_buf().empty());
    }

    socket->set_preferred_index(brpc::PROTOCOL_FLATBUFFERS_RPC);
    input.read_buf().append("ST", 2);
    EXPECT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, cut().error());
    EXPECT_EQ(static_cast<size_t>(brpc::PROTOCOL_STREAMING_RPC), index);
    input.read_buf().append("OP", 2);
    EXPECT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, cut().error());
    input.read_buf().clear();
    input.read_buf().append("HULU", 4);
    EXPECT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, cut().error());
}
#endif

#define USE_UNIX_DOMAIN_SOCKET 1

const size_t NEPOLL = 1;
const size_t NCLIENT = 6;
const size_t NMESSAGE = 1024;
const size_t MESSAGE_SIZE = 32;

inline uint32_t fmix32 ( uint32_t h ) {
    h ^= h >> 16;
    h *= 0x85ebca6b;
    h ^= h >> 13;
    h *= 0xc2b2ae35;
    h ^= h >> 16;
    return h;
}

volatile bool client_stop = false;

struct BAIDU_CACHELINE_ALIGNMENT ClientMeta {
    size_t times;
    size_t bytes;
};

butil::atomic<size_t> client_index(0);

void* client_thread(void* arg) {
    ClientMeta* m = (ClientMeta*)arg;
    size_t offset = 0;
    m->times = 0;
    m->bytes = 0;
    const size_t buf_cap = NMESSAGE * MESSAGE_SIZE;
    char* buf = (char*)malloc(buf_cap);
    for (size_t i = 0; i < NMESSAGE; ++i) {
        memcpy(buf + i * MESSAGE_SIZE, "HULU", 4);
        // HULU use host byte order directly...
        *(uint32_t*)(buf + i * MESSAGE_SIZE + 4) = MESSAGE_SIZE - 12;
        *(uint32_t*)(buf + i * MESSAGE_SIZE + 8) = 4;
    }
#ifdef USE_UNIX_DOMAIN_SOCKET
    const size_t id = client_index.fetch_add(1);
    char socket_name[64];
    snprintf(socket_name, sizeof(socket_name), "input_messenger.socket%lu",
             (id % NEPOLL));
    butil::fd_guard fd(butil::unix_socket_connect(socket_name));
    if (fd < 0) {
        PLOG(FATAL) << "Fail to connect to " << socket_name;
        return nullptr;
    }
#else
    butil::EndPoint point(butil::IP_ANY, 7878);
    butil::fd_guard fd(butil::tcp_connect(point, nullptr));
    if (fd < 0) {
        PLOG(FATAL) << "Fail to connect to " << point;
        return nullptr;
    }
#endif

    while (!client_stop) {
        ssize_t n;
        if (offset == 0) {
            n = write(fd, buf, buf_cap);
        } else {
            iovec v[2];
            v[0].iov_base = buf + offset;
            v[0].iov_len = buf_cap - offset;
            v[1].iov_base = buf;
            v[1].iov_len = offset;
            n = writev(fd, v, 2);
        }
        if (n < 0) {
            if (errno != EINTR) {
                PLOG(FATAL) << "Fail to write fd=" << fd;
                return nullptr;
            }
        } else {
            ++m->times;
            m->bytes += n;
            offset += n;
            if (offset >= buf_cap) {
                offset -= buf_cap;
            }
        }
    }
    free(buf);
    return nullptr;
}

TEST_F(MessengerTest, probes_rdma_before_http_on_new_connections) {
    brpc::GlobalInitializeOrDie();
    brpc::InputMessenger messenger;
    for (brpc::ProtocolType type : {brpc::PROTOCOL_HTTP,
                                    brpc::PROTOCOL_RDMA_HANDSHAKE}) {
        const brpc::Protocol* protocol = brpc::FindProtocol(type);
        ASSERT_NE(nullptr, protocol);
        ASSERT_EQ(0, messenger.AddHandler({protocol->parse, protocol->process_request,
                                           nullptr, nullptr, protocol->name}));
    }
    brpc::SocketId id;
    ASSERT_EQ(0, messenger.Create(brpc::SocketOptions(), &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
    brpc::InputMessengerProcessor& input = socket->fd_input_processor();
    brpc::InputMessageClosure last_msg;

    // "R" can start an RDMA hello or the HTTP method REPORT.
    input.read_buf().append("R", 1);
    ASSERT_EQ(0, input.ProcessNewMessage(1, false, 0, 0, &last_msg));
    EXPECT_EQ(brpc::PROTOCOL_RDMA_HANDSHAKE, socket->preferred_index());

    // Once the prefix rules out RDMA, HTTP can continue parsing.
    input.read_buf().append("EPORT /", 7);
    ASSERT_EQ(0, input.ProcessNewMessage(7, false, 0, 0, &last_msg));
    EXPECT_EQ(brpc::PROTOCOL_HTTP, socket->preferred_index());
}

TEST_F(MessengerTest, dispatch_tasks) {
    client_stop = false;
    
    brpc::Acceptor messenger[NEPOLL];
    pthread_t cth[NCLIENT];
    ClientMeta* cm[NCLIENT];

    const brpc::InputMessageHandler pairs[] = {
        { brpc::policy::ParseHuluMessage, 
          EmptyProcessHuluRequest, nullptr, nullptr, "dummy_hulu" }
    };

    for (size_t i = 0; i < NEPOLL; ++i) {        
#ifdef USE_UNIX_DOMAIN_SOCKET
        char buf[64];
        snprintf(buf, sizeof(buf), "input_messenger.socket%lu", i);
        int listening_fd = butil::unix_socket_listen(buf);
#else
        int listening_fd = tcp_listen(butil::EndPoint(butil::IP_ANY, 7878));
#endif
        ASSERT_TRUE(listening_fd > 0);
        butil::make_non_blocking(listening_fd);
        ASSERT_EQ(0, messenger[i].AddHandler(pairs[0]));
        ASSERT_EQ(0, messenger[i].StartAccept(listening_fd, -1, nullptr, false));
    }
    
    for (size_t i = 0; i < NCLIENT; ++i) {
        cm[i] = new ClientMeta;
        cm[i]->times = 0;
        cm[i]->bytes = 0;
        ASSERT_EQ(0, pthread_create(&cth[i], nullptr, client_thread, cm[i]));
    }

    sleep(1);


    LOG(INFO) << "Begin to profile... (5 seconds)";
    ProfilerStart("input_messenger.prof");

    size_t start_client_bytes = 0;
    for (size_t i = 0; i < NCLIENT; ++i) {
        start_client_bytes += cm[i]->bytes;
    }
    butil::Timer tm;
    tm.start();
    
    sleep(5);
    
    tm.stop();
    ProfilerStop();
    LOG(INFO) << "End profiling";

    client_stop = true;

    size_t client_bytes = 0;
    for (size_t i = 0; i < NCLIENT; ++i) {
        client_bytes += cm[i]->bytes;
    }
    LOG(INFO) << "client_tp=" << (client_bytes - start_client_bytes) / (double)tm.u_elapsed()
              << "MB/s client_msg="
              << (client_bytes - start_client_bytes) * 1000000L / (MESSAGE_SIZE * tm.u_elapsed())
              << "/s";

    for (size_t i = 0; i < NCLIENT; ++i) {
        pthread_join(cth[i], nullptr);
        printf("joined client %lu\n", i);
    }
    for (size_t i = 0; i < NEPOLL; ++i) {
        messenger[i].StopAccept(0);
    }
    sleep(1);
    for (size_t i = 0; i < NCLIENT; ++i) {
        delete cm[i];
    }
    LOG(WARNING) << "begin to exit!!!!";
}
