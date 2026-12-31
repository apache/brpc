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

#include "brpc_rdma_test_common.h"

#if BRPC_WITH_RDMA

#include "butil/containers/flat_map.h"

DEFINE_bool(rdma_test_enable, false, "Enable tests requiring RDMA hardware.");

using namespace brpc;
using namespace brpc::rdma_test;

namespace brpc {
extern SocketVarsCollector* g_vars;

namespace rdma {
DECLARE_bool(rdma_recv_zerocopy);
DECLARE_int32(rdma_zerocopy_min_size);
DECLARE_int32(rdma_cqe_poll_once);
DECLARE_bool(rdma_poller_yield);
DECLARE_bool(rdma_memory_pool_user_specified_memory);
void DestroyBlockPool();
extern decltype(&bthread_start_background) g_start_rdma_poller_for_test;
extern std::function<void()> g_before_rdma_poller_start_for_test;
extern ibv_mr* (*IbvRegMr)(ibv_pd*, void*, size_t, int);
extern int (*IbvDeregMr)(ibv_mr*);
void SetUserMrsForTest(butil::FlatMap<void*, ibv_mr*>* registrations);
int SetRdmaMaxSgeForTest(int max_sge);
extern ibv_cq* (*IbvCreateCq)(ibv_context*, int, void*, ibv_comp_channel*, int);
extern int (*IbvDestroyCq)(ibv_cq*);
extern int (*IbvModifyQp)(ibv_qp*, ibv_qp_attr*, ibv_qp_attr_mask);
extern int (*IbvDestroyQp)(ibv_qp*);
extern uint32_t InlineDataToRequest(uint32_t vendor_id, uint32_t size,
                                    bool refused);
extern ibv_qp* CreateQpWithInlineData(ibv_pd* pd, ibv_qp_init_attr* attr,
                                      uint32_t vendor_id,
                                      uint32_t* max_inline_data);
extern butil::atomic<uint32_t> g_inline_data_request;
extern bool ShouldPostInline(bool in_pool, size_t len,
                             uint32_t max_inline_data);
}  // namespace rdma
}  // namespace brpc

TEST_F(RdmaTest, stale_cq_callback_does_not_poll_new_generation) {
    // The synthetic payload below enters the IOBuf TLS cache. In hardware
    // runs it must already use registered memory, or later tests can reuse
    // an unregistered block allocated before RDMA initialization.
    if (FLAGS_rdma_test_enable) {
        rdma::GlobalRdmaInitializeOrDie();
    }
    SocketOptions main_options;
    main_options.socket_mode = SOCKET_MODE_RDMA;
    SocketId main_sid;
    ASSERT_EQ(0, Socket::Create(main_options, &main_sid));

    SocketUniquePtr main_socket;
    ASSERT_EQ(0, Socket::Address(main_sid, &main_socket));
    RdmaTransport* transport =
        RdmaTransportOf(main_socket);
    rdma::RdmaEndpoint* ep = transport->_rdma_ep;

    auto connection = std::shared_ptr<rdma::RqConnection>(
        new rdma::RqConnection(main_socket.get()));
    ep->_connection = connection;
    SocketOptions cq_options;
    SocketId stale_cq_sid;
    SocketId current_cq_sid;
    ASSERT_EQ(0, Socket::Create(cq_options, &stale_cq_sid));
    ASSERT_EQ(0, Socket::Create(cq_options, &current_cq_sid));

    SocketUniquePtr stale_cq_socket;
    SocketUniquePtr current_cq_socket;
    ASSERT_EQ(0, Socket::Address(stale_cq_sid, &stale_cq_socket));
    ASSERT_EQ(0, Socket::Address(current_cq_sid, &current_cq_socket));
    stale_cq_socket->set_user(new rdma::RqConnection::CqContext(connection));
    current_cq_socket->set_user(new rdma::RqConnection::CqContext(connection));
    connection->_cq_sid = current_cq_sid;

    // A stale CQ identity must return before touching the null verbs resource.
    rdma::RqConnection::PollCq(stale_cq_socket.get());

    // Even a matching CQ cannot deliver into a replacement connection.
    auto replacement = std::shared_ptr<rdma::RqConnection>(
        new rdma::RqConnection(main_socket.get()));
    ep->_connection = replacement;
    rdma::RqConnection::PollCq(current_cq_socket.get());
    butil::IOBuf late_data;
    late_data.append("late data");
    InputMessageClosure last_msg;
    EXPECT_EQ(-1, ep->Deliver(connection.get(), &late_data,
                             late_data.size(), &last_msg));
    EXPECT_EQ(ENOTCONN, errno);
    EXPECT_EQ("late data", late_data.to_string());
    EXPECT_TRUE(ep->_input_processor.read_buf().empty());

    // CQ ownership keeps the old connection alive until callbacks are gone.
    std::weak_ptr<rdma::RqConnection> retained = connection;
    connection->_cq_sid = INVALID_SOCKET_ID;
    connection.reset();
    EXPECT_FALSE(retained.expired());
    stale_cq_socket->SetFailed();
    current_cq_socket->SetFailed();
    stale_cq_socket.reset();
    current_cq_socket.reset();
    EXPECT_TRUE(retained.expired());
    main_socket->SetFailed();
}

TEST_F(RdmaTest, stale_private_rq_async_error_does_not_fail_revived_socket) {
    SocketOptions options;
    options.socket_mode = SOCKET_MODE_RDMA;
    SocketId sid;
    ASSERT_EQ(0, Socket::Create(options, &sid));
    SocketUniquePtr socket;
    ASSERT_EQ(0, Socket::Address(sid, &socket));
    BUTIL_SCOPE_EXIT { socket->SetFailed(); };
    auto* endpoint = RdmaTransportOf(socket.get())->GetRdmaEp();
    auto old = std::make_shared<rdma::RqConnection>(socket.get());
    ASSERT_TRUE(old->CommitHandshake());
    endpoint->_connection = old;
    std::weak_ptr<rdma::RqConnection> deferred = old;

    ASSERT_EQ(0, socket->SetFailed(ERDMA, "Simulate failure before revival"));
    endpoint->Reset();
    socket->Revive(1);
    auto current = std::make_shared<rdma::RqConnection>(socket.get());
    ASSERT_TRUE(current->CommitHandshake());
    endpoint->_connection = current;
    ASSERT_FALSE(socket->Failed());

    // Model a queued error after revival while an old CQ context still keeps
    // its connection alive. SocketId alone and weak locking both succeed.
    auto retained = deferred.lock();
    ASSERT_NE(nullptr, retained);
    retained->FailFromAsyncEvent();
    EXPECT_FALSE(socket->Failed());
    EXPECT_TRUE(endpoint->OwnsConnection(current.get()));

    current->FailFromAsyncEvent();
    EXPECT_TRUE(socket->Failed());
}

TEST_F(RdmaTest, private_rq_async_error_fails_socket) {
    SocketOptions options;
    options.socket_mode = SOCKET_MODE_RDMA;
    SocketId sid;
    ASSERT_EQ(0, Socket::Create(options, &sid));
    SocketUniquePtr socket;
    ASSERT_EQ(0, Socket::Address(sid, &socket));
    BUTIL_SCOPE_EXIT { socket->SetFailed(); };
    auto connection = std::make_shared<rdma::RqConnection>(socket.get());
    ASSERT_TRUE(connection->CommitHandshake());
    RdmaTransportOf(socket.get())->GetRdmaEp()->_connection = connection;
    rdma::RdmaResource resource;
    resource.connection = connection;
    resource.socket_id.store(sid, butil::memory_order_release);
    auto failure = resource.PrepareAsyncEvent(IBV_EVENT_CQ_ERR);
    ASSERT_TRUE(failure);

    // A fatal CQ event must fail the Socket without another event or CQE.
    failure();
    ASSERT_TRUE(WaitUntil([&] { return socket->Failed(); }));
}

TEST_F(RdmaTest, private_rq_destroy_failure_requires_reset_before_releasing_buffers) {
    if (FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Mock verbs require the software RDMA environment";
    }
    // Exercise Create's deleter with a private polling CQ and no channel fd.
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_use_polling = true;
    auto create_cq = rdma::IbvCreateCq;
    auto destroy_cq = rdma::IbvDestroyCq;
    auto create_qp = rdma::IbvCreateQp;
    auto destroy_qp = rdma::IbvDestroyQp;
    auto modify_qp = rdma::IbvModifyQp;
    const auto inline_size = rdma::g_inline_data_request.load();
    BUTIL_SCOPE_EXIT {
        rdma::IbvCreateCq = create_cq;
        rdma::IbvDestroyCq = destroy_cq;
        rdma::IbvCreateQp = create_qp;
        rdma::IbvDestroyQp = destroy_qp;
        rdma::IbvModifyQp = modify_qp;
        rdma::g_inline_data_request.store(inline_size);
    };
    struct Calls {
        int reset_error;
        int destroys = 0;
        int resets = 0;
        std::weak_ptr<char> send;
        std::weak_ptr<char> recv;
    };
    rdma::IbvCreateCq = [](ibv_context*, int, void*, ibv_comp_channel*, int) {
        return new ibv_cq{};
    };
    rdma::IbvDestroyCq = [](ibv_cq* cq) {
        delete cq;
        return 0;
    };
    rdma::IbvCreateQp = [](ibv_pd*, ibv_qp_init_attr*) { return new ibv_qp{}; };
    rdma::IbvDestroyQp = [](ibv_qp* qp) {
        auto* calls = static_cast<Calls*>(qp->qp_context);
        if (++calls->destroys == 1) {
            return EBUSY;
        }
        delete qp;
        return 0;
    };
    rdma::IbvModifyQp = [](ibv_qp* qp, ibv_qp_attr* attr, ibv_qp_attr_mask mask) {
        auto* calls = static_cast<Calls*>(qp->qp_context);
        ++calls->resets;
        EXPECT_EQ(IBV_QP_STATE, mask);
        EXPECT_EQ(IBV_QPS_RESET, attr->qp_state);
        EXPECT_FALSE(calls->send.expired());
        EXPECT_FALSE(calls->recv.expired());
        return calls->reset_error;
    };
    auto attach_buffer = [](butil::IOBuf* buf) -> std::weak_ptr<char> {
        auto block = std::make_shared<char>();
        EXPECT_EQ(0, buf->append_user_data(block.get(), 1, [block](void*) {}));
        return block;
    };
    SocketOptions options;
    options.socket_mode = SOCKET_MODE_RDMA;
    SocketId sid;
    ASSERT_EQ(0, Socket::Create(options, &sid));
    SocketUniquePtr socket;
    ASSERT_EQ(0, Socket::Address(sid, &socket));
    BUTIL_SCOPE_EXIT { socket->SetFailed(); };
    auto* ep = RdmaTransportOf(socket)->GetRdmaEp();
    for (int reset_error : {0, EIO}) {
        SCOPED_TRACE(reset_error);
        Calls calls{};
        calls.reset_error = reset_error;
        auto conn = rdma::RqConnection::Create(socket.get());
        ASSERT_NE(nullptr, conn);
        conn->_resource->qp->qp_context = &calls;
        calls.send = attach_buffer(&conn->_sbuf[0]);
        calls.recv = attach_buffer(&conn->_rbuf[0]);
        ep->_connection = conn;
        ep->Reset();
        EXPECT_EQ(nullptr, ep->_connection);
        EXPECT_TRUE(conn->detached());
        EXPECT_FALSE(socket->Failed());
        EXPECT_EQ(reset_error != 0, conn->_unfenced);
        EXPECT_EQ(reset_error == 0, conn->_resource == nullptr);
        EXPECT_EQ(reset_error == 0, calls.send.expired());
        EXPECT_EQ(reset_error == 0, calls.recv.expired());

        auto* raw = conn.get();
        std::weak_ptr<rdma::RqConnection> weak = conn;
        conn.reset();  // The deleter calls Close again.
        EXPECT_TRUE(weak.expired());
        EXPECT_EQ(1, calls.resets);
        EXPECT_EQ(reset_error == 0 ? 2 : 1, calls.destroys);
        if (reset_error != 0) {
            // Both buffers must outlive the last owner. Only the test can
            // reclaim this connection because its mock QP cannot perform DMA.
            ASSERT_FALSE(calls.send.expired());
            ASSERT_FALSE(calls.recv.expired());
            delete raw->_resource;
            delete raw;
        }
        EXPECT_TRUE(calls.send.expired());
        EXPECT_TRUE(calls.recv.expired());
    }
}

TEST_F(RdmaTest, failed_socket_completes_connect_callback) {
    SocketOptions options;
    options.socket_mode = SOCKET_MODE_RDMA;
    SocketId sid;
    ASSERT_EQ(0, Socket::Create(options, &sid));
    SocketUniquePtr socket;
    ASSERT_EQ(0, Socket::Address(sid, &socket));
    ASSERT_EQ(0, socket->SetFailed());
    struct Result {
        int calls = 0;
        int error = 0;
    } result;
    socket->_app_connect->StartConnect(socket.get(), [](int error, void* data) {
        auto* result = static_cast<Result*>(data);
        ++result->calls;
        result->error = error;
    }, &result);
    EXPECT_EQ(1, result.calls);
    EXPECT_EQ(EFAILEDSOCKET, result.error);
}

