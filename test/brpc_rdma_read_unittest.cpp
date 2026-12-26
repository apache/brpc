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

#include <sys/socket.h>
#include "brpc/authenticator.h"
#include "brpc/channel.h"
#include "brpc/checksum.h"
#include "brpc/closure_guard.h"
#include "brpc/global.h"
#include "brpc/input_messenger.h"
#include "brpc/policy/baidu_rpc_meta.pb.h"
#include "brpc/policy/baidu_rpc_protocol.h"
#if BRPC_WITH_FLATBUFFERS
#include "brpc/policy/flatbuffers_rpc_meta_generated.h"
#endif
#include "brpc/policy/streaming_rpc_protocol.h"
#include "brpc/server.h"
#include "brpc/stream.h"
#include "butil/fd_guard.h"
#include <echo.pb.h>

DEFINE_bool(rdma_test_enable, false, "Enable tests requiring RDMA hardware.");

namespace brpc {
DECLARE_bool(usercode_in_coroutine);
DECLARE_bool(usercode_in_pthread);

namespace rdma {
DECLARE_bool(rdma_connect_srq);
DECLARE_bool(rdma_use_polling);
extern butil::atomic<bool> g_rdma_available;
extern int (*IbvDeregMr)(ibv_mr*);

namespace {

class RdmaReadDeliveryTest : public ::testing::Test {
protected:
    void SetUp() override {
        GlobalInitializeOrDie();
        ASSERT_EQ(0, messenger.AddNonProtocolHandler(handler));
        Open(&messenger);
    }

    void Open(InputMessenger* user, int fd = -1) {
        if (socket != nullptr) {
            socket->set_user(nullptr);
            socket->SetFailed();
        }
        SocketOptions options;
        options.fd = fd;
        options.socket_mode = SOCKET_MODE_RDMA;
        options.user = user;
        SocketId id;
        ASSERT_EQ(0, Socket::Create(options, &id));
        ASSERT_EQ(0, Socket::Address(id, &socket));
        transport = static_cast<RdmaTransport*>(socket->_transport.get());
    }

    void TearDown() override {
        if (socket != nullptr) {
            socket->set_user(nullptr);
            socket->SetFailed();
        }
    }

    int Deliver(ReadInputBatch* batch, InputMessageClosure* last) {
        return transport->ProcessRdmaMessages(
            transport->GetRdmaEp()->_input_processor, 100, 0, batch, last);
    }

    static ReadReceiveHandle MintSlotHandle(std::shared_ptr<ReceiveSlot>* out_slot) {
        *out_slot = ReceiveSlot::Create();
        CHECK(*out_slot != nullptr);
        return ReadReceiveHandle(*out_slot);
    }

    static void FinishSlot(std::shared_ptr<ReceiveSlot>* slot_holder,
                           const char* data, bool ok) {
        std::shared_ptr<ReceiveSlot> slot = std::move(*slot_holder);
        if (ok && data != nullptr) {
            slot->target.append(data);
        }
        slot->Signal(ok ? ReceiveSlot::SLOT_READY : ReceiveSlot::SLOT_FAILED);
    }

    static bool WaitForConsumer(const std::shared_ptr<ReceiveSlot>& slot) {
        return WaitUntil([&] {
            return slot->status_butex->load(butil::memory_order_acquire) ==
                   ReceiveSlot::SLOT_WAITING;
        });
    }