TEST_F(RdmaTest, private_rq_poller_remove_uses_registration_tag) {
    if (rdma::FLAGS_rdma_use_polling) {
        GTEST_SKIP() << "Requires no running private RQ pollers";
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_poller_num = 1;
    auto saved_groups = std::move(rdma::RqConnection::_poller_groups);
    auto restore = butil::MakeScopeGuard([&] {
        rdma::RqConnection::_poller_groups = std::move(saved_groups);
    });
    rdma::RqConnection::_poller_groups =
        std::vector<rdma::RqConnection::PollerGroup>(2);
    ASSERT_EQ(BTHREAD_TAG_DEFAULT, bthread_self_tag());
    SocketOptions options;
    SocketId sid;
    ASSERT_EQ(0, Socket::Create(options, &sid));
    SocketUniquePtr socket;
    ASSERT_EQ(0, Socket::Address(sid, &socket));
    auto cleanup = butil::MakeScopeGuard([&] { socket->SetFailed(); });
    auto connection = std::shared_ptr<rdma::RqConnection>(
        new rdma::RqConnection(socket.get()));
    connection->_cq_sid = sid;
    auto& group = rdma::RqConnection::_poller_groups[0];
    group.state = rdma::RqConnection::PollerGroup::STARTED;
    ASSERT_EQ(0, connection->PollerAddCqSid());
    EXPECT_EQ(BTHREAD_TAG_DEFAULT, connection->_poller_tag);
    rdma::RqConnection::CqSidOp op;
    EXPECT_TRUE(rdma::RqConnection::_poller_groups[0].pollers[0].op_queue.Dequeue(op));
    EXPECT_EQ(rdma::RqConnection::CqSidOp::ADD, op.type);
    // Simulate registration under tag 1 and close from the current tag 0.
    connection->_poller_tag = 1;
    connection->PollerRemoveCqSid();
    EXPECT_TRUE(rdma::RqConnection::_poller_groups[1].pollers[0].op_queue.Dequeue(op));
    EXPECT_EQ(rdma::RqConnection::CqSidOp::REMOVE, op.type);
    EXPECT_EQ(sid, op.sid);
    EXPECT_FALSE(rdma::RqConnection::_poller_groups[0].pollers[0].op_queue.Dequeue(op));
    EXPECT_EQ(BTHREAD_TAG_INVALID, connection->_poller_tag);

    rdma::FLAGS_rdma_use_polling = true;
    rdma::RqConnection::PollingModeRelease(BTHREAD_TAG_DEFAULT);
    EXPECT_EQ(-1, connection->PollerAddCqSid());
    EXPECT_EQ(ESHUTDOWN, errno);
    EXPECT_FALSE(group.pollers[0].op_queue.Dequeue(op));
    EXPECT_EQ(BTHREAD_TAG_INVALID, connection->_poller_tag);
    connection->_cq_sid = INVALID_SOCKET_ID;
}

// Force A and B to share the connector, keep both hellos pending, then
// finish A before B. This detects callback overwrite without dereferencing
// a real WriteRequest after the wrong callback would have released it.
TEST_F(RdmaTest, shared_connector_keeps_handshake_callbacks_separate) {
    if (!rdma::g_skip_rdma_init) {
        GTEST_SKIP();
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = false;
    struct Result {
        // Number of completed callbacks for this specific handshake.
        butil::atomic<int> calls{0};
        // Error published before the callback count.
        int error = -1;
    } results[2];
    SocketOptions options;
    options.socket_mode = SOCKET_MODE_RDMA;
    options.remote_side = TestEndpoint();
    options.need_on_edge_trigger = true;
    SocketId parent_id;
    ASSERT_EQ(0, Socket::Create(options, &parent_id));
    SocketUniquePtr parent;
    ASSERT_EQ(0, Socket::Address(parent_id, &parent));
    SocketUniquePtr children[2];
    butil::fd_guard peers[2];
    int started = 0;
    auto cleanup = butil::MakeScopeGuard([&] {
        for (int i = 0; i < 2; ++i) {
            if (children[i]) {
                children[i]->SetFailed();
            }
            peers[i].reset(-1);
        }
        parent->SetFailed();
        EXPECT_TRUE(WaitUntil([&] {
            return results[0].calls.load() + results[1].calls.load() == started;
        }));
    });
    for (int i = 0; i < 2; ++i) {
        ASSERT_EQ(0, parent->GetShortSocket(&children[i]));
        ASSERT_EQ(parent->_app_connect, children[i]->_app_connect);
        int fds[2];
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        butil::fd_guard client_fd(fds[0]);
        peers[i].reset(fds[1]);
        timeval timeout = {5, 0};
        ASSERT_EQ(0, setsockopt(peers[i], SOL_SOCKET, SO_RCVTIMEO,
                               &timeout, sizeof(timeout)));
        ASSERT_EQ(0, children[i]->ResetFileDescriptor(client_fd));
        client_fd.release();
        ++started;
        children[i]->_app_connect->StartConnect(children[i].get(),
            [](int error, void* data) {
                auto* result = static_cast<Result*>(data);
                result->error = error;
                result->calls.fetch_add(1, butil::memory_order_release);
            }, &results[i]);
        ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, children[i].get());
        ASSERT_NO_FATAL_FAILURE(ReadHello(peers[i], 3));
    }
    EXPECT_EQ(0, results[0].calls.load());
    EXPECT_EQ(0, results[1].calls.load());
    for (int i = 0; i < 2; ++i) {
        std::string hello = MakeV3Packet(MakeValidV3Hello());
        ASSERT_TRUE(WriteAll(peers[i], hello.data(), hello.size()));
        uint32_t ack = 0;
        ASSERT_TRUE(ReadAll(peers[i], &ack, sizeof(ack)));
        ASSERT_EQ(rdma::HELLO_ACK_RDMA_OK, butil::NetToHost32(ack));
        ASSERT_TRUE(WaitUntil([&] {
            return results[0].calls.load() + results[1].calls.load() == i + 1;
        }));
        EXPECT_EQ(1, results[0].calls.load());
        EXPECT_EQ(i, results[1].calls.load());
    }
    EXPECT_EQ(0, results[0].error);
    EXPECT_EQ(0, results[1].error);
}

TEST_F(RdmaTest, try_global_disable_rdma) {
    StartServer();
    rdma::g_rdma_available.store(false, butil::memory_order_relaxed);

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 500;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(TestEndpoint(), &chan_options));
    Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;

    req.set_message(__FUNCTION__);
    req.set_sleep_us(200000);
    google::protobuf::Closure* done = DoNothing();
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);
    SocketUniquePtr s;
    ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &s));
    ASSERT_HANDSHAKE_PHASE(handshake::FALLBACK_TCP, s.get());
    bthread_id_join(cntl.call_id());
    ASSERT_EQ(0, cntl.ErrorCode());

    StopServer();
    rdma::g_rdma_available.store(true, butil::memory_order_relaxed);
}

TEST_F(RdmaTest, server_option_invalid) {
    Server server;
    ServerOptions options;
    options.socket_mode = SOCKET_MODE_RDMA;

    // rtmp and rdma are incompatible
    options.rtmp_service = (RtmpService*)1;
    ASSERT_EQ(-1, server.Start(0, &options));

    // nshead and rdma are incompatible
    options.rtmp_service = nullptr;
    options.nshead_service = (NsheadService*)1;
    ASSERT_EQ(-1, server.Start(0, &options));

    // mongo and rdma are incompatible
    options.nshead_service = nullptr;
    options.mongo_service_adaptor = (MongoServiceAdaptor*)1;
    ASSERT_EQ(-1, server.Start(0, &options));

    // ssl and rdma are incompatible
    options.mongo_service_adaptor = nullptr;
    options.mutable_ssl_options()->default_cert.certificate = "test";
    ASSERT_EQ(-1, server.Start(0, &options));
}

TEST_F(RdmaTest, channel_option_invalid) {
    TestEndpoint().port = 8713;  // Use a valid endpoint to isolate option errors.
    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;

    // rtmp and rdma are incompatible
    chan_options.protocol = "rtmp";
    ASSERT_EQ(-1, channel.Init(TestEndpoint(), &chan_options));

    chan_options.protocol = "streaming_rpc";
    ASSERT_EQ(-1, channel.Init(TestEndpoint(), &chan_options));

    // nshead and rdma are incompatible
    chan_options.protocol = "nshead";
    ASSERT_EQ(-1, channel.Init(TestEndpoint(), &chan_options));
    chan_options.protocol = "nshead_mcpack";
    ASSERT_EQ(-1, channel.Init(TestEndpoint(), &chan_options));

    // nova_pbrpc and rdma are incompatible
    chan_options.protocol = "nova_pbrpc";
    ASSERT_EQ(-1, channel.Init(TestEndpoint(), &chan_options));

    // public_pbrpc and rdma are incompatible
    chan_options.protocol = "public_pbrpc";
    ASSERT_EQ(-1, channel.Init(TestEndpoint(), &chan_options));

    // redis and rdma are incompatible
    chan_options.protocol = "redis";
    ASSERT_EQ(-1, channel.Init(TestEndpoint(), &chan_options));

    // memcache and rdma are incompatible
    chan_options.protocol = "memcache";
    ASSERT_EQ(-1, channel.Init(TestEndpoint(), &chan_options));

    // ubrpc and rdma are incompatible
    chan_options.protocol = "ubrpc_compack";
    ASSERT_EQ(-1, channel.Init(TestEndpoint(), &chan_options));

    // itp and rdma are incompatible
    chan_options.protocol = "itp";
    ASSERT_EQ(-1, channel.Init(TestEndpoint(), &chan_options));

    // esp and rdma are incompatible
    chan_options.protocol = "esp";
    ASSERT_EQ(-1, channel.Init(TestEndpoint(), &chan_options));

    // hulu_pbrpc and rdma are incompatible
    chan_options.protocol = "hulu_pbrpc";
    ASSERT_EQ(-1, channel.Init(TestEndpoint(), &chan_options));

    // sofa_pbrpc and rdma are incompatible
    chan_options.protocol = "sofa_pbrpc";
    ASSERT_EQ(-1, channel.Init(TestEndpoint(), &chan_options));

    // http and rdma are incompatible
    chan_options.protocol = "http";
    ASSERT_EQ(-1, channel.Init(TestEndpoint(), &chan_options));

    // ssl and rdma are incompatible
    chan_options.protocol = "baidu_std";
    chan_options.mutable_ssl_options()->sni_name = "test";
    ASSERT_EQ(-1, channel.Init(TestEndpoint(), &chan_options));
}

class RdmaRegistrationTest : public ::testing::Test {
protected:
    struct Buffer {
        ibv_mr mr{};
        int access{0};
        int deregistrations{0};
        int deregister_error{0};
        bthread_t deregister_tid{0};
    } buffer;

    void SetUp() override {
        if (FLAGS_rdma_test_enable) {
            GTEST_SKIP() << "Mock verbs require the software RDMA environment";
        }
        ASSERT_EQ(0, registrations.init(16));
        rdma::SetUserMrsForTest(&registrations);
        rdma::IbvRegMr = [](ibv_pd*, void* base, size_t size, int access) {
            auto* buf = static_cast<Buffer*>(base);
            buf->access = access;
            buf->mr.addr = base;
            buf->mr.length = size;
            return &buf->mr;
        };
        rdma::IbvDeregMr = [](ibv_mr* mr) {
            auto* buf = static_cast<Buffer*>(mr->addr);
            ++buf->deregistrations;
            buf->deregister_tid = bthread_self();
            return buf->deregister_error;
        };
    }

    void TearDown() override {
        if (!FLAGS_rdma_test_enable) {
            rdma::IbvRegMr = old_register;
            rdma::IbvDeregMr = old_deregister;
            rdma::SetUserMrsForTest(nullptr);
            EXPECT_TRUE(registrations.empty());
        }
    }

    decltype(rdma::IbvRegMr) old_register = rdma::IbvRegMr;
    decltype(rdma::IbvDeregMr) old_deregister = rdma::IbvDeregMr;
    butil::FlatMap<void*, ibv_mr*> registrations;
};

static void CheckSendKey(butil::IOBuf data, uint32_t lkey, bool pooled) {
    const auto bytes = data.backing_block(0);
    butil::IOBuf keepalive;
    ibv_sge sge{};
    sge.lkey = ~lkey;
    size_t index = 0;
    bool in_pool = true;
    bool has_user_data = false;
    ASSERT_EQ(static_cast<ssize_t>(bytes.size()), rdma::CutRdmaSges(
        &data, 1, bytes.size(), &sge, &index, &keepalive, &in_pool, &has_user_data));
    EXPECT_EQ(1u, index);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(bytes.data()), sge.addr);
    EXPECT_EQ(bytes.size(), sge.length);
    EXPECT_EQ(lkey, sge.lkey);
    EXPECT_EQ(pooled, in_pool);
    EXPECT_TRUE(has_user_data);
    EXPECT_TRUE(data.empty());
}

TEST_F(RdmaRegistrationTest, zero_keys_preserve_access_and_send) {
    for (auto access : {rdma::RdmaAccess::LOCAL_ONLY, rdma::RdmaAccess::REMOTE_READ}) {
        rdma::MemoryRegistration keys{1, 1};
        ASSERT_EQ(0, rdma::RegisterMemoryForRdma(&buffer, sizeof(buffer), access, &keys));
        EXPECT_EQ(0u, keys.lkey);
        EXPECT_EQ(0u, keys.rkey);
        const bool remote = access == rdma::RdmaAccess::REMOTE_READ;
        EXPECT_EQ(remote, (buffer.access & IBV_ACCESS_REMOTE_READ) != 0);
        EXPECT_NE(0, buffer.access & IBV_ACCESS_LOCAL_WRITE);
        EXPECT_EQ(EEXIST, rdma::RegisterMemoryForRdma(&buffer, sizeof(buffer), access, &keys));

        butil::IOBuf data;
        ASSERT_EQ(0, rdma::AppendRegisteredMemory(
            &data, &buffer, sizeof(buffer), {}, keys, access));
        const auto* ref = butil::IOBufPrivateAccessor::block_ref(data, 0);
        ASSERT_NE(nullptr, ref);
        EXPECT_EQ(remote ? rdma::RDMA_REMOTE_READ : rdma::RDMA_LOCAL_ONLY,
                  rdma::BlockMetaKind(*ref->block));
        CheckSendKey(data, 0, false);
        data.clear();
        // An empty deleter leaves the fixture's buffer registered and caller-owned.
        EXPECT_TRUE(rdma::GetUserLKey(&buffer, &keys.lkey));
        ASSERT_EQ(0, rdma::TryDeregisterMemoryForRdma(&buffer));
    }
    EXPECT_EQ(2, buffer.deregistrations);
}

TEST_F(RdmaRegistrationTest, slice_preserves_keys_and_hides_them_from_legacy_readers) {
    char bytes[] = "abcdef";
    const rdma::MemoryRegistration keys{0x87654321, 0xfedcba98};
    for (auto access : {rdma::RdmaAccess::LOCAL_ONLY, rdma::RdmaAccess::REMOTE_READ}) {
        int released = 0;
        butil::IOBuf data, slice;
        ASSERT_EQ(0, rdma::AppendRegisteredMemory(
            &data, bytes, 6, [&](void*) { ++released; }, keys, access));
        ASSERT_EQ(3u, data.append_to(&slice, 3, 2));
        data.clear();
        EXPECT_EQ(0, released);
        EXPECT_EQ(0u, slice.get_first_data_meta());
        const auto* ref = butil::IOBufPrivateAccessor::block_ref(slice, 0);
        ASSERT_NE(nullptr, ref);
        const bool remote = access == rdma::RdmaAccess::REMOTE_READ;
        EXPECT_EQ(remote ? UINT64_C(0xfedcba9887654321) : keys.lkey, ref->block->u.data_meta);
        EXPECT_EQ(remote ? keys.rkey : 0, rdma::BlockKeys(*ref->block).rkey);
        EXPECT_EQ("cde", slice.backing_block(0));
        CheckSendKey(slice, keys.lkey, false);
        slice.clear();
        EXPECT_EQ(1, released);
    }
}

TEST_F(RdmaRegistrationTest, send_resolves_legacy_subrange_and_current_manual_registration) {
    auto ignore = [](void*) {};
    butil::IOBuf legacy, manual;
    ASSERT_EQ(0, legacy.append_user_data_with_meta(
        reinterpret_cast<char*>(&buffer) + 1, 4, ignore, UINT32_MAX));
    CheckSendKey(legacy, UINT32_MAX, false);

    rdma::MemoryRegistration keys;
    ASSERT_EQ(0, rdma::RegisterMemoryForRdma(
        &buffer, sizeof(buffer), rdma::RdmaAccess::LOCAL_ONLY, &keys));
    ASSERT_EQ(0, manual.append_user_data(&buffer, sizeof(buffer), ignore));
    CheckSendKey(manual, 0, false);
    manual.clear();
    ASSERT_EQ(0, rdma::TryDeregisterMemoryForRdma(&buffer));

    // A 64-bit opaque handle must never be truncated into a SEND key.
    ASSERT_EQ(0, manual.append_user_data_with_meta(&buffer, sizeof(buffer), ignore,
                                                  UINT64_C(0x100000001)));
    manual.pop_front(1);
    for (uint32_t lkey : {17u, 23u}) {
        buffer.mr.lkey = lkey;
        ASSERT_EQ(lkey, rdma::RegisterMemoryForRdma(&buffer, sizeof(buffer)));
        CheckSendKey(manual, lkey, false);
        ASSERT_EQ(0, rdma::TryDeregisterMemoryForRdma(&buffer));
    }
}

TEST_F(RdmaRegistrationTest, registration_uses_fallback_result) {
    constexpr int kSilentFailure = -1;
    static int first_error;
    static int fallback_error;
    rdma::IbvRegMr = [](ibv_pd*, void* base, size_t, int access) -> ibv_mr* {
        const int entry_errno = errno;
        auto* buf = static_cast<Buffer*>(base);
        EXPECT_EQ(0, entry_errno);
        const bool first = access & IBV_ACCESS_RELAXED_ORDERING;
        if (first) {
            buf->access = access;
        } else {
            EXPECT_EQ(buf->access, access | IBV_ACCESS_RELAXED_ORDERING);
        }
        const int error = first ? first_error : fallback_error;
        if (error == 0) {
            buf->mr.addr = base;
            return &buf->mr;
        }
        if (error != kSilentFailure) {
            errno = error;
        }
        return nullptr;
    };
    auto check = [&](int first, int fallback, int expected) {
        first_error = first;
        fallback_error = fallback;
        rdma::MemoryRegistration keys{1, 2};
        errno = EAGAIN;
        const int rc = rdma::RegisterMemoryForRdma(
            &buffer, sizeof(buffer), rdma::RdmaAccess::REMOTE_READ, &keys);
        const int error = errno;
        ASSERT_EQ(expected, rc);
        if (rc == 0) {
            EXPECT_EQ(0u, keys.lkey);
            EXPECT_EQ(0, rdma::TryDeregisterMemoryForRdma(&buffer));
        } else {
            EXPECT_EQ(expected, error);
            EXPECT_EQ(1u, keys.lkey);
            EXPECT_EQ(2u, keys.rkey);
            EXPECT_EQ(0, buffer.deregistrations);
        }
        EXPECT_TRUE(registrations.empty());
    };
    check(kSilentFailure, kSilentFailure, EIO);
    check(EOPNOTSUPP, kSilentFailure, EIO);
    check(kSilentFailure, ENOMEM, ENOMEM);
    check(EOPNOTSUPP, 0, 0);
}

TEST_F(RdmaRegistrationTest, legacy_zero_lkey_rolls_back_registration) {
    const uint32_t key = rdma::RegisterMemoryForRdma(&buffer, sizeof(buffer));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(0u, key);
    EXPECT_EQ(1, buffer.deregistrations);
    EXPECT_TRUE(registrations.empty());
}

TEST_F(RdmaRegistrationTest, legacy_zero_lkey_failed_rollback_retains_mr_for_retry) {
    buffer.deregister_error = EIO;
    const uint32_t key = rdma::RegisterMemoryForRdma(&buffer, sizeof(buffer));
    EXPECT_EQ(EBUSY, errno);
    EXPECT_EQ(0u, key);
    EXPECT_EQ(0u, rdma::GetLKey(&buffer));
    ASSERT_NE(nullptr, registrations.seek(&buffer));
    EXPECT_EQ(&buffer.mr, *registrations.seek(&buffer));
    rdma::MemoryRegistration keys;
    EXPECT_EQ(EEXIST, rdma::RegisterMemoryForRdma(
        &buffer, sizeof(buffer), rdma::RdmaAccess::LOCAL_ONLY, &keys));
    EXPECT_EQ(EIO, rdma::TryDeregisterMemoryForRdma(&buffer));
    buffer.deregister_error = 0;
    ASSERT_EQ(0, rdma::TryDeregisterMemoryForRdma(&buffer));
    EXPECT_EQ(3, buffer.deregistrations);
    EXPECT_TRUE(registrations.empty());

    buffer.mr.lkey = 17;
    ASSERT_EQ(17u, rdma::RegisterMemoryForRdma(&buffer, sizeof(buffer)));
    rdma::DeregisterMemoryForRdma(&buffer);
    EXPECT_EQ(4, buffer.deregistrations);
}

TEST_F(RdmaRegistrationTest, legacy_failed_rollback_can_be_released_asynchronously) {
    buffer.deregister_error = EIO;
    const uint32_t key = rdma::RegisterMemoryForRdma(&buffer, sizeof(buffer));
    ASSERT_EQ(EBUSY, errno);
    ASSERT_EQ(0u, key);
    buffer.deregister_error = 0;
    bthread::CountdownEvent done;
    rdma::ReleaseRegisteredMemory(&buffer, [&](void* base) {
        EXPECT_EQ(&buffer, base);
        done.signal();
    });
    ASSERT_EQ(0, done.timed_wait(butil::seconds_from_now(5)));
    EXPECT_EQ(2, buffer.deregistrations);
    EXPECT_TRUE(registrations.empty());
}

TEST_F(RdmaRegistrationTest, legacy_registration_reserves_ebusy_for_failed_rollback) {
    rdma::IbvRegMr = [](ibv_pd*, void*, size_t, int) -> ibv_mr* {
        errno = EBUSY;
        return nullptr;
    };
    const uint32_t key = rdma::RegisterMemoryForRdma(&buffer, sizeof(buffer));
    EXPECT_EQ(EAGAIN, errno);
    EXPECT_EQ(0u, key);
    rdma::MemoryRegistration keys;
    for (auto access : {rdma::RdmaAccess::LOCAL_ONLY, rdma::RdmaAccess::REMOTE_READ}) {
        EXPECT_EQ(EBUSY, rdma::RegisterMemoryForRdma(&buffer, sizeof(buffer), access, &keys));
        EXPECT_EQ(EBUSY, errno);
    }
    EXPECT_EQ(0, buffer.deregistrations);
    EXPECT_TRUE(registrations.empty());
}

TEST_F(RdmaRegistrationTest, failed_deregistration_can_be_retried) {
    buffer.mr.lkey = 17;
    buffer.mr.rkey = 23;
    rdma::MemoryRegistration keys;
    ASSERT_EQ(0, rdma::RegisterMemoryForRdma(
        &buffer, sizeof(buffer), rdma::RdmaAccess::REMOTE_READ, &keys));
    EXPECT_EQ(17u, keys.lkey);
    EXPECT_EQ(23u, keys.rkey);
    buffer.deregister_error = EBUSY;
    EXPECT_EQ(EBUSY, rdma::TryDeregisterMemoryForRdma(&buffer));
    EXPECT_EQ(keys.lkey, rdma::GetLKey(&buffer));
    buffer.deregister_error = 0;
    EXPECT_EQ(0, rdma::TryDeregisterMemoryForRdma(&buffer));
    EXPECT_EQ(0u, rdma::GetLKey(&buffer));
}

TEST_F(RdmaRegistrationTest, duplicate_release_during_deregistration_drops_callback) {
    rdma::MemoryRegistration keys;
    ASSERT_EQ(0, rdma::RegisterMemoryForRdma(
        &buffer, sizeof(buffer), rdma::RdmaAccess::LOCAL_ONLY, &keys));
    static std::weak_ptr<int> duplicate_owner;
    rdma::IbvDeregMr = [](ibv_mr* mr) {
        auto owner = std::make_shared<int>(0);
        duplicate_owner = owner;
        rdma::ReleaseRegisteredMemory(mr->addr, [owner](void*) {
            ADD_FAILURE() << "Buffer released twice";
        });
        return 0;
    };
    bthread::CountdownEvent done;
    rdma::ReleaseRegisteredMemory(&buffer, [&](void*) { done.signal(); });
    ASSERT_EQ(0, done.timed_wait(butil::seconds_from_now(5)));
    EXPECT_TRUE(duplicate_owner.expired());
}

TEST_F(RdmaRegistrationTest, release_offloads_deregistration_from_caller) {
    rdma::MemoryRegistration keys;
    ASSERT_EQ(0, rdma::RegisterMemoryForRdma(
        &buffer, sizeof(buffer), rdma::RdmaAccess::LOCAL_ONLY, &keys));
    struct Release {
        Buffer* buffer;
        bthread::CountdownEvent done;
    } release{&buffer, {}};
    auto run = [](void* arg) -> void* {
        auto* release = static_cast<Release*>(arg);
        rdma::ReleaseRegisteredMemory(release->buffer, [release](void* base) {
            EXPECT_EQ(release->buffer, base);
            EXPECT_EQ(1, release->buffer->deregistrations);
            release->done.signal();
        });
        return nullptr;
    };
    bthread_t caller;
    ASSERT_EQ(0, bthread_start_background(&caller, nullptr, run, &release));
    ASSERT_EQ(0, bthread_join(caller, nullptr));
    ASSERT_EQ(0, release.done.timed_wait(butil::seconds_from_now(5)));
    EXPECT_NE(caller, buffer.deregister_tid);

    // A duplicate release must skip the callback both before and after
    // shutdown removes the empty registration map.
    auto duplicate_free = [](void*) { ADD_FAILURE() << "Buffer released twice"; };
    EXPECT_EQ(ENOENT, rdma::TryDeregisterMemoryForRdma(&buffer));
    rdma::ReleaseRegisteredMemory(&buffer, duplicate_free);
    rdma::SetUserMrsForTest(nullptr);
    BUTIL_SCOPE_EXIT { rdma::SetUserMrsForTest(&registrations); };
    EXPECT_EQ(ENODEV, rdma::TryDeregisterMemoryForRdma(&buffer));
    rdma::ReleaseRegisteredMemory(&buffer, duplicate_free);
    EXPECT_EQ(1, buffer.deregistrations);
}