    void CheckRejectedRead(const Authenticator* auth, InputMessageHandler::Verify verify,
                           int expected_error) {
        Server server;
        server._options.auth = auth;
        InputMessenger requests;
        ASSERT_EQ(0, requests.AddHandler({policy::ParseRpcMessage, policy::ProcessRpcRequest,
                                          verify, &server, "baidu_std"}));
        // Give VerifyRpcRequest a connected socket for its authentication error reply.
        int fds[2];
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        butil::fd_guard peer(fds[0]);
        ASSERT_NO_FATAL_FAILURE(Open(&requests, fds[1]));
        BRPC_SCOPE_EXIT { socket->set_user(nullptr); };

        policy::RpcMeta meta;
        meta.set_correlation_id(1);
        meta.mutable_request()->set_service_name(test::EchoService::descriptor()->full_name());
        meta.mutable_request()->set_method_name("Echo");
        meta.set_attachment_size(1);
        const std::string serialized = meta.SerializeAsString();
        const uint32_t meta_size = serialized.size();
        ReadInputBatch batch;
        batch.parts.emplace_back();
        ReadInputPart& part = batch.parts.back();
        part.bulk_size = 1;
        part.rpc_header = {PROTOCOL_BAIDU_STD, meta_size + 1, meta_size};
        part.data = MakeRpcHeader("PRPC", meta_size + 1, meta_size);
        part.data.append(serialized);
        batch.new_bytes = part.data.size() + part.bulk_size;
        std::shared_ptr<ReceiveSlot> slot;
        part.handle = MintSlotHandle(&slot);

        InputMessageClosure last;
        EXPECT_EQ(-1, Deliver(&batch, &last));
        EXPECT_TRUE(socket->Failed());
        EXPECT_EQ(expected_error, socket->non_zero_error_code());
        EXPECT_EQ(ReceiveSlot::SLOT_PENDING,
                  slot->status_butex->load(butil::memory_order_acquire));
        FinishSlot(&slot, nullptr, false);
    }