class RdmaWritableTest : public ::testing::Test {
protected:
    void SetUp() override {
        _saved_skip_rdma_init = rdma::g_skip_rdma_init;
        _saved_recv_zerocopy = rdma::FLAGS_rdma_recv_zerocopy;

        SocketOptions options;
        options.socket_mode = SOCKET_MODE_RDMA;
        SocketId sid;
        ASSERT_EQ(0, Socket::Create(options, &sid));
        ASSERT_EQ(0, Socket::Address(sid, &_socket));
        _ep = RdmaTransportOf(_socket)->_rdma_ep;
        _connection = std::make_shared<rdma::RqConnection>(_socket.get());
        _ep->_connection = _connection;
        _connection->_sq_size = 128;
        _connection->_rq_size = 128;
        _connection->_local_window_capacity = 125;
        _connection->_sbuf.resize(125);
        _connection->_rbuf.resize(128);
        _connection->_rbuf_data.resize(128, nullptr);

        // Exercise the real completion handlers without an RDMA device.
        _context.ops.post_recv = PostRecv;
        _qp.context = &_context;
        _resource.qp = &_qp;
        _connection->_resource = &_resource;
        rdma::FLAGS_rdma_recv_zerocopy = false;
        rdma::g_skip_rdma_init = false;
    }

    void TearDown() override {
        // Detach the fake verbs resources before the connection is recycled.
        if (_connection != nullptr) {
            _connection->_resource = nullptr;
        }
        _resource.qp = nullptr;
        if (_socket) {
            _socket->SetFailed();
            _socket.reset();
        }
        _connection.reset();
        rdma::g_skip_rdma_init = _saved_skip_rdma_init;
        rdma::FLAGS_rdma_recv_zerocopy = _saved_recv_zerocopy;
    }

    static int PostRecv(ibv_qp*, ibv_recv_wr*, ibv_recv_wr**) {
        return 0;
    }

    ssize_t CompleteSend(uint16_t credits) {
        ibv_wc wc = {};
        wc.opcode = IBV_WC_SEND;
        wc.wr_id = credits;
        return _connection->HandleCompletion(wc);
    }

    static ibv_wc AckCompletion(uint16_t credits) {
        ibv_wc wc = {};
        wc.opcode = IBV_WC_RECV;
        wc.wc_flags = IBV_WC_WITH_IMM;
        wc.imm_data = butil::HostToNet32(credits);
        return wc;
    }

    ssize_t CompleteAck(uint16_t credits) {
        auto wc = AckCompletion(credits);
        return _connection->HandleCompletion(wc);
    }

    void ExpectNotified(int before) {
        ASSERT_TRUE(_ep->IsWritable());
        ASSERT_NE(before, _socket->_epollout_butex->load(butil::memory_order_acquire));
    }

    void CheckSecondWrFailure(butil::IOBuf* data, int expected_error) {
        constexpr int kInitialWindow = 2;
        constexpr size_t kBlockSize = 4;
        const int old_max_sge = rdma::SetRdmaMaxSgeForTest(2);
        BUTIL_SCOPE_EXIT { rdma::SetRdmaMaxSgeForTest(old_max_sge); };
        _connection->_remote_recv_block_size = kBlockSize;
        _connection->_sq_window_size.store(kInitialWindow);
        _connection->_remote_rq_window_size.store(kInitialWindow);
        _qp.qp_context = _connection.get();
        _context.ops.post_send = [](ibv_qp* qp, ibv_send_wr*, ibv_send_wr**) {
            auto* conn = static_cast<rdma::RqConnection*>(qp->qp_context);
            // Both debits must already be visible inside the verbs call.
            const int expected_credits = kInitialWindow - 1 - conn->_sq_current;
            EXPECT_EQ(expected_credits, conn->_sq_window_size.load());
            EXPECT_EQ(expected_credits, conn->_remote_rq_window_size.load());
            return conn->_sq_current == 0 ? 0 : EAGAIN;
        };
        _socket->_unwritten_bytes.store(data->size());
        ASSERT_EQ(-1, _connection->Send(&data, 1));
        EXPECT_EQ(expected_error, errno);
        EXPECT_EQ(1, _connection->_sq_current);
        EXPECT_EQ(kBlockSize, _connection->_sbuf[0].size());
        EXPECT_TRUE(_connection->_sbuf[1].empty());
        EXPECT_EQ(static_cast<int64_t>(data->size()), _socket->_unwritten_bytes.load());
        _socket->UpdateStatsEverySecond(butil::cpuwide_time_ms());
        SocketStat stat{};
        _socket->GetStat(&stat);
        EXPECT_EQ(kBlockSize, stat.out_size_m);
    }

    SocketUniquePtr _socket;
    rdma::RdmaEndpoint* _ep = nullptr;
    std::shared_ptr<rdma::RqConnection> _connection;
    ibv_context _context = {};
    ibv_qp _qp = {};
    rdma::RdmaResource _resource;
    bool _saved_skip_rdma_init = false;
    bool _saved_recv_zerocopy = false;
};

class RdmaReceiveTest : public RdmaWritableTest {
protected:
    void SetUp() override {
        RdmaWritableTest::SetUp();
        if (FLAGS_rdma_test_enable) {
            GTEST_SKIP() << "Mock registration requires the software RDMA environment";
        }
        GFLAGS_NAMESPACE::FlagSaver flags;
        rdma::FLAGS_rdma_memory_pool_user_specified_memory = true;
        auto register_region = [](void*, size_t, rdma::RdmaAccess, rdma::MemoryRegistration* keys) {
            *keys = {17, 0};
            return true;
        };
        _pool_initialized = rdma::InitBlockPool(register_region, rdma::RdmaAccess::LOCAL_ONLY);
        ASSERT_TRUE(_pool_initialized);
        constexpr size_t kMiB = 1024 * 1024;
        const size_t block_size = rdma::GetRdmaBlockSize();
        const size_t region_mb = (2 * block_size + kMiB - 1) / kMiB;
        void* block = nullptr;
        ASSERT_EQ(0, posix_memalign(&block, block_size, region_mb * kMiB));
        ASSERT_EQ(block, rdma::UserExtendBlockPool(block, region_mb, 0));
        memcpy(block, "data", 4);
        _connection->_receiving_enabled = true;
        for (int i = 0; i < 2; ++i) {
            auto* data = static_cast<char*>(block) + i * block_size;
            _connection->_rbuf_data[i] = data;
            ASSERT_EQ(0, _connection->_rbuf[i].append_user_data(
                data, rdma::g_rdma_recv_block_size, [](void*) {}));
        }
    }

    void TearDown() override {
        RdmaWritableTest::TearDown();
        if (_pool_initialized) {
            rdma::DestroyBlockPool();
        }
    }

    void PollBatch(std::vector<ibv_wc> batch);
    void CheckFailedReceiveBatch(ibv_wc last, int expected_error);

    mutable int _parse_calls = 0;
    bool _pool_initialized = false;
};

TEST_F(RdmaReceiveTest, pure_ack_reposts_untouched_buffer_without_allocation) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_recv_zerocopy = true;
    rdma::FLAGS_rdma_zerocopy_min_size = 0;
    void* block = _connection->_rbuf_data[0];
    ibv_sge posted{};
    _qp.qp_context = &posted;
    _context.ops.post_recv = [](ibv_qp* qp, ibv_recv_wr* wr, ibv_recv_wr**) {
        *static_cast<ibv_sge*>(qp->qp_context) = *wr->sg_list;
        return 0;
    };
    const auto allocate = butil::iobuf::blockmem_allocate.exchange([](size_t) -> void* {
        ADD_FAILURE() << "A pure ACK must not allocate a replacement block";
        return nullptr;
    }, butil::memory_order_acq_rel);
    BUTIL_SCOPE_EXIT {
        butil::iobuf::blockmem_allocate.store(allocate, butil::memory_order_release);
    };
    ASSERT_EQ(0, CompleteAck(3));
    EXPECT_EQ(reinterpret_cast<uintptr_t>(block), posted.addr);
    EXPECT_EQ(rdma::g_rdma_recv_block_size, posted.length);
    EXPECT_EQ(17u, posted.lkey);
    EXPECT_EQ(block, _connection->_rbuf_data[0]);
    EXPECT_EQ(rdma::g_rdma_recv_block_size, _connection->_rbuf[0].size());
    EXPECT_EQ(3, _connection->_remote_rq_window_size.load());
    EXPECT_EQ(0, _connection->_new_rq_wrs.load());
    EXPECT_EQ(1, _connection->_rq_received);
    EXPECT_TRUE(_connection->_received.empty());
}

TEST_F(RdmaReceiveTest, failed_copy_and_oversized_receive_leave_input_intact) {
    ibv_wc wc{};
    wc.opcode = IBV_WC_RECV;
    wc.byte_len = rdma::g_rdma_recv_block_size + 1;
    ASSERT_EQ(-1, _connection->HandleCompletion(wc));
    EXPECT_EQ(EPROTO, errno);
    EXPECT_EQ(0, _connection->_rq_received);
    EXPECT_TRUE(_connection->_received.empty());

    // Leave one byte in the TLS block so append copies a prefix before failing.
    butil::iobuf::remove_tls_block_chain();
    auto& received = _connection->_received;
    ASSERT_EQ(0, received.append("prior"));
    const auto* ref = butil::IOBufPrivateAccessor::block_ref(received, 0);
    butil::IOBuf filler;
    ASSERT_EQ(0, filler.resize(ref->block->left_space() - 1));
    const auto allocate = butil::iobuf::blockmem_allocate.exchange(
        [](size_t) -> void* { return nullptr; }, butil::memory_order_acq_rel);
    BUTIL_SCOPE_EXIT {
        butil::iobuf::blockmem_allocate.store(allocate, butil::memory_order_release);
    };
    wc.byte_len = 4;
    ASSERT_EQ(-1, _connection->HandleCompletion(wc));
    EXPECT_EQ(ENOMEM, errno);
    EXPECT_EQ(0, _connection->_rq_received);
    EXPECT_EQ("prior", received.to_string());
}

TEST_F(RdmaReceiveTest, completion_propagates_repost_and_ack_errors) {
    _context.ops.post_recv = [](ibv_qp*, ibv_recv_wr*, ibv_recv_wr**) { return EIO; };
    errno = 0;
    EXPECT_EQ(-1, _connection->DoPostRecv(_connection->_rbuf_data[0],
                                         rdma::g_rdma_recv_block_size));
    EXPECT_EQ(EIO, errno);
    _context.ops.post_recv = PostRecv;
    _context.ops.post_send = [](ibv_qp*, ibv_send_wr*, ibv_send_wr**) { return ENOSPC; };
    _connection->_remote_window_capacity = 8;
    _connection->_new_rq_wrs.store(5);
    // Completing a pure ACK frees the slot for another pending ACK.
    EXPECT_EQ(-1, CompleteSend(0));
    EXPECT_EQ(ENOSPC, errno);

    _connection->_new_rq_wrs.store(5);
    ibv_wc wc{};
    wc.opcode = IBV_WC_RECV;
    wc.byte_len = 4;
    errno = 0;
    EXPECT_EQ(-1, _connection->HandleCompletion(wc));
    EXPECT_EQ(ENOSPC, errno);
    EXPECT_EQ(1, _connection->_rq_received);
}

void RdmaReceiveTest::PollBatch(std::vector<ibv_wc> batch) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_use_polling = true;
    rdma::FLAGS_rdma_cqe_poll_once = batch.size();
    InputMessenger messenger;
    InputMessageHandler handler{};
    handler.name = "count_parses";
    handler.arg = this;
    handler.parse = [](butil::IOBuf*, Socket*, bool, const void* arg) {
        ++static_cast<const RdmaReceiveTest*>(arg)->_parse_calls;
        return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
    };
    handler.process = [](InputMessageBase*) {};
    ASSERT_EQ(0, messenger.AddNonProtocolHandler(handler));

    SocketId cq_id;
    ASSERT_EQ(0, Socket::Create(SocketOptions(), &cq_id));
    SocketUniquePtr cq_socket;
    ASSERT_EQ(0, Socket::Address(cq_id, &cq_socket));
    cq_socket->set_user(new rdma::RqConnection::CqContext(_connection));
    _connection->_cq_sid.store(cq_id, butil::memory_order_release);
    ibv_cq cq{};
    cq.context = &_context;
    cq.cq_context = &batch;
    _resource.polling_cq = &cq;
    _socket->set_user(&messenger);
    _socket->_last_readtime_us.store(0);
    BUTIL_SCOPE_EXIT {
        _socket->set_user(nullptr);
        _resource.polling_cq = nullptr;
        cq_socket->SetFailed();
    };
    _context.ops.poll_cq = [](ibv_cq* cq, int, ibv_wc* wc) {
        auto& batch = *static_cast<std::vector<ibv_wc>*>(cq->cq_context);
        const int count = batch.size();
        std::copy(batch.begin(), batch.end(), wc);
        batch.clear();
        return count;
    };
    rdma::RqConnection::PollCq(cq_socket.get());
}