    // The handler may still run after a failed assertion tears down the fixture.
    static butil::atomic<unsigned> delivered;
    static void RecordMessage(InputMessageBase* msg) {
        DestroyingPtr<policy::RpcMessage> rpc(static_cast<policy::RpcMessage*>(msg));
        if (rpc->payload.equals("A")) {
            delivered.fetch_or(1, butil::memory_order_release);
        } else if (rpc->payload.equals("B")) {
            delivered.fetch_or(2, butil::memory_order_release);
        } else {
            ADD_FAILURE() << "Unexpected payload: " << rpc->payload;
        }
    }
    InputMessageHandler handler{
        policy::ParseRpcMessage, RecordMessage, nullptr, nullptr, "baidu_std"};
    GFLAGS_NAMESPACE::FlagSaver flags;
    InputMessenger messenger;
    SocketUniquePtr socket;
    RdmaTransport* transport{nullptr};
};

butil::atomic<unsigned> RdmaReadDeliveryTest::delivered{0};

TEST_F(RdmaReadDeliveryTest, unauthenticated_request_rejected_before_read_completes) {
    class RequireCredential : public Authenticator {
    public:
        int GenerateCredential(std::string* out) const override {
            *out = "credential";
            return 0;
        }
        int VerifyCredential(const std::string& value, const butil::EndPoint&,
                             AuthContext*) const override {
            checked = true;
            EXPECT_TRUE(value.empty());
            return value == "credential" ? 0 : ERPCAUTH;
        }
        mutable bool checked{false};
    } auth;
    CheckRejectedRead(&auth, policy::VerifyRpcRequest, ERPCAUTH);
    EXPECT_TRUE(auth.checked);
}

TEST_F(RdmaReadDeliveryTest, read_rejects_custom_verifier) {
    CheckRejectedRead(nullptr, [](const InputMessageBase*) {
        ADD_FAILURE() << "Custom verifier saw a partial READ payload";
        return false;
    }, EPROTONOSUPPORT);
}

TEST_F(RdmaReadDeliveryTest, interleaved_send_and_read_boundaries) {
    FLAGS_rdma_use_polling = false;
    delivered.store(0, butil::memory_order_relaxed);
    // RdmaTransport::Init() must not lock or scan InputMessenger until a READ arrives.
    EXPECT_FALSE(transport->_read_handlers_resolved);
    std::shared_ptr<ReceiveSlot> slot;
    ReadReceiveHandle handle = MintSlotHandle(&slot);

    // [SEND A][READ B][SEND C]: A and C parse in wire order while B awaits attachment.
    ReadInputBatch batch;
    batch.parts.resize(3);
    batch.parts[0].data = MakeRpcHeader("PRPC", 1, 0);
    batch.parts[0].data.append("A");

    batch.parts[1].handle = std::move(handle);
    batch.parts[1].rpc_header = {PROTOCOL_BAIDU_STD, 1, 0};
    batch.parts[1].bulk_size = 1;
    batch.parts[1].data = MakeRpcHeader("PRPC", 1, 0);

    batch.parts[2].data = MakeRpcHeader("PRPC", 1, 0);
    batch.parts[2].data.append("C");
    batch.new_bytes = 38;

    InputMessageClosure last;
    BRPC_SCOPE_EXIT {
        if (slot) {
            FinishSlot(&slot, nullptr, false);
        }
    };
    ASSERT_EQ(0, Deliver(&batch, &last));
    EXPECT_TRUE(transport->_read_handlers_resolved);
    DestroyingPtr<policy::RpcMessage> last_msg(
        static_cast<policy::RpcMessage*>(last.release()));
    ASSERT_NE(nullptr, last_msg.get());
    EXPECT_TRUE(last_msg->payload.equals("C"));
    ASSERT_TRUE(WaitForConsumer(slot));
    EXPECT_TRUE(WaitUntil([] { return delivered.load(butil::memory_order_acquire) == 1; }));
    FinishSlot(&slot, "B", true);
    EXPECT_TRUE(WaitUntil([] { return delivered.load(butil::memory_order_acquire) == 3; }));
}

TEST_F(RdmaReadDeliveryTest, read_requires_complete_preceding_send) {
    // A READ arriving inside an incomplete SEND message fails the socket with EPROTO.
    InputMessageClosure last;
    ReadInputBatch partial;
    partial.parts.emplace_back();
    partial.parts.back().data.append("PR");
    partial.requires_message_boundary_at_end = true;
    EXPECT_EQ(-1, Deliver(&partial, &last));
    EXPECT_EQ(EPROTO, socket->non_zero_error_code());
}

TEST_F(RdmaReadDeliveryTest, client_interleaves_stream_frames_and_read_responses) {
    ASSERT_NO_FATAL_FAILURE(Open(get_client_side_messenger()));
    ASSERT_TRUE(socket->CreatedByConnect());
    socket->set_preferred_index(PROTOCOL_BAIDU_STD);
    InputMessageClosure last;
    auto deliver_stream = [&] {
        // A reset for a closed stream is consumed without sending a reply.
        StreamFrameMeta meta;
        meta.set_stream_id(INVALID_STREAM_ID);
        meta.set_frame_type(FRAME_TYPE_RST);
        ReadInputBatch batch;
        batch.parts.emplace_back();
        policy::PackStreamMessage(&batch.parts.back().data, meta, nullptr);
        batch.new_bytes = batch.parts.back().data.size();
        ASSERT_EQ(0, Deliver(&batch, &last));
        ASSERT_EQ(PROTOCOL_STREAMING_RPC, socket->preferred_index());
    };
    auto deliver_read = [&](const char (&magic)[5], ProtocolType protocol,
                            const butil::IOBuf& meta) {
        ReadInputBatch batch;
        batch.parts.emplace_back();
        ReadInputPart& part = batch.parts.back();
        const uint32_t meta_size = meta.size();
        part.bulk_size = 1;
        part.rpc_header = {protocol, meta_size + 1, meta_size};
        part.data = MakeRpcHeader(magic, meta_size + 1, meta_size);
        part.data.append(meta);
        batch.new_bytes = part.data.size() + part.bulk_size;
        std::shared_ptr<ReceiveSlot> slot;
        part.handle = MintSlotHandle(&slot);
        std::weak_ptr<ReceiveSlot> pending = slot;
        FinishSlot(&slot, "x", true);
        ASSERT_EQ(0, Deliver(&batch, &last));
        ASSERT_EQ(protocol, socket->preferred_index());
        ASSERT_TRUE(WaitUntil([&] { return pending.expired(); }));
        ASSERT_FALSE(socket->Failed());
    };

    // A stale correlation id lets the response handler discard the completed
    // message without requiring an outstanding RPC.
    policy::RpcMeta meta;
    meta.set_correlation_id(0);
    meta.mutable_response()->set_error_code(0);
    meta.set_attachment_size(1);
    butil::IOBuf prpc;
    prpc.append(meta.SerializeAsString());
    ASSERT_NO_FATAL_FAILURE(deliver_stream());
    ASSERT_NO_FATAL_FAILURE(deliver_read("PRPC", PROTOCOL_BAIDU_STD, prpc));
    ASSERT_NO_FATAL_FAILURE(deliver_stream());
#if BRPC_WITH_FLATBUFFERS
    ::flatbuffers::FlatBufferBuilder fbb;
    fbb.Finish(policy::frpc::CreateResponseMeta(fbb, 0, 0, 1, 0));
    butil::IOBuf frpc;
    frpc.append(fbb.GetBufferPointer(), fbb.GetSize());
    ASSERT_NO_FATAL_FAILURE(deliver_read("FRPC", PROTOCOL_FLATBUFFERS_RPC, frpc));
#endif
}

TEST_F(RdmaReadDeliveryTest, request_checksum_waits_for_read_completion) {
    class ChecksumEcho : public test::EchoService {
    public:
        butil::atomic<int> served{0};
        void Echo(google::protobuf::RpcController* c, const test::EchoRequest* req,
                  test::EchoResponse*, google::protobuf::Closure* done) override {
            ClosureGuard guard(done);
            auto cntl = static_cast<Controller*>(c);
            EXPECT_EQ("hello", req->message());
            EXPECT_TRUE(cntl->request_attachment().equals("dma-payload"));
            ++served;
            cntl->CloseConnection("done");
        }
    } service;

    Server server;
    ASSERT_EQ(0, server.AddService(&service, SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    BRPC_SCOPE_EXIT {
        server.Stop(0);
        server.Join();
    };

    test::EchoRequest req;
    req.set_message("hello");
    std::string body_str = req.SerializeAsString();
    butil::IOBuf body_buf, att_buf;
    body_buf.append(body_str);
    att_buf.append("dma-payload");
    Controller csum_cntl;
    ComputeDataChecksum({&body_buf, &csum_cntl, &att_buf}, CHECKSUM_TYPE_CRC32C);

    policy::RpcMeta meta;
    meta.set_correlation_id(1);
    meta.mutable_request()->set_service_name(test::EchoService::descriptor()->full_name());
    meta.mutable_request()->set_method_name("Echo");
    meta.set_attachment_size(att_buf.size());
    meta.set_checksum_type(CHECKSUM_TYPE_CRC32C);
    meta.set_checksum_with_attachment(true);
    meta.set_checksum_value(csum_cntl._checksum_value);

    std::shared_ptr<ReceiveSlot> slot;
    policy::RpcMessage* msg = policy::RpcMessage::Get();
    msg->meta.append(meta.SerializeAsString());
    msg->payload.append(body_str);
    msg->read_bulk_size = att_buf.size();
    msg->read_handle = MintSlotHandle(&slot);
    msg->_arg = &server;
    msg->_received_us = butil::cpuwide_time_us();
    socket->ReAddress(&msg->_socket);
    socket->PostponeEOF();

    std::future<void> worker = std::async(std::launch::async, [msg] {
        policy::ProcessRpcRequest(msg);
    });
    const bool waiting = WaitForConsumer(slot);
    EXPECT_TRUE(waiting);
    if (waiting) {
        EXPECT_EQ(socket.get(), msg->socket());
    }
    EXPECT_EQ(0, service.served.load());
    FinishSlot(&slot, "dma-payload", true);
    worker.get();
    EXPECT_EQ(1, service.served.load());
}

TEST_F(RdmaReadDeliveryTest, empty_handle_is_ready_after_socket_failure) {
    DestroyingPtr<policy::RpcMessage> plain(policy::RpcMessage::Get());
    socket->SetFailed();
    EXPECT_TRUE(plain->WaitForRead(socket.get()));
}

TEST_F(RdmaReadDeliveryTest, response_timeout_does_not_wait_for_read_completion) {
    ASSERT_NO_FATAL_FAILURE(Open(get_client_side_messenger()));
    EXPECT_FALSE(transport->_read_handlers_resolved);
    transport->EnsureReadHandlersResolved();
    EXPECT_TRUE(transport->_read_handlers_resolved);
    EXPECT_EQ(PROTOCOL_BAIDU_STD, transport->_prpc_read_handler.index);
    EXPECT_TRUE(transport->_prpc_read_handler.handles_deferred_read);
    Controller cntl;
    test::EchoResponse resp;
    cntl._response = &resp;
    cntl.set_max_retry(0);
    CallId cid = cntl.call_id();
    ASSERT_EQ(0, bthread_id_lock_and_reset_range(cid, nullptr, 2));
    cntl.set_used_by_rpc();
    socket->ReAddress(&cntl._current_call.sending_sock);
    ASSERT_EQ(0, bthread_id_unlock(cid));

    policy::RpcMeta resp_meta;
    resp_meta.set_correlation_id(cntl.current_id().value);
    resp_meta.mutable_response()->set_error_code(0);
    resp_meta.set_attachment_size(4);

    std::shared_ptr<ReceiveSlot> slot;
    policy::RpcMessage* resp_msg = policy::RpcMessage::Get();
    resp_msg->meta.append(resp_meta.SerializeAsString());
    resp_msg->read_bulk_size = 4;
    resp_msg->read_handle = MintSlotHandle(&slot);
    socket->ReAddress(&resp_msg->_socket);
    socket->PostponeEOF();

    std::future<void> resp_worker = std::async(std::launch::async, [resp_msg] {
        policy::ProcessRpcResponse(resp_msg);
    });
    EXPECT_TRUE(WaitForConsumer(slot));
    EXPECT_EQ(0, bthread_id_error(cid, ERPCTIMEDOUT));
    Join(cid);
    EXPECT_EQ(ERPCTIMEDOUT, cntl.ErrorCode());
    FinishSlot(&slot, "late", true);
    resp_worker.get();
}

constexpr size_t READ_PAYLOAD_SIZE = 128 * 1024;

class RdmaOneSidedTest : public ::testing::Test {
protected:
    class EchoImpl : public test::EchoService {
    public:
        void Echo(google::protobuf::RpcController* c, const test::EchoRequest* req,
                  test::EchoResponse* res, google::protobuf::Closure* done) override {
            ClosureGuard guard(done);
            auto cntl = static_cast<Controller*>(c);
            if (cntl->has_remote_stream()) {
                StreamId stream;
                ASSERT_EQ(0, StreamAccept(&stream, *cntl, nullptr));
            }
            res->set_receiving_socket_id(cntl->_current_call.sending_sock->id());
            res->set_message(req->message());
            cntl->response_attachment().swap(cntl->request_attachment());
        }
    };

    void SetUp() override {
        if (!FLAGS_rdma_test_enable) {
            GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
        }
        FLAGS_rdma_read_min_size = 64 * 1024;
    }

    // Only ReadSession::Admit allocates a READ target. An ordinary SEND echo
    // cannot increment either counter, even when the QP supports READ.
    struct ObservedAllocator : ReadTargetAllocator {
        explicit ObservedAllocator(std::shared_ptr<ReadTargetAllocator> inner)
            : delegate(std::move(inner)) {}

        ReadTargetFuture Allocate(size_t size, uint64_t affinity) override {
            bytes.fetch_add(size, butil::memory_order_relaxed);
            return delegate->Allocate(size, affinity);
        }

        std::shared_ptr<ReadTargetAllocator> delegate;
        butil::atomic<size_t> bytes{0};
    };

    static void ObserveReads(Socket* socket, std::shared_ptr<ObservedAllocator>* observer) {
        auto* transport = dynamic_cast<RdmaTransport*>(socket->_transport.get());
        ASSERT_NE(nullptr, transport);
        ASSERT_EQ(RdmaTransport::RDMA_ON, transport->_rdma_state);
        auto rq = std::dynamic_pointer_cast<RqConnection>(transport->GetRdmaEp()->_connection);
        ASSERT_NE(nullptr, rq);
        ASSERT_NE(nullptr, rq->_read_session);
        ASSERT_NE(nullptr, rq->_read_session->allocator());
        *observer = std::make_shared<ObservedAllocator>(rq->_read_session->_allocator);
        rq->_read_session->SetAllocatorForTesting(*observer);
    }

    void Start(SocketMode mode, Server* server, Channel* channel) {
        ServerOptions server_opts;
        server_opts.socket_mode = mode;
        ASSERT_EQ(0, server->AddService(&service, SERVER_DOESNT_OWN_SERVICE));
        ASSERT_EQ(0, server->Start(0, &server_opts));

        ChannelOptions options;
        options.socket_mode = SOCKET_MODE_RDMA;
        options.connection_type = CONNECTION_TYPE_SINGLE;
        options.timeout_ms = 5000;
        options.max_retry = 0;
        ASSERT_EQ(0, channel->Init("127.0.0.1", server->listen_address().port, &options));
    }

    void RoundTrip(SocketMode server_mode);

    GFLAGS_NAMESPACE::FlagSaver flags;
    EchoImpl service;
};

void RdmaOneSidedTest::RoundTrip(SocketMode server_mode) {
    FLAGS_usercode_in_coroutine = false;
    FLAGS_usercode_in_pthread = true;
    Server server;
    Channel channel;
    ASSERT_NO_FATAL_FAILURE(Start(server_mode, &server, &channel));

    // Stream setup returns an ordinary STRM frame. Keep the stream open
    // during the registered attachment round trip on the same socket.
    test::EchoService_Stub stub(&channel);
    Controller stream_cntl;
    StreamId stream;
    ASSERT_EQ(0, StreamCreate(&stream, stream_cntl, nullptr));
    ScopedStream stream_guard(stream);
    test::EchoRequest req;
    test::EchoResponse stream_res;
    req.set_message("stream");
    stub.Echo(&stream_cntl, &req, &stream_res, nullptr);
    ASSERT_FALSE(stream_cntl.Failed()) << stream_cntl.ErrorText();
    ASSERT_EQ("stream", stream_res.message());

    // Install observers after the stream handshake, before publishing either attachment.
    SocketUniquePtr client_socket;
    ASSERT_EQ(0, Socket::Address(channel._server_id, &client_socket));
    auto* client = dynamic_cast<RdmaTransport*>(client_socket->_transport.get());
    ASSERT_NE(nullptr, client);
    std::shared_ptr<ObservedAllocator> request;
    std::shared_ptr<ObservedAllocator> response;
    if (server_mode == SOCKET_MODE_RDMA) {
        SocketUniquePtr server_socket;
        ASSERT_EQ(0, Socket::Address(stream_res.receiving_socket_id(), &server_socket));
        ASSERT_NO_FATAL_FAILURE(ObserveReads(server_socket.get(), &request));
        ASSERT_NO_FATAL_FAILURE(ObserveReads(client_socket.get(), &response));
    } else {
        ASSERT_EQ(RdmaTransport::RDMA_OFF, client->_rdma_state);
    }

    butil::IOBufAppender appender = MakeReadSourceAppender(READ_PAYLOAD_SIZE);
    std::string expected(READ_PAYLOAD_SIZE, 'r');
    ASSERT_EQ(0, appender.append(expected));

    Controller cntl;
    appender.move_to(cntl.request_attachment());
    test::EchoResponse res;
    req.set_message("one-sided");
    stub.Echo(&cntl, &req, &res, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    EXPECT_EQ(stream_res.receiving_socket_id(), res.receiving_socket_id());
    EXPECT_EQ("one-sided", res.message());
    EXPECT_TRUE(cntl.response_attachment().equals(expected));
    if (server_mode == SOCKET_MODE_RDMA) {
        EXPECT_EQ(READ_PAYLOAD_SIZE, request->bytes.load(butil::memory_order_relaxed));
        EXPECT_EQ(READ_PAYLOAD_SIZE, response->bytes.load(butil::memory_order_relaxed));
    } else {
        EXPECT_EQ(RdmaTransport::RDMA_OFF, client->_rdma_state);
    }
}

TEST_F(RdmaOneSidedTest, registered_bidirectional_round_trip) {
    if (FLAGS_rdma_connect_srq || !RqConnection::CanNegotiateRead()) {
        GTEST_SKIP() << "Requires private RQ with one-sided READ";
    }
    RoundTrip(SOCKET_MODE_RDMA);
}

TEST_F(RdmaOneSidedTest, registered_attachment_falls_back_to_tcp) {
    RoundTrip(SOCKET_MODE_TCP);
}

TEST_F(RdmaOneSidedTest, registered_pool_read_access) {
    butil::IOBuf pool_backing;
    {
        // Allocate directly via block_size so the block is guaranteed to come
        // from the RDMA block_pool rather than any pre-RDMA TLS cache entry.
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
    if (RqConnection::CanNegotiateRead()) {
        ASSERT_TRUE(GetPoolRKey(piece.data(), piece.size(), &pool_rkey));
        uint32_t pool_lkey = 0;
        ASSERT_TRUE(GetPoolLKey(piece.data(), piece.size(), &pool_lkey));
        ASSERT_NO_FATAL_FAILURE(CheckPoolReadAccess(pool_backing, pool_lkey, pool_rkey));
    } else {
        EXPECT_FALSE(GetPoolRKey(piece.data(), piece.size(), &pool_rkey));
        butil::StringPiece queried;
        uint32_t queried_rkey = 0;
        EXPECT_FALSE(GetBackingBlockRKey(pool_backing, 0, &queried, &queried_rkey));
    }
}

TEST_F(RdmaOneSidedTest, release_memory_after_rdma_shutdown) {
    // ReleaseRegisteredMemory() must deregister and invoke free_memory
    // synchronously on the calling thread once RDMA is unavailable even when
    // GlobalRelease() retained g_user_mrs for outstanding registrations.
    void* buf = malloc(4096);
    ASSERT_NE(nullptr, buf);
    MemoryRegistration keys{};
    ASSERT_EQ(0, RegisterMemoryForRdma(buf, 4096, RdmaAccess::LOCAL_ONLY, &keys));
    const bthread_t caller_bt = bthread_self();
    const pthread_t caller_pt = pthread_self();
    bool freed_synchronously = false;
    g_rdma_available.store(false, butil::memory_order_release);
    BRPC_SCOPE_EXIT { g_rdma_available.store(true, butil::memory_order_release); };
    ReleaseRegisteredMemory(buf, [&](void* ptr) {
        freed_synchronously = (bthread_self() == caller_bt) &&
                              (caller_bt != 0 || pthread_equal(pthread_self(), caller_pt));
        free(ptr);
    });
    EXPECT_TRUE(freed_synchronously);
    EXPECT_EQ(0u, GetLKey(buf));
}

TEST_F(RdmaOneSidedTest, retry_transient_deregistration_failure) {
    // TryDeregisterMemoryForRdma() must restore the MR entry on transient verbs
    // failure so a subsequent manual retry succeeds.
    void* buf = malloc(4096);
    ASSERT_NE(nullptr, buf);
    MemoryRegistration keys{};
    ASSERT_EQ(0, RegisterMemoryForRdma(buf, 4096, RdmaAccess::LOCAL_ONLY, &keys));

    static int (*s_orig_dereg)(ibv_mr*) = nullptr;
    static bool s_fail_once = false;
    s_orig_dereg = IbvDeregMr;
    s_fail_once = true;
    BRPC_SCOPE_EXIT {
        IbvDeregMr = s_orig_dereg;
        s_orig_dereg = nullptr;
        s_fail_once = false;
    };
    IbvDeregMr = [](ibv_mr* mr) -> int {
        if (s_fail_once) {
            s_fail_once = false;
            errno = EBUSY;
            return EBUSY;
        }
        return s_orig_dereg(mr);
    };

    EXPECT_EQ(EBUSY, TryDeregisterMemoryForRdma(buf));
    uint32_t active_lkey = 0;
    EXPECT_TRUE(GetUserLKey(buf, &active_lkey));
    EXPECT_EQ(keys.lkey, active_lkey);
    EXPECT_EQ(0, TryDeregisterMemoryForRdma(buf));
    EXPECT_FALSE(GetUserLKey(buf, &active_lkey));
    free(buf);
}

TEST_F(RdmaOneSidedTest, refusal_timeout_and_concurrent_send_on_hardware) {
    if (FLAGS_rdma_connect_srq || !RqConnection::CanNegotiateRead()) {
        GTEST_SKIP() << "Requires private RQ with one-sided READ";
    }
    Server server;
    Channel channel;
    ASSERT_NO_FATAL_FAILURE(Start(SOCKET_MODE_RDMA, &server, &channel));

    SocketId ordinary_socket_id = INVALID_SOCKET_ID;
    auto send_ordinary = [&](size_t bytes) {
        Controller c;
        if (bytes != 0) {
            // Force SEND independently of the segment cost and pool block size.
            auto provider = GetDefaultReadSourceBlockProvider();
            ASSERT_NE(nullptr, provider);
            MemoryBlock source;
            ASSERT_EQ(0, provider->Allocate(bytes, &source));
            std::shared_ptr<void> owner(source.data, [provider, capacity = source.size](void* p) {
                provider->Deallocate(p, capacity);
            });
            memset(source.data, 's', bytes);
            ASSERT_EQ(0, AppendRegisteredMemory(
                &c.request_attachment(), source.data, bytes, [owner](void*) {}, source.keys,
                RdmaAccess::LOCAL_ONLY));
        }
        test::EchoRequest req;
        test::EchoResponse res;
        req.set_message("ordinary");
        test::EchoService_Stub(&channel).Echo(&c, &req, &res, nullptr);
        ASSERT_FALSE(c.Failed()) << c.ErrorText();
        if (ordinary_socket_id == INVALID_SOCKET_ID) {
            ordinary_socket_id = res.receiving_socket_id();
        }
        EXPECT_EQ(ordinary_socket_id, res.receiving_socket_id());
        EXPECT_TRUE(c.response_attachment().equals(std::string(bytes, 's')));
    };
    ASSERT_NO_FATAL_FAILURE(send_ordinary(0));

    SocketUniquePtr server_sock;
    ASSERT_EQ(0, Socket::Address(ordinary_socket_id, &server_sock));
    auto rq = dynamic_cast<RqConnection*>(
        static_cast<RdmaTransport*>(server_sock->_transport.get())->GetRdmaEp()->_connection.get());
    ASSERT_NE(nullptr, rq);
    ASSERT_NE(nullptr, rq->_read_session);

    // Build a 1-arena (256 KiB) real RDMA target pool on the server session and hold all pages.
    ReadTargetPoolOptions pool_opts;
    pool_opts.arena_count = 1;
    pool_opts.max_arena_count = 1;
    pool_opts.page_size = 64 * 1024;
    pool_opts.arena_size = 256 * 1024;
    std::shared_ptr<ReadTargetAllocator> small_pool = NewBuddyReadTargetAllocator(pool_opts);
    ASSERT_NE(nullptr, small_pool);
    ReadTarget held;
    ASSERT_EQ(0, AllocateImmediate(small_pool.get(), 256 * 1024, 0, &held));
    rq->_read_session->SetAllocatorForTesting(small_pool);

    auto call_read = [&](Controller* cntl) {
        butil::IOBufAppender appender = MakeReadSourceAppender(READ_PAYLOAD_SIZE);
        EXPECT_EQ(0, appender.append(std::string(READ_PAYLOAD_SIZE, 'x')));
        appender.move_to(cntl->request_attachment());
        test::EchoRequest req;
        test::EchoResponse res;
        req.set_message("read");
        test::EchoService_Stub(&channel).Echo(cntl, &req, &res, nullptr);
        if (!cntl->Failed()) {
            EXPECT_EQ(ordinary_socket_id, res.receiving_socket_id());
            EXPECT_TRUE(cntl->response_attachment().equals(std::string(READ_PAYLOAD_SIZE, 'x')));
        }
    };

    // 1) Idle allocation timeout refuses only that RPC with EREADALLOC.
    FLAGS_rdma_read_allocation_timeout_ms = 40;
    {
        Controller cntl;
        call_read(&cntl);
        EXPECT_EQ(EREADALLOC, cntl.ErrorCode()) << cntl.ErrorText();
    }

    // 2) While a new READ waits for held pages, a large ordinary SEND completes on the same QP.
    FLAGS_rdma_read_allocation_timeout_ms = 10000;
    {
        Controller cntl;
        std::future<void> parked = std::async(std::launch::async, [&] { call_read(&cntl); });
        BRPC_SCOPE_EXIT { held.clear(); };
        ASSERT_TRUE(WaitUntil([&] {
            return rq->_read_session->active_receive_count() == 1;
        }));
        ASSERT_NO_FATAL_FAILURE(send_ordinary(512 * 1024));
        EXPECT_EQ(std::future_status::timeout, parked.wait_for(std::chrono::milliseconds(0)));
        held.clear();
        parked.get();
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    }
}

}  // namespace
}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_WITH_RDMA

int main(int argc, char** argv) {
    return brpc::rdma_test::RunRdmaReadTests(argc, argv);
}