TEST_F(RdmaReceiveTest, poll_cq_skips_send_only_batch) {
    ibv_wc send{};
    send.opcode = IBV_WC_SEND;
    send.wr_id = 1;
    PollBatch({send});
    EXPECT_FALSE(_socket->Failed());
    EXPECT_EQ(1, _connection->_sq_window_size.load());
    EXPECT_EQ(0, _socket->_last_readtime_us.load());
    EXPECT_EQ(0, _parse_calls);
}

TEST_F(RdmaReceiveTest, poll_cq_reposts_ack_without_delivery) {
    ibv_sge posted{};
    _qp.qp_context = &posted;
    _context.ops.post_recv = [](ibv_qp* qp, ibv_recv_wr* wr, ibv_recv_wr**) {
        *static_cast<ibv_sge*>(qp->qp_context) = *wr->sg_list;
        return 0;
    };
    const auto original = reinterpret_cast<uintptr_t>(_connection->_rbuf_data[0]);
    PollBatch({AckCompletion(3)});
    EXPECT_FALSE(_socket->Failed());
    EXPECT_EQ(original, posted.addr);
    EXPECT_EQ(3, _connection->_remote_rq_window_size.load());
    EXPECT_EQ(0, _socket->_last_readtime_us.load());
    EXPECT_EQ(0, _parse_calls);
}

TEST_F(RdmaReceiveTest, poll_cq_ack_does_not_reparse_partial_input) {
    auto& input = _ep->_input_processor.read_buf();
    ASSERT_EQ(0, input.append("partial"));
    PollBatch({AckCompletion(1)});
    EXPECT_FALSE(_socket->Failed());
    EXPECT_EQ(1, _connection->_rq_received);
    EXPECT_EQ("partial", input.to_string());
    EXPECT_EQ(0, _socket->_last_readtime_us.load());
    EXPECT_EQ(0, _parse_calls);
}

TEST_F(RdmaReceiveTest, poll_cq_delivers_payload_with_ack) {
    ibv_wc payload{};
    payload.opcode = IBV_WC_RECV;
    payload.byte_len = 4;
    PollBatch({payload, AckCompletion(3)});
    EXPECT_FALSE(_socket->Failed());
    EXPECT_EQ(2, _connection->_rq_received);
    EXPECT_EQ(3, _connection->_remote_rq_window_size.load());
    EXPECT_EQ("data", _ep->_input_processor.read_buf().to_string());
    EXPECT_GT(_socket->_last_readtime_us.load(), 0);
    EXPECT_EQ(1, _parse_calls);
}

void RdmaReceiveTest::CheckFailedReceiveBatch(ibv_wc last, int expected_error) {
    ibv_wc payload{};
    payload.opcode = IBV_WC_RECV;
    payload.byte_len = 4;
    PollBatch({payload, last});
    ASSERT_TRUE(_socket->Failed());
    EXPECT_EQ(expected_error, _socket->non_zero_error_code());
    EXPECT_EQ(1, _connection->_rq_received);
    // Deliver would move the first completion into the parser's read buffer.
    EXPECT_EQ("data", _connection->_received.to_string());
    EXPECT_TRUE(_ep->_input_processor.read_buf().empty());
}

TEST_F(RdmaReceiveTest, poll_cq_does_not_deliver_a_failed_receive_batch) {
    ibv_wc last{};
    last.opcode = IBV_WC_RECV;
    last.byte_len = rdma::g_rdma_recv_block_size + 1;
    CheckFailedReceiveBatch(last, EPROTO);
}

TEST_F(RdmaReceiveTest, poll_cq_does_not_deliver_a_flushed_receive_batch) {
    ibv_wc last{};
    last.opcode = IBV_WC_RECV;
    last.status = IBV_WC_WR_FLUSH_ERR;
    CheckFailedReceiveBatch(last, ERDMA);
}

TEST_F(RdmaWritableTest, post_recv_checks_the_full_range_and_accepts_zero_lkey) {
    if (FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Mock registration requires the software RDMA environment";
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_memory_pool_user_specified_memory = true;
    auto register_region = [](void*, size_t, rdma::RdmaAccess, rdma::MemoryRegistration* keys) {
        *keys = {0, 0};
        return true;
    };
    ASSERT_TRUE(rdma::InitBlockPool(register_region, rdma::RdmaAccess::LOCAL_ONLY));
    BUTIL_SCOPE_EXIT { rdma::DestroyBlockPool(); };
    constexpr size_t kRegionBytes = 1024 * 1024;
    void* base = nullptr;
    ASSERT_EQ(0, posix_memalign(&base, 4096, kRegionBytes));
    ASSERT_EQ(base, rdma::UserExtendBlockPool(base, 1, 0));

    std::vector<ibv_sge> posted;
    _qp.qp_context = &posted;
    _context.ops.post_recv = [](ibv_qp* qp, ibv_recv_wr* wr, ibv_recv_wr**) {
        static_cast<std::vector<ibv_sge>*>(qp->qp_context)->push_back(*wr->sg_list);
        return 0;
    };
    char* tail = static_cast<char*>(base) + kRegionBytes - 8;
    // Only an explicit RDMA tag overrides the pool's SEND key.
    butil::IOBuf wrapped, legacy, tagged;
    ASSERT_EQ(0, wrapped.append_user_data(tail, 8, [](void*) {}));
    CheckSendKey(wrapped, 0, true);
    ASSERT_EQ(0, legacy.append_user_data_with_meta(tail, 8, [](void*) {}, 42));
    CheckSendKey(legacy, 0, true);
    ASSERT_EQ(0, rdma::AppendRegisteredMemory(
        &tagged, tail, 8, {}, {17, 0}, rdma::RdmaAccess::LOCAL_ONLY));
    CheckSendKey(tagged, 17, false);

    ASSERT_EQ(0, _connection->DoPostRecv(tail, 8));
    ASSERT_EQ(1u, posted.size());
    EXPECT_EQ(reinterpret_cast<uintptr_t>(tail), posted[0].addr);
    EXPECT_EQ(8u, posted[0].length);
    EXPECT_EQ(0u, posted[0].lkey);

    EXPECT_EQ(-1, _connection->DoPostRecv(tail, 9));
    EXPECT_EQ(ERDMAMEM, errno);
    char outside;
    EXPECT_EQ(-1, _connection->DoPostRecv(&outside, 1));
    EXPECT_EQ(ERDMAMEM, errno);
    EXPECT_EQ(1u, posted.size());
}

TEST_F(RdmaWritableTest, signals_final_user_data_send_after_draining_inputs) {
    if (FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Mock verbs require the software RDMA environment";
    }
    struct PostedSend {
        bool signaled;
        uint64_t wr_id;
    };
    std::vector<PostedSend> posted;
    _qp.qp_context = &posted;
    _context.ops.post_send = [](ibv_qp* qp, ibv_send_wr* wr, ibv_send_wr**) {
        auto* sends = static_cast<std::vector<PostedSend>*>(qp->qp_context);
        sends->push_back({(wr->send_flags & IBV_SEND_SIGNALED) != 0, wr->wr_id});
        return 0;
    };
    // The last WR may contain only an ordinary block, with user data in an earlier WR.
    butil::IOBuf ordinary;
    ASSERT_EQ(0, ordinary.push_back('t'));
    ibv_mr mr{};
    mr.lkey = 17;
    butil::FlatMap<void*, ibv_mr*> registrations;
    ASSERT_EQ(0, registrations.init(16));
    ASSERT_NE(nullptr, registrations.insert(
        butil::IOBufPrivateAccessor::block_ref(ordinary, 0)->block->data, &mr));
    rdma::SetUserMrsForTest(&registrations);
    BUTIL_SCOPE_EXIT { rdma::SetUserMrsForTest(nullptr); };

    // Stay below the periodic signaling threshold to isolate batch and window limits.
    _connection->_remote_recv_block_size = 4;
    const struct {
        const char* name;
        size_t bytes;
        size_t ndata;
        int max_sge;
        size_t expected_wrs;
        uint32_t sq_credits = 32;
        uint32_t remote_credits = 32;
        bool ordinary_tail = false;
    } cases[] = {
        {"single input", 3, 1, 2, 1},
        {"trailing empty input", 3, 2, 2, 1},
        {"exact byte limit", 4, 1, 2, 1},
        {"exact SGE limit", 3, 1, 1, 1},
        {"single input split across WRs", 12, 1, 2, 3},
        {"user data followed by ordinary block", 4, 2, 1, 2, 32, 32, true},
        {"last SQ credit", 8, 1, 2, 1, 1, 32},
        {"last remote RQ credit", 8, 1, 2, 1, 32, 1},
    };
    for (const auto& test : cases) {
        SCOPED_TRACE(test.name);
        const int old_max_sge = rdma::SetRdmaMaxSgeForTest(test.max_sge);
        BUTIL_SCOPE_EXIT { rdma::SetRdmaMaxSgeForTest(old_max_sge); };
        _connection->_sq_window_size.store(test.sq_credits, butil::memory_order_relaxed);
        _connection->_remote_rq_window_size.store(test.remote_credits, butil::memory_order_relaxed);
        posted.clear();
        auto released = std::make_shared<int>(0);
        char bytes[12] = {};
        butil::IOBuf data, tail;
        ASSERT_EQ(0, rdma::AppendRegisteredMemory(
            &data, bytes, test.bytes, [released](void*) { ++*released; }, {},
            rdma::RdmaAccess::LOCAL_ONLY));
        if (test.ordinary_tail) {
            tail = ordinary;
        }
        butil::IOBuf* inputs[] = {&data, &tail};
        const size_t bytes_to_send = test.bytes + tail.size();
        const size_t sent = std::min(
            bytes_to_send, test.expected_wrs * _connection->_remote_recv_block_size);
        ASSERT_EQ(static_cast<ssize_t>(sent), _connection->Send(inputs, test.ndata));
        ASSERT_EQ(bytes_to_send - sent, data.size() + tail.size());
        data.clear();  // Drop any unsent tail before completing the SEND.
        ASSERT_EQ(test.expected_wrs, posted.size());
        for (size_t i = 0; i < posted.size(); ++i) {
            EXPECT_EQ(i + 1 == posted.size(), posted[i].signaled);
        }
        ASSERT_EQ(test.expected_wrs, posted.back().wr_id);
        EXPECT_EQ(0, *released);
        ASSERT_EQ(0, CompleteSend(posted.back().wr_id));
        EXPECT_EQ(1, *released);
    }
}

TEST_F(RdmaWritableTest, partial_sge_cut_accounts_for_posted_and_unposted_bytes) {
    if (FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Mock verbs require the software RDMA environment";
    }
    // Post four bytes, then cut two before the unregistered SGE fails.
    char bytes[9] = {};
    butil::IOBuf data;
    ASSERT_EQ(0, data.append_user_data_with_meta(bytes, 6, [](void*) {}, 17));
    ASSERT_EQ(0, data.append_user_data(bytes + 6, 3, [](void*) {}));
    CheckSecondWrFailure(&data, ERDMAMEM);
    EXPECT_EQ(3u, data.size());
}

TEST_F(RdmaWritableTest, post_send_eagain_after_a_posted_prefix_is_fatal) {
    if (FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Mock verbs require the software RDMA environment";
    }
    char bytes[9] = {};
    butil::IOBuf data;
    ASSERT_EQ(0, data.append_user_data_with_meta(bytes, sizeof(bytes), [](void*) {}, 17));
    CheckSecondWrFailure(&data, ERDMA);
    EXPECT_EQ(1u, data.size());
}

TEST_F(RdmaWritableTest, consecutive_failures_release_unposted_blocks_only_once) {
    if (FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Mock verbs require the software RDMA environment";
    }
    const int old_max_sge = rdma::SetRdmaMaxSgeForTest(2);
    BUTIL_SCOPE_EXIT { rdma::SetRdmaMaxSgeForTest(old_max_sge); };
    _connection->_remote_recv_block_size = 4;
    _connection->_sq_window_size.store(2);
    _connection->_remote_rq_window_size.store(2);
    _context.ops.post_send = [](ibv_qp*, ibv_send_wr*, ibv_send_wr**) { return EAGAIN; };

    // Call Send() directly to verify it clears the same slot and releases each block once.
    for (int expected_error : {ERDMA, ERDMAMEM}) {
        auto block = std::make_shared<char>();
        std::weak_ptr<char> cut_block = block;
        char tail = 0;
        butil::IOBuf data;
        ASSERT_EQ(0, data.append_user_data_with_meta(
            block.get(), 1, [block](void*) { errno = EAGAIN; }, 17));
        block.reset();
        if (expected_error == ERDMAMEM) {
            ASSERT_EQ(0, data.append_user_data(&tail, 1, [](void*) {}));
        }
        _socket->_unwritten_bytes.fetch_add(data.size());
        butil::IOBuf* input = &data;
        ASSERT_EQ(-1, _connection->Send(&input, 1));
        EXPECT_EQ(expected_error, errno);
        EXPECT_EQ(0, _connection->_sq_current);
        EXPECT_TRUE(_connection->_sbuf[0].empty());
        EXPECT_TRUE(cut_block.expired());
        EXPECT_EQ(static_cast<int64_t>(data.size()), _socket->_unwritten_bytes.load());
    }
}

TEST_F(RdmaWritableTest, failed_socket_rejects_send) {
    if (FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Mock verbs require the software RDMA environment";
    }
    const int old_max_sge = rdma::SetRdmaMaxSgeForTest(1);
    BUTIL_SCOPE_EXIT { rdma::SetRdmaMaxSgeForTest(old_max_sge); };
    _connection->_remote_recv_block_size = 4;
    _connection->_sq_window_size.store(1);
    _connection->_remote_rq_window_size.store(1);

    // A writer that passed Socket::Write's initial check still has both credits.
    ASSERT_EQ(0, _socket->SetFailed(ERDMAMEM, "Previous send failed"));
    _context.ops.post_send = [](ibv_qp*, ibv_send_wr*, ibv_send_wr**) {
        ADD_FAILURE() << "Posted a WR after socket failure";
        return 0;
    };
    char byte = 'x';
    butil::IOBuf data;
    ASSERT_EQ(0, rdma::AppendRegisteredMemory(
        &data, &byte, 1, {}, {17, 0}, rdma::RdmaAccess::LOCAL_ONLY));
    butil::IOBuf* input = &data;
    errno = 0;
    ASSERT_EQ(-1, _connection->Send(&input, 1));
    EXPECT_EQ(ERDMAMEM, errno);
    EXPECT_EQ(1u, data.size());
}

TEST_F(RdmaWritableTest, send_completion_with_one_remote_credit) {
    _connection->_remote_rq_window_size.store(1, butil::memory_order_relaxed);
    const int expected =
            _socket->_epollout_butex->load(butil::memory_order_acquire);
    ASSERT_FALSE(_ep->IsWritable());

    ASSERT_EQ(0, CompleteSend(31));
    ExpectNotified(expected);
}

TEST_F(RdmaWritableTest, small_ack_with_available_sq) {
    _connection->_sq_window_size.store(31, butil::memory_order_relaxed);
    const int expected =
            _socket->_epollout_butex->load(butil::memory_order_acquire);
    ASSERT_FALSE(_ep->IsWritable());

    ASSERT_EQ(0, CompleteAck(1));
    ExpectNotified(expected);
}

TEST_F(RdmaWritableTest, small_acks_cross_old_wakeup_threshold) {
    _connection->_sq_window_size.store(31, butil::memory_order_relaxed);
    const int expected =
            _socket->_epollout_butex->load(butil::memory_order_acquire);
    ASSERT_FALSE(_ep->IsWritable());

    // Neither ACK reaches the old 125 / 8 threshold on its own.
    ASSERT_EQ(0, CompleteAck(14));
    ASSERT_EQ(0, CompleteAck(1));
    ExpectNotified(expected);
}

TEST_F(RdmaWritableTest, both_windows_recover_in_either_order) {
    for (bool send_first : {false, true}) {
        SCOPED_TRACE(send_first);
        _connection->_remote_rq_window_size.store(0, butil::memory_order_relaxed);
        _connection->_sq_window_size.store(0, butil::memory_order_relaxed);
        const int expected =
                _socket->_epollout_butex->load(butil::memory_order_acquire);
        ASSERT_FALSE(_ep->IsWritable());

        ASSERT_EQ(0, send_first ? CompleteSend(31) : CompleteAck(1));
        ASSERT_FALSE(_ep->IsWritable());
        ASSERT_EQ(expected,
                  _socket->_epollout_butex->load(butil::memory_order_relaxed));

        ASSERT_EQ(0, send_first ? CompleteAck(1) : CompleteSend(31));
        ExpectNotified(expected);
    }
}

TEST_F(RdmaWritableTest, more_credits_while_writable_do_not_notify_again) {
    _connection->_remote_rq_window_size.store(1, butil::memory_order_relaxed);
    const int before = _socket->_epollout_butex->load(butil::memory_order_acquire);
    ASSERT_FALSE(_ep->IsWritable());
    ASSERT_EQ(0, CompleteSend(31));
    ExpectNotified(before);

    const int notified = _socket->_epollout_butex->load(butil::memory_order_relaxed);
    ASSERT_EQ(0, CompleteAck(1));
    ASSERT_EQ(0, CompleteSend(31));
    EXPECT_TRUE(_ep->IsWritable());
    EXPECT_EQ(notified, _socket->_epollout_butex->load(butil::memory_order_relaxed));
}

TEST_F(RdmaWritableTest, wake_during_writable_check_returns_before_timeout) {
    struct WakeDuringCheck : rdma::RqConnection {
        using RqConnection::RqConnection;
        bool IsWritable() override {
            if (writable) {
                return true;
            }
            // The window reopens just after the writer observed it closed.
            writable = true;
            _socket->WakeAsEpollOut();
            return false;
        }
        bool writable = false;
    };
    _ep->_connection = std::make_shared<WakeDuringCheck>(_socket.get());
    auto* transport = RdmaTransportOf(_socket);
    AdapterTransport::Get(_socket.get())->handshake_session()
        ->set_phase(handshake::ESTABLISHED);

    auto* butex = _socket->_epollout_butex;
    const int before = butex->load(butil::memory_order_relaxed);
    const timespec deadline = butil::seconds_from_now(5);
    ASSERT_EQ(0, transport->WaitEpollOut(butex, false, deadline));
    EXPECT_LT(butil::gettimeofday_us(), butil::timespec_to_microseconds(deadline));
    EXPECT_EQ(before + 1, butex->load(butil::memory_order_relaxed));
}

TEST_F(RdmaWritableTest, already_failed_socket_skips_window_wait) {
    auto* transport = RdmaTransportOf(_socket);
    AdapterTransport::Get(_socket.get())->handshake_session()
        ->set_phase(handshake::ESTABLISHED);
    ASSERT_FALSE(_ep->IsWritable());
    ASSERT_EQ(0, _socket->SetFailed());

    const int64_t waits = g_vars->nwaitepollout.get_value();
    EXPECT_EQ(1, transport->WaitEpollOut(_socket->_epollout_butex, false,
                                         butil::milliseconds_from_now(0)));
    EXPECT_EQ(waits, g_vars->nwaitepollout.get_value());
}

TEST_F(RdmaWritableTest, successful_wakeup_observes_failed_socket) {
    auto* transport = RdmaTransportOf(_socket);
    AdapterTransport::Get(_socket.get())->handshake_session()
        ->set_phase(handshake::ESTABLISHED);
    ASSERT_FALSE(_ep->IsWritable());

    // Use a separate butex so SetFailed() cannot wake this writer. Once
    // butex_wake() finds a queued normal-stack bthread, its wait returns 0.
    auto* wait_butex = bthread::butex_create_checked<butil::atomic<int>>();
    ASSERT_NE(nullptr, wait_butex);
    BUTIL_SCOPE_EXIT { bthread::butex_destroy(wait_butex); };
    wait_butex->store(0, butil::memory_order_relaxed);
    const int64_t waits = g_vars->nwaitepollout.get_value();
    struct Writer {
        RdmaTransport* transport;
        butil::atomic<int>* wait_butex;
        int result;

        static void* Run(void* arg) {
            auto* self = static_cast<Writer*>(arg);
            self->result = self->transport->WaitEpollOut(
                    self->wait_butex, false, butil::seconds_from_now(10));
            return nullptr;
        }
    } writer{transport, wait_butex, -1};
    bthread_t tid;
    ASSERT_EQ(0, bthread_start_background(&tid, &BTHREAD_ATTR_NORMAL, Writer::Run, &writer));
    EXPECT_TRUE(WaitUntil([&] { return g_vars->nwaitepollout.get_value() > waits; }));
    EXPECT_EQ(0, _socket->SetFailed());
    EXPECT_TRUE(WaitUntil([&] { return bthread::butex_wake(wait_butex) == 1; }));
    ASSERT_EQ(0, bthread_join(tid, nullptr));
    EXPECT_EQ(1, writer.result);
}

static const uint32_t MELLANOX = 0x02c9;
static const uint32_t INTEL = 0x8086;
static const uint32_t ALIBABA = 0x1ded;
static const uint32_t OTHER = 0xffffff;  // e.g. rxe

TEST(RdmaConnectionTest, initialize_rc_qp_disables_remote_access) {
    auto modify_qp = rdma::IbvModifyQp;
    BUTIL_SCOPE_EXIT {
        rdma::IbvModifyQp = modify_qp;
    };
    bool called = false;
    rdma::IbvModifyQp = [](ibv_qp* qp, ibv_qp_attr* attr,
                           ibv_qp_attr_mask mask) -> int {
        *static_cast<bool*>(qp->qp_context) = true;
        EXPECT_EQ(IBV_QPS_INIT, attr->qp_state);
        EXPECT_EQ(IBV_QP_STATE | IBV_QP_PKEY_INDEX |
                  IBV_QP_PORT | IBV_QP_ACCESS_FLAGS,
                  static_cast<int>(mask));
        EXPECT_EQ(0, attr->qp_access_flags);
        return 0;
    };
    rdma::ParsedHello peer{};
    ibv_qp qp{};
    qp.qp_context = &called;
    bool use_ece = false;
    EXPECT_EQ(0, rdma::InitializeRcQp(&qp, peer, &use_ece));
    EXPECT_TRUE(called);
    EXPECT_TRUE(use_ece);
}

TEST(RdmaMtuTest, connection_activation_applies_negotiated_mtu) {
    auto modify_qp = rdma::IbvModifyQp;
    BUTIL_SCOPE_EXIT {
        rdma::IbvModifyQp = modify_qp;
    };
    rdma::IbvModifyQp = [](ibv_qp* qp, ibv_qp_attr* attr,
                           ibv_qp_attr_mask mask) -> int {
        if (attr->qp_state == IBV_QPS_RTR) {
            EXPECT_NE(0, mask & IBV_QP_PATH_MTU);
            *static_cast<ibv_mtu*>(qp->qp_context) = attr->path_mtu;
        }
        return 0;
    };
    uint32_t local_mtu = rdma::GetRdmaActiveMtu();
    uint32_t legacy_mtu = std::min(local_mtu,
                                   static_cast<uint32_t>(IBV_MTU_1024));
    struct MtuCase {
        bool server;
        uint32_t advertised;
        uint32_t expected;
    } cases[] = {
        {false, 0, legacy_mtu},
        {true, 0, legacy_mtu},
        {false, IBV_MTU_256, IBV_MTU_256},
        {true, IBV_MTU_256, IBV_MTU_256},
        {false, IBV_MTU_4096, IBV_MTU_4096},
        {true, IBV_MTU_4096, local_mtu},
    };
    for (auto test_case : cases) {
        rdma::ParsedHello peer{};
        if (test_case.advertised != 0) {
            peer.path_mtu = test_case.advertised;
        }
        ibv_mtu applied{};
        ibv_qp qp{};
        qp.qp_context = &applied;
        EXPECT_EQ(rdma::QpActivationStage::RTS,
                  rdma::ConnectRcQp(&qp, peer, test_case.server, 0, 0));
        EXPECT_EQ(test_case.expected, static_cast<uint32_t>(applied));
    }
}

TEST(RdmaInlineDataTest, inline_data_to_request) {
    // First try: the project's 236 bytes, capped at the vendor's first
    // known limit.
    EXPECT_EQ(236u, rdma::InlineDataToRequest(MELLANOX, 236, false));
    EXPECT_EQ(216u, rdma::InlineDataToRequest(INTEL, 236, false));
    EXPECT_EQ(96u, rdma::InlineDataToRequest(ALIBABA, 236, false));
    EXPECT_EQ(236u, rdma::InlineDataToRequest(OTHER, 236, false));
    EXPECT_EQ(64u, rdma::InlineDataToRequest(INTEL, 64, false));
    // After a refusal: the vendor's next smaller known limit, else 16 less.
    EXPECT_EQ(101u, rdma::InlineDataToRequest(INTEL, 216, true));
    EXPECT_EQ(48u, rdma::InlineDataToRequest(INTEL, 101, true));
    EXPECT_EQ(32u, rdma::InlineDataToRequest(INTEL, 48, true));
    EXPECT_EQ(80u, rdma::InlineDataToRequest(ALIBABA, 96, true));
    EXPECT_EQ(220u, rdma::InlineDataToRequest(MELLANOX, 236, true));
    EXPECT_EQ(220u, rdma::InlineDataToRequest(OTHER, 236, true));
    EXPECT_EQ(0u, rdma::InlineDataToRequest(OTHER, 12, true));
    EXPECT_EQ(0u, rdma::InlineDataToRequest(OTHER, 0, true));
}

// Stub for IbvCreateQp: records every inline size requested, refuses a request
// above `g_stub_limit` (every request if `g_stub_limit` < 0) with
// `g_stub_errno`, and otherwise writes back `g_stub_grant` as the granted size
// (0: the request).
static std::vector<uint32_t> g_stub_requests;
static int64_t g_stub_limit = 0;
static int g_stub_errno = EINVAL;
static uint32_t g_stub_grant = 0;
static ibv_qp g_stub_qp;

static ibv_qp* StubCreateQp(ibv_pd*, ibv_qp_init_attr* attr) {
    g_stub_requests.push_back(attr->cap.max_inline_data);
    if (g_stub_limit < 0 || attr->cap.max_inline_data > g_stub_limit) {
        errno = g_stub_errno;
        return nullptr;
    }
    if (g_stub_grant != 0) {
        attr->cap.max_inline_data = g_stub_grant;
    }
    return &g_stub_qp;
}

// Runs CreateQpWithInlineData() against the stub. Returns whether a QP was
// created. `*limit` gets the inline limit, `*err` the `errno` left behind.
// Unless `keep_cached`, forgets the inline size cached by earlier QP creations
// first.
static bool CreateWithStub(uint32_t vendor_id, int64_t device_limit,
                           int refuse_errno, uint32_t grant, uint32_t* limit,
                           int* err, bool keep_cached = false) {
    if (!keep_cached) {
        rdma::g_inline_data_request.store(UINT32_MAX);
    }
    ibv_qp* (*saved)(ibv_pd*, ibv_qp_init_attr*) = rdma::IbvCreateQp;
    rdma::IbvCreateQp = StubCreateQp;
    g_stub_requests.clear();
    g_stub_limit = device_limit;
    g_stub_errno = refuse_errno;
    g_stub_grant = grant;
    ibv_qp_init_attr attr;
    memset(&attr, 0, sizeof(attr));
    *limit = 0;
    errno = 0;
    ibv_qp* qp = rdma::CreateQpWithInlineData(NULL, &attr, vendor_id, limit);
    *err = errno;
    rdma::IbvCreateQp = saved;
    return qp != nullptr;
}

TEST(RdmaInlineDataTest, create_qp_with_inline_data) {
    uint32_t limit = 0;
    int err = 0;
    typedef std::vector<uint32_t> Sizes;

    // Mellanox: 236 accepted on the first try. A larger grant (316) is capped
    // at 236 so that the inlined WQE fits the BlueFlame buffer.
    ASSERT_TRUE(CreateWithStub(MELLANOX, 1024, EINVAL, 316, &limit, &err));
    EXPECT_EQ(Sizes({236}), g_stub_requests);
    EXPECT_EQ(236u, limit);

    // Another device keeps a larger grant (rxe grants 16 bytes per send SGE).
    ASSERT_TRUE(CreateWithStub(OTHER, 1024, EINVAL, 512, &limit, &err));
    EXPECT_EQ(Sizes({236}), g_stub_requests);
    EXPECT_EQ(512u, limit);

    // Intel irdma, whose limit is 216, 101 or 48 depending on the generation.
    ASSERT_TRUE(CreateWithStub(INTEL, 216, EINVAL, 0, &limit, &err));
    EXPECT_EQ(Sizes({216}), g_stub_requests);
    EXPECT_EQ(216u, limit);
    ASSERT_TRUE(CreateWithStub(INTEL, 101, EINVAL, 0, &limit, &err));
    EXPECT_EQ(Sizes({216, 101}), g_stub_requests);
    EXPECT_EQ(101u, limit);
    ASSERT_TRUE(CreateWithStub(INTEL, 48, EINVAL, 0, &limit, &err));
    EXPECT_EQ(Sizes({216, 101, 48}), g_stub_requests);
    EXPECT_EQ(48u, limit);

    // Alibaba erdma (96).
    ASSERT_TRUE(CreateWithStub(ALIBABA, 96, EINVAL, 0, &limit, &err));
    EXPECT_EQ(Sizes({96}), g_stub_requests);
    EXPECT_EQ(96u, limit);

    // An unknown device that takes at most 101 bytes: 16 bytes less each time.
    ASSERT_TRUE(CreateWithStub(OTHER, 101, EINVAL, 0, &limit, &err));
    EXPECT_EQ(Sizes({236, 220, 204, 188, 172, 156, 140, 124, 108, 92}),
              g_stub_requests);
    EXPECT_EQ(92u, limit);

    // A failure that is not EINVAL stops at once and leaves its `errno`.
    ASSERT_FALSE(CreateWithStub(OTHER, -1, ENOMEM, 0, &limit, &err));
    EXPECT_EQ(Sizes({236}), g_stub_requests);
    EXPECT_EQ(ENOMEM, err);

    // A device that refuses every size with EINVAL ends with a request of 0.
    ASSERT_FALSE(CreateWithStub(OTHER, -1, EINVAL, 0, &limit, &err));
    EXPECT_EQ(Sizes({236, 220, 204, 188, 172, 156, 140, 124, 108, 92, 76, 60,
                     44, 28, 12, 0}),
              g_stub_requests);
    EXPECT_EQ(EINVAL, err);
}

// Later QPs start at the inline size the last QP was created with.
TEST(RdmaInlineDataTest, create_qp_reuses_inline_size) {
    uint32_t limit = 0;
    int err = 0;
    typedef std::vector<uint32_t> Sizes;

    // The first QP on an Intel device limited to 48 bytes steps down. The next
    // asks for 48 straight away.
    ASSERT_TRUE(CreateWithStub(INTEL, 48, EINVAL, 0, &limit, &err));
    EXPECT_EQ(Sizes({216, 101, 48}), g_stub_requests);
    ASSERT_TRUE(CreateWithStub(INTEL, 48, EINVAL, 0, &limit, &err, true));
    EXPECT_EQ(Sizes({48}), g_stub_requests);
    EXPECT_EQ(48u, limit);

    // If the cached size is refused (a QP whose other attributes leave less
    // room), the step-down continues from it, and the new size is kept.
    ASSERT_TRUE(CreateWithStub(INTEL, 40, EINVAL, 0, &limit, &err, true));
    EXPECT_EQ(Sizes({48, 32}), g_stub_requests);
    EXPECT_EQ(32u, limit);
    ASSERT_TRUE(CreateWithStub(INTEL, 40, EINVAL, 0, &limit, &err, true));
    EXPECT_EQ(Sizes({32}), g_stub_requests);

    // A failure other than EINVAL leaves the cached size as it was.
    ASSERT_FALSE(CreateWithStub(INTEL, -1, ENOMEM, 0, &limit, &err, true));
    EXPECT_EQ(Sizes({32}), g_stub_requests);
    ASSERT_TRUE(CreateWithStub(INTEL, 40, EINVAL, 0, &limit, &err, true));
    EXPECT_EQ(Sizes({32}), g_stub_requests);

    // Mellanox: 236 is accepted and asked for again. The grant is still capped.
    ASSERT_TRUE(CreateWithStub(MELLANOX, 1024, EINVAL, 316, &limit, &err));
    ASSERT_TRUE(CreateWithStub(MELLANOX, 1024, EINVAL, 316, &limit, &err,
                               true));
    EXPECT_EQ(Sizes({236}), g_stub_requests);
    EXPECT_EQ(236u, limit);
    rdma::g_inline_data_request.store(UINT32_MAX);
}

TEST(RdmaProtocolTest, supported_protocols) {
    EXPECT_TRUE(rdma::SupportedByRdma("baidu_std"));
#if BRPC_WITH_FLATBUFFERS
    EXPECT_TRUE(rdma::SupportedByRdma("fb_rpc"));
#else
    EXPECT_FALSE(rdma::SupportedByRdma("fb_rpc"));
#endif
    EXPECT_FALSE(rdma::SupportedByRdma("http"));
    EXPECT_FALSE(rdma::SupportedByRdma("h2"));
    EXPECT_FALSE(rdma::SupportedByRdma("unknown_protocol"));
}

// The send-path decision of CutFromIOBufList(), which itself needs an
// initialized RDMA device.
TEST(RdmaInlineDataTest, should_post_inline) {
    const uint32_t granted = 236;
    // A message from the block pool at the granted size is inlined, one byte
    // more is not.
    EXPECT_TRUE(rdma::ShouldPostInline(true, granted, granted));
    EXPECT_FALSE(rdma::ShouldPostInline(true, granted + 1, granted));
    EXPECT_TRUE(rdma::ShouldPostInline(true, 1, granted));
    // A message in user registered memory, which may be device memory, is
    // never inlined, however small.
    EXPECT_FALSE(rdma::ShouldPostInline(false, 1, granted));
    EXPECT_FALSE(rdma::ShouldPostInline(false, granted, granted));
    // A QP granted no inline data inlines nothing.
    EXPECT_FALSE(rdma::ShouldPostInline(true, 1, 0));
}

// Poller lifecycle tests do not need any RDMA queues or hardware.
static std::atomic<int> g_poller_start_count{0};
static int g_poller_fail_at = -1;

static int StartRdmaPollerForTest(bthread_t* tid, const bthread_attr_t* attr,
                                 void* (*fn)(void*), void* arg) {
    if (g_poller_start_count.fetch_add(1) == g_poller_fail_at) {
        return EAGAIN;
    }
    return bthread_start_background(tid, attr, fn, arg);
}

class RdmaPollingTest : public ::testing::TestWithParam<int> {
protected:
    void SetUp() override {
        _saved_use_polling = rdma::FLAGS_rdma_use_polling;
        _saved_poller_num = rdma::FLAGS_rdma_poller_num;
        _saved_poller_yield = rdma::FLAGS_rdma_poller_yield;
        _saved_disable_bthread = rdma::FLAGS_rdma_disable_bthread;
        _saved_start_poller = rdma::g_start_rdma_poller_for_test;
        rdma::FLAGS_rdma_use_polling = true;
        rdma::FLAGS_rdma_poller_num = 3;
        rdma::FLAGS_rdma_poller_yield = true;
        _saved_groups.swap(rdma::RqConnection::_poller_groups);
        ResetGroups();
    }

    void TearDown() override {
        rdma::RdmaEndpoint::PollingModeRelease(BTHREAD_TAG_DEFAULT);
        rdma::g_start_rdma_poller_for_test = _saved_start_poller;
        rdma::g_before_rdma_poller_start_for_test = nullptr;
        _saved_groups.swap(rdma::RqConnection::_poller_groups);
        rdma::FLAGS_rdma_use_polling = _saved_use_polling;
        rdma::FLAGS_rdma_poller_num = _saved_poller_num;
        rdma::FLAGS_rdma_poller_yield = _saved_poller_yield;
        rdma::FLAGS_rdma_disable_bthread = _saved_disable_bthread;
    }

    void ResetGroups() {
        std::vector<rdma::RqConnection::PollerGroup> fresh(1);
        rdma::RqConnection::_poller_groups.swap(fresh);
        g_poller_start_count = 0;
        g_poller_fail_at = -1;
        _initialized = 0;
        _released = 0;
        _callbacks = 0;
        rdma::g_start_rdma_poller_for_test = StartRdmaPollerForTest;
        rdma::g_before_rdma_poller_start_for_test = nullptr;
    }

    int Initialize(const std::function<void()>& init_fn = nullptr) {
        auto callback = [this] { _callbacks.fetch_add(1); };
        auto release_fn = [this] { _released.fetch_add(1); };
        return rdma::RdmaEndpoint::PollingModeInitialize(
            BTHREAD_TAG_DEFAULT, callback, init_fn, release_fn);
    }

    void ExpectStopped() {
        const auto& group =
            rdma::RqConnection::_poller_groups[BTHREAD_TAG_DEFAULT];
        EXPECT_FALSE(group.running.load());
        for (const auto& poller : group.pollers) {
            EXPECT_EQ(INVALID_BTHREAD, poller.tid);
        }
    }

    std::atomic<int> _initialized{0};
    std::atomic<int> _released{0};
    std::atomic<int> _callbacks{0};

private:
    bool _saved_use_polling;
    int _saved_poller_num;
    bool _saved_poller_yield;
    bool _saved_disable_bthread;
    decltype(&bthread_start_background) _saved_start_poller;
    std::vector<rdma::RqConnection::PollerGroup> _saved_groups;
};

TEST_P(RdmaPollingTest, failed_creation_is_permanent) {
    for (bool disable_bthread : {false, true}) {
        SCOPED_TRACE(disable_bthread);
        ResetGroups();
        rdma::FLAGS_rdma_disable_bthread = disable_bthread;
        g_poller_fail_at = GetParam();
        auto init_fn = [this] { _initialized.fetch_add(1); };
        EXPECT_EQ(-1, Initialize(init_fn));
        EXPECT_EQ(EAGAIN, errno);
        EXPECT_EQ(GetParam() + 1, g_poller_start_count.load());
        ExpectStopped();
        EXPECT_EQ(0, _initialized.load());
        EXPECT_EQ(0, _released.load());
        EXPECT_EQ(0, _callbacks.load());
        EXPECT_EQ(rdma::RqConnection::PollerGroup::ABORTED,
                  rdma::RqConnection::_poller_groups[0].startup_result->load());

        g_poller_fail_at = -1;
        EXPECT_EQ(-1, Initialize(init_fn));
        EXPECT_EQ(EAGAIN, errno);
        rdma::RdmaEndpoint::PollingModeRelease(BTHREAD_TAG_DEFAULT);
        EXPECT_EQ(-1, Initialize(init_fn));
        EXPECT_EQ(EAGAIN, errno);
        EXPECT_EQ(GetParam() + 1, g_poller_start_count.load());
    }
}

class RdmaPollingConcurrencyTest : public RdmaPollingTest {};

TEST_F(RdmaPollingConcurrencyTest, concurrent_enable_receive_attaches_one_cq_socket) {
    rdma::FLAGS_rdma_poller_num = 1;
    // Leave the queue unconsumed so the test can inspect the registration.
    rdma::RqConnection::_poller_groups[0].state =
        rdma::RqConnection::PollerGroup::STARTED;
    SocketId sid;
    ASSERT_EQ(0, Socket::Create(SocketOptions(), &sid));
    SocketUniquePtr socket;
    ASSERT_EQ(0, Socket::Address(sid, &socket));
    BUTIL_SCOPE_EXIT { socket->SetFailed(); };
    std::weak_ptr<rdma::RqConnection> weak;
    {
        auto conn = std::make_shared<rdma::RqConnection>(socket.get());
        weak = conn;
        conn->_resource = new rdma::RdmaResource;
        BUTIL_SCOPE_EXIT { conn->Close(); };

        std::atomic<int> ready{0};
        auto enable = [&] {
            ++ready;
            while (ready.load() != 2) {
                std::this_thread::yield();
            }
            EXPECT_EQ(0, conn->EnableReceive());
        };
        std::thread peer(enable);
        enable();
        peer.join();

        auto& pollers = rdma::RqConnection::_poller_groups[0].pollers;
        const SocketId cq_id = conn->_cq_sid.load();
        ASSERT_NE(INVALID_SOCKET_ID, cq_id);
        auto& ops = pollers[butil::fmix32(cq_id) % pollers.size()].op_queue;
        rdma::RqConnection::CqSidOp op;
        ASSERT_TRUE(ops.Dequeue(op));
        EXPECT_EQ(rdma::RqConnection::CqSidOp::ADD, op.type);
        EXPECT_EQ(conn->_cq_sid.load(), op.sid);
        SocketUniquePtr cq_socket;
        ASSERT_EQ(0, Socket::Address(op.sid, &cq_socket));
        auto* context = static_cast<rdma::RqConnection::CqContext*>(cq_socket->user());
        ASSERT_NE(nullptr, context);
        EXPECT_EQ(conn, context->connection);
        EXPECT_FALSE(ops.Dequeue(op));
    }
    // A second CQ context would still own the connection after Close.
    EXPECT_TRUE(weak.expired());
}

TEST_F(RdmaPollingConcurrencyTest, initialize_waits_for_rollback_result) {
    for (bool disable_bthread : {false, true}) {
        SCOPED_TRACE(disable_bthread);
        ResetGroups();
        rdma::FLAGS_rdma_disable_bthread = disable_bthread;
        auto init_fn = [this] { _initialized.fetch_add(1); };
        g_poller_fail_at = 1;
        bthread::CountdownEvent creation_paused;
        bthread::CountdownEvent resume_creation;
        std::atomic<int> before_start_calls{0};
        rdma::g_before_rdma_poller_start_for_test = [&] {
            if (before_start_calls.fetch_add(1) == 0) {
                creation_paused.signal();
                resume_creation.wait();
            }
        };
        int rc = 0;
        int competing_rc = 0;
        int competing_errno = 0;
        std::thread initializer([&] { rc = Initialize(init_fn); });
        EXPECT_EQ(0, creation_paused.timed_wait(butil::seconds_from_now(5)));
        auto& group = rdma::RqConnection::_poller_groups[0];
        std::thread competing_initializer([&] {
            competing_rc = Initialize(init_fn);
            competing_errno = errno;
        });
        // The competing call must wait for rollback instead of returning
        // success while its poller is about to be stopped.
        ASSERT_FALSE(group.lifecycle_mutex.try_lock());
        resume_creation.signal();
        initializer.join();
        competing_initializer.join();
        EXPECT_EQ(-1, rc);
        EXPECT_EQ(-1, competing_rc);
        EXPECT_EQ(EAGAIN, competing_errno);
        EXPECT_EQ(-1, Initialize());
        EXPECT_EQ(EAGAIN, errno);
        ExpectStopped();
        EXPECT_EQ(0, _initialized.load());
        EXPECT_EQ(0, _released.load());
    }
}

TEST_F(RdmaPollingConcurrencyTest, release_waits_before_first_poller_created) {
    for (bool disable_bthread : {false, true}) {
        SCOPED_TRACE(disable_bthread);
        ResetGroups();
        rdma::FLAGS_rdma_disable_bthread = disable_bthread;
        auto init_fn = [this] { _initialized.fetch_add(1); };
        bthread::CountdownEvent creation_paused;
        bthread::CountdownEvent resume_creation;
        rdma::g_before_rdma_poller_start_for_test = [&] {
            creation_paused.signal();
            resume_creation.wait();
        };
        int rc = -1;
        std::thread initializer([&] { rc = Initialize(init_fn); });
        EXPECT_EQ(0, creation_paused.timed_wait(butil::seconds_from_now(5)));
        auto& group = rdma::RqConnection::_poller_groups[0];
        bthread::CountdownEvent releasing;
        std::thread releaser([&] {
            releasing.signal();
            rdma::RdmaEndpoint::PollingModeRelease(BTHREAD_TAG_DEFAULT);
        });
        releasing.wait();
        // Final shutdown waits behind creation even if no tid exists yet.
        ASSERT_FALSE(group.lifecycle_mutex.try_lock());
        resume_creation.signal();
        initializer.join();
        releaser.join();
        EXPECT_EQ(0, rc);
        ExpectStopped();
        EXPECT_EQ(3, _initialized.load());
        EXPECT_EQ(3, _released.load());
        EXPECT_EQ(-1, Initialize());
        EXPECT_EQ(ESHUTDOWN, errno);
    }
}

TEST_F(RdmaPollingConcurrencyTest, failed_batch_skips_callbacks) {
    rdma::FLAGS_rdma_disable_bthread = true;
    bthread::CountdownEvent poller_entered;
    bthread::CountdownEvent release_callback;
    g_poller_fail_at = 1;
    std::thread initializer([&] {
        EXPECT_EQ(-1, Initialize([&] {
            poller_entered.signal();
            release_callback.wait();
        }));
    });
    EXPECT_EQ(ETIMEDOUT,
              poller_entered.timed_wait(butil::milliseconds_from_now(100)));
    release_callback.signal();
    initializer.join();
    ExpectStopped();
    EXPECT_EQ(0, _released.load());
}

TEST_F(RdmaPollingConcurrencyTest, startup_does_not_switch_to_poller) {
    rdma::FLAGS_rdma_disable_bthread = false;
    rdma::FLAGS_rdma_poller_num = 2;
    ResetGroups();
    rdma::g_start_rdma_poller_for_test = [](bthread_t* tid,
                                            const bthread_attr_t* attr,
                                            void* (*fn)(void*), void* arg) {
        // Run the first poller immediately so it can park at the startup gate
        // before the initializer publishes success.
        if (g_poller_start_count.fetch_add(1) == 0) {
            bthread_attr_t urgent_attr = *attr | BTHREAD_NOSIGNAL;
            return bthread_start_urgent(tid, &urgent_attr, fn, arg);
        }
        return bthread_start_background(tid, attr, fn, arg);
    };

    pthread_t initializer_worker{};
    rdma::g_before_rdma_poller_start_for_test = [&] {
        if (g_poller_start_count.load() == 1) {
            // The first start may have moved the initializer to another worker.
            initializer_worker = pthread_self();
        }
    };
    std::atomic<bool> initialize_returned{false};
    std::function<void()> initialize = [&] {
        EXPECT_EQ(0, Initialize([&] {
            if (pthread_equal(pthread_self(), initializer_worker)) {
                EXPECT_TRUE(initialize_returned.load())
                    << "Startup wake switched directly to a poller";
            }
        }));
        initialize_returned.store(true);
    };
    bthread_t initializer;
    ASSERT_EQ(0, bthread_start_background(
                     &initializer, &BTHREAD_ATTR_NORMAL,
                     [](void* arg) -> void* {
                         (*static_cast<std::function<void()>*>(arg))();
                         return nullptr;
                     }, &initialize));
    EXPECT_EQ(0, bthread_join(initializer, nullptr));
    rdma::RdmaEndpoint::PollingModeRelease(BTHREAD_TAG_DEFAULT);
    ExpectStopped();
}

TEST_F(RdmaPollingTest, successful_batch_starts_once_and_releases_finally) {
    auto init_fn = [this] { _initialized.fetch_add(1); };
    ASSERT_EQ(0, Initialize(init_fn));
    ASSERT_TRUE(WaitUntil([this] { return _initialized.load() == 3; }));
    EXPECT_EQ(3, _initialized.load());
    EXPECT_EQ(0, Initialize(init_fn));
    EXPECT_EQ(3, g_poller_start_count.load());
    rdma::RdmaEndpoint::PollingModeRelease(BTHREAD_TAG_DEFAULT);
    ExpectStopped();
    EXPECT_EQ(3, _released.load());
    EXPECT_EQ(-1, Initialize(init_fn));
    EXPECT_EQ(ESHUTDOWN, errno);
    EXPECT_EQ(3, g_poller_start_count.load());
}

TEST_F(RdmaPollingTest, callbacks_can_wait_for_each_other) {
    bthread::Mutex mutex;
    bthread::ConditionVariable all_initialized;
    const int poller_count = rdma::FLAGS_rdma_poller_num;
    int arrived = 0;
    ASSERT_EQ(0, Initialize([&] {
        std::unique_lock<bthread::Mutex> lock(mutex);
        if (++arrived == poller_count) {
            all_initialized.notify_all();
        } else {
            all_initialized.wait(lock, [&] { return arrived == poller_count; });
        }
    }));
    rdma::RdmaEndpoint::PollingModeRelease(BTHREAD_TAG_DEFAULT);
    EXPECT_EQ(poller_count, arrived);
    ExpectStopped();
}

TEST_F(RdmaPollingTest, tag_lifecycles_are_independent) {
    std::vector<rdma::RqConnection::PollerGroup> groups(2);
    rdma::RqConnection::_poller_groups.swap(groups);
    // The fixture has one bthread tag; this tests RDMA group isolation.
    g_poller_fail_at = 0;
    rdma::g_start_rdma_poller_for_test = [](bthread_t* tid,
                                            const bthread_attr_t* attr,
                                            void* (*fn)(void*), void* arg) {
        if (g_poller_start_count.fetch_add(1) == g_poller_fail_at) {
            return EAGAIN;
        }
        bthread_attr_t default_attr = *attr;
        default_attr.tag = BTHREAD_TAG_DEFAULT;
        return bthread_start_background(tid, &default_attr, fn, arg);
    };
    ASSERT_EQ(-1, rdma::RdmaEndpoint::PollingModeInitialize(
                      1, nullptr, nullptr, nullptr));
    EXPECT_EQ(EAGAIN, errno);
    rdma::RdmaEndpoint::PollingModeRelease(1);
    ASSERT_EQ(0, Initialize());
    EXPECT_EQ(-1, rdma::RdmaEndpoint::PollingModeInitialize(
                      1, nullptr, nullptr, nullptr));
    EXPECT_EQ(EAGAIN, errno);
    rdma::RdmaEndpoint::PollingModeRelease(BTHREAD_TAG_DEFAULT);
    ExpectStopped();
}

TEST_F(RdmaPollingTest, release_without_initialization_is_final) {
    rdma::RdmaEndpoint::PollingModeRelease(BTHREAD_TAG_DEFAULT);
    EXPECT_EQ(-1, Initialize());
    EXPECT_EQ(ESHUTDOWN, errno);
    ExpectStopped();
}

INSTANTIATE_TEST_SUITE_P(FailureAtEachPoller, RdmaPollingTest,
                         ::testing::Values(0, 1, 2));

TEST_F(RdmaTest, channels_share_connections_only_with_the_same_transport) {
    for (const char* group : {"", "transport-signature"}) {
        Channel channels[4];
        for (int i = 0; i < 4; ++i) {
            ChannelOptions options;
            options.socket_mode = i < 2 ? SOCKET_MODE_TCP : SOCKET_MODE_RDMA;
            options.connection_group = group;
            ASSERT_EQ(0, channels[i].Init(TestEndpoint(), &options));
        }
        EXPECT_EQ(channels[0]._server_id, channels[1]._server_id);
        EXPECT_EQ(channels[2]._server_id, channels[3]._server_id);
        EXPECT_NE(channels[0]._server_id, channels[2]._server_id);
    }
}

TEST_F(RdmaTest, cq_callback_outlives_main_socket) {
    SocketOptions options;
    options.socket_mode = SOCKET_MODE_RDMA;
    SocketId main_sid;
    ASSERT_EQ(0, Socket::Create(options, &main_sid));
    SocketUniquePtr main_socket;
    ASSERT_EQ(0, Socket::Address(main_sid, &main_socket));
    SocketId cq_sid;
    ASSERT_EQ(0, Socket::Create(SocketOptions(), &cq_sid));
    SocketUniquePtr cq_socket;
    ASSERT_EQ(0, Socket::Address(cq_sid, &cq_socket));
    auto connection = std::make_shared<rdma::RqConnection>(main_socket.get());
    RdmaTransportOf(main_socket.get())->GetRdmaEp()->_connection = connection;
    cq_socket->set_user(new rdma::RqConnection::CqContext(connection));
    connection.reset();
    main_socket->SetFailed();
    main_socket.reset();
    EXPECT_NE(0, Socket::Address(main_sid, &main_socket));
    rdma::RqConnection::PollCq(cq_socket.get());
    cq_socket->SetFailed();
}

#endif  // BRPC_WITH_RDMA

int main(int argc, char* argv[]) {
    return brpc::rdma_test::RunRdmaTests(argc, argv);
}
