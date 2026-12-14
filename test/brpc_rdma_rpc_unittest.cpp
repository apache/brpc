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

#include "butil/files/temp_file.h"

DEFINE_bool(rdma_test_enable, false, "Enable tests requiring RDMA hardware.");

namespace brpc {
namespace rdma {
DECLARE_int32(rdma_memory_pool_initial_size_mb);
DECLARE_int32(rdma_memory_pool_increase_size_mb);
DECLARE_int32(rdma_rq_size);
extern int (*IbvQueryDevice)(ibv_context*, ibv_device_attr*);
extern int (*IbvQueryQp)(ibv_qp*, ibv_qp_attr*, ibv_qp_attr_mask, ibv_qp_init_attr*);
}  // namespace rdma
}  // namespace brpc

using namespace brpc;
using namespace brpc::rdma_test;

// RPC tests use the same automatic handshake selection as production.
class RdmaRpcTest : public RdmaTest {
protected:
    void SendRpcsWithConnectionType(const char* connection_type);
    void CheckPoolRecovery();
};

// Rounds, per-round RPC count and attachment sizes shared by the end-to-end
// tests below. One RPC per test leaves everything that only shows up on the
// second message untouched -- buffer reuse, an EOF read racing another writer
// of the same input stream, resource recycling.
static const int E2E_ROUND_NUM = 3;
static const int E2E_RPC_NUM = 32;
static const size_t E2E_ATTACH_SIZE[] = { 0, 4096, 128 * 1024 };

static void ShutdownClientConnection(Controller& cntl) {
    SocketUniquePtr s;
    if (Socket::Address(cntl._single_server_id, &s) == 0) {
        ::shutdown(s->fd(), SHUT_WR);
    }
}

static void SendEchoRpcsInRounds(Channel& channel) {
    for (int round = 0; round < E2E_ROUND_NUM; ++round) {
        for (size_t i = 0; i < arraysize(E2E_ATTACH_SIZE); ++i) {
            ASSERT_EQ(E2E_RPC_NUM,
                      SendEchoRpcs(channel, E2E_RPC_NUM, E2E_ATTACH_SIZE[i]))
                    << "round=" << round
                    << " attach_size=" << E2E_ATTACH_SIZE[i];
        }
    }
}

TEST_F(RdmaRpcTest, rdma_client_to_rdma_server) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 5000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(TestEndpoint(), &chan_options));
    ASSERT_NO_FATAL_FAILURE(SendEchoRpcsInRounds(channel));

    // Check the negotiated v3 data path on both ends of the connection.
    SocketUniquePtr client_socket;
    ASSERT_EQ(0, Socket::Address(channel._server_id, &client_socket));
    SocketUniquePtr server_socket = GetSocketFromServer(0);
    ASSERT_NE(nullptr, server_socket);
    for (Socket* socket : {client_socket.get(), server_socket.get()}) {
        auto* transport = RdmaTransportOf(socket);
        ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, transport);
        ASSERT_EQ(RdmaTransport::RDMA_ON, transport->_rdma_state);
        EXPECT_EQ(3, transport->_rdma_ep->_handshake_version);
        const auto& connection = transport->_rdma_ep->_connection;
        ASSERT_TRUE(connection);
        ibv_qp* qp = nullptr;
        rdma::RdmaLocalInfo info;
        connection->GetLocalInfo(&info);
        if (rdma::FLAGS_rdma_connect_srq && !rdma::FLAGS_rdma_use_polling) {
            ASSERT_TRUE(rdma::IsSrqAvailable());
        }
        if (ExpectSrqOnFirstHello() && rdma::FLAGS_rdma_accept_srq) {
            auto srq = std::dynamic_pointer_cast<rdma::SrqConnection>(connection);
            ASSERT_NE(nullptr, srq);
            qp = srq->qp();
            EXPECT_EQ(1u, info.srq_protocol);
            EXPECT_EQ(0u, info.rq_size);
            EXPECT_EQ(static_cast<uint32_t>(rdma::FLAGS_rdma_srq_window),
                      info.fc_window);
        } else {
            auto rq = std::dynamic_pointer_cast<rdma::RqConnection>(connection);
            ASSERT_NE(nullptr, rq);
            qp = rq->_resource->qp;
            if (rdma::FLAGS_rdma_use_polling) {
                EXPECT_NE(nullptr, rq->_resource->polling_cq);
                EXPECT_EQ(nullptr, rq->_resource->comp_channel);
            } else {
                EXPECT_EQ(nullptr, rq->_resource->polling_cq);
                EXPECT_NE(nullptr, rq->_resource->comp_channel);
            }
            EXPECT_EQ(0u, info.srq_protocol);
            EXPECT_GT(info.rq_size, 0u);
            EXPECT_EQ(0u, info.fc_window);
        }
        ibv_qp_attr attr{};
        ibv_qp_init_attr init{};
        ASSERT_EQ(0, rdma::IbvQueryQp(qp, &attr, IBV_QP_PATH_MTU, &init));
        EXPECT_EQ(rdma::GetRdmaActiveMtu(), static_cast<uint32_t>(attr.path_mtu));
    }

    server_socket.reset();
    StopServer();
}

TEST_F(RdmaRpcTest, exit_with_connected_static_channel) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }
    // Run in a new process that has not registered rdma::GlobalRelease() with
    // atexit() yet.
#ifdef GTEST_FLAG_SET
    GTEST_FLAG_SET(death_test_style, "threadsafe");
#else
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
#endif
    ASSERT_EXIT({
        // Constructed before rdma::GlobalRelease() is registered, so it is
        // destroyed after that function has run.
        static Channel channel;
        StartServer();
        ChannelOptions chan_options;
        chan_options.socket_mode = SOCKET_MODE_RDMA;
        chan_options.connect_timeout_ms = 500;
        chan_options.timeout_ms = 5000;
        chan_options.max_retry = 0;
        if (channel.Init(TestEndpoint(), &chan_options) != 0 ||
            SendEchoRpcs(channel, 1, 0) != 1) {
            exit(1);
        }
        {
            // exit() does not release references held by the stack.
            SocketUniquePtr s;
            if (Socket::Address(channel._server_id, &s) != 0 ||
                RdmaTransportOf(s)->_rdma_state != RdmaTransport::RDMA_ON) {
                exit(2);
            }
        }
        exit(0);
    }, ::testing::ExitedWithCode(0), "Retaining RDMA context");
}

TEST_F(RdmaRpcTest, tcp_client_to_tcp_server) {
    StartServer(false);

    Channel channel;
    ChannelOptions chan_options;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 5000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(TestEndpoint(), &chan_options));
    ASSERT_NO_FATAL_FAILURE(SendEchoRpcsInRounds(channel));

    StopServer();
}

TEST_F(RdmaRpcTest, tcp_client_to_rdma_server) {
    StartServer();

    Channel channel;
    ChannelOptions chan_options;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 5000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(TestEndpoint(), &chan_options));
    ASSERT_NO_FATAL_FAILURE(SendEchoRpcsInRounds(channel));

    StopServer();
}

TEST_F(RdmaRpcTest, rdma_client_to_tcp_server) {
    StartServer(false);

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 5000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(TestEndpoint(), &chan_options));
    ASSERT_NO_FATAL_FAILURE(SendEchoRpcsInRounds(channel));

    StopServer();
}

TEST_F(RdmaRpcTest, tcp_client_to_rdma_server_short_connection) {
    StartServer();

    Channel channel;
    ChannelOptions chan_options;
    chan_options.connect_timeout_ms = 1000;
    chan_options.timeout_ms = 10000;
    chan_options.max_retry = 0;
    chan_options.connection_type = "short";
    ASSERT_EQ(0, channel.Init(TestEndpoint(), &chan_options));
    for (int round = 0; round < 8; ++round) {
        ASSERT_EQ(E2E_RPC_NUM, SendEchoRpcs(channel, E2E_RPC_NUM, 4096))
                << "round=" << round;
    }

    StopServer();
}

// Rounds of connection churn: a race needs attempts, not one well-timed shot.
static const int CHURN_ROUND_NUM = 16;
static const int CHURN_RPC_NUM = 64;
static const size_t CHURN_ATTACH_SIZE = 32 * 1024;

TEST_F(RdmaRpcTest, rdma_server_survives_connection_churn) {
    StartServer();

    ChannelOptions chan_options;
    chan_options.connect_timeout_ms = 1000;
    chan_options.timeout_ms = 3000;
    chan_options.max_retry = 0;
    const int served_before = EchoCount().load(butil::memory_order_relaxed);
    int succeeded = 0;
    for (int round = 0; round < CHURN_ROUND_NUM; ++round) {
        // A fresh Channel per round so the Socket is dropped from the socket
        // map when the Channel dies, instead of the next round inheriting it.
        Channel channel;
        ASSERT_EQ(0, channel.Init(TestEndpoint(), &chan_options));
        // Warm up before cutting. Without this the cut of round 0 lands on a
        // connection that has not finished connecting yet, where fd() is still
        // -1 and shutdown() is a silent no-op.
        ASSERT_EQ(1, SendEchoRpcs(channel, 1, 0)) << "round=" << round;
        succeeded += SendEchoRpcs(channel, CHURN_RPC_NUM, CHURN_ATTACH_SIZE,
                                  ShutdownClientConnection,
                                  round * CHURN_RPC_NUM / CHURN_ROUND_NUM);
        ASSERT_FALSE(HasFailure()) << "round=" << round;
    }

    const int served = EchoCount().load(butil::memory_order_relaxed) -
                       served_before - CHURN_ROUND_NUM;
    LOG(INFO) << "server served " << served << " of "
              << CHURN_ROUND_NUM * CHURN_RPC_NUM << " requests during the churn, "
              << succeeded << " replies made it back";
    ASSERT_GT(served, 0);

    // The churn must leave the server able to serve a fresh connection, and
    // serve it correctly.
    Channel channel;
    ASSERT_EQ(0, channel.Init(TestEndpoint(), &chan_options));
    ASSERT_EQ(CHURN_RPC_NUM, SendEchoRpcs(channel, CHURN_RPC_NUM, CHURN_ATTACH_SIZE));

    StopServer();
}

static const int RPC_NUM = 1024;

void DumpRdmaEndpointInfo(Socket* client, Socket* server) {
    std::cout << std::endl << "client:";
    static_cast<RdmaTransport*>(client->_transport.get())->_rdma_ep->DebugInfo(std::cout, "\n");
    std::cout << std::endl << "server:";
    static_cast<RdmaTransport*>(server->_transport.get())->_rdma_ep->DebugInfo(std::cout, "\n");
}

TEST_F(RdmaRpcTest, send_rpcs_in_one_qp) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 50000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(TestEndpoint(), &chan_options));
    Controller cntl[RPC_NUM];
    test::EchoRequest req[RPC_NUM];
    test::EchoResponse res[RPC_NUM];

    LOG(INFO) << "send 0 attachment";
    for (int i = 0; i < RPC_NUM; ++i) {
        req[i].set_message(__FUNCTION__);
        google::protobuf::Closure* done = DoNothing();
        ::test::EchoService::Stub(&channel).Echo(&cntl[i], &req[i], &res[i], done);
    }
    for (int i = 0; i < RPC_NUM; ++i) {
        bthread_id_join(cntl[i].call_id());
        if (cntl[i].ErrorCode() == ERPCTIMEDOUT) {
            SocketUniquePtr s;
            ASSERT_EQ(0, Socket::Address(cntl[i]._single_server_id, &s));
            SocketUniquePtr m = GetSocketFromServer(0);
            DumpRdmaEndpointInfo(s.get(), m.get());
        }
        ASSERT_EQ(0, cntl[i].ErrorCode()) << "req[" << i << "]";
    }

    LOG(INFO) << "send 4KB attachment";
    butil::IOBuf attach;
    attach.resize(4096);
    for (int i = 0; i < RPC_NUM; ++i) {
        cntl[i].Reset();
        cntl[i].request_attachment().append(attach);
        google::protobuf::Closure* done = DoNothing();
        ::test::EchoService::Stub(&channel).Echo(&cntl[i], &req[i], &res[i], done);
    }
    for (int i = 0; i < RPC_NUM; ++i) {
        bthread_id_join(cntl[i].call_id());
        if (cntl[i].ErrorCode() == ERPCTIMEDOUT) {
            SocketUniquePtr s;
            ASSERT_EQ(0, Socket::Address(cntl[i]._single_server_id, &s));
            SocketUniquePtr m = GetSocketFromServer(0);
            DumpRdmaEndpointInfo(s.get(), m.get());
        }
        ASSERT_EQ(0, cntl[i].ErrorCode()) << "req[" << i << "]";
    }

    LOG(INFO) << "send 1MB attachment";
    attach.resize(1048576);
    for (int i = 0; i < RPC_NUM; ++i) {
        cntl[i].Reset();
        cntl[i].request_attachment().append(attach);
        google::protobuf::Closure* done = DoNothing();
        ::test::EchoService::Stub(&channel).Echo(&cntl[i], &req[i], &res[i], done);
    }
    for (int i = 0; i < RPC_NUM; ++i) {
        bthread_id_join(cntl[i].call_id());
        if (cntl[i].ErrorCode() == ERPCTIMEDOUT) {
            SocketUniquePtr s;
            ASSERT_EQ(0, Socket::Address(cntl[i]._single_server_id, &s));
            SocketUniquePtr m = GetSocketFromServer(0);
            DumpRdmaEndpointInfo(s.get(), m.get());
        }
        ASSERT_TRUE(0 == cntl[i].ErrorCode() ||
                    EOVERCROWDED == cntl[i].ErrorCode()) << "req[" << i << "] " << berror(cntl[i].ErrorCode());
    }

    SocketUniquePtr s;
    ASSERT_EQ(0, Socket::Address(cntl[0]._single_server_id, &s));
    SocketUniquePtr m = GetSocketFromServer(0);
    DumpRdmaEndpointInfo(s.get(), m.get());

    m.reset();
    StopServer();
}

TEST_F(RdmaRpcTest, send_rpc_in_many_qp) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    butil::ip_t ip;
    ASSERT_EQ(0, butil::str2ip("127.0.0.1", &ip));

    Server server[100];
    MyEchoService svc[100];
    int num = 100;
    butil::EndPoint server_eps[100];
    for (int i = 0; i < num; ++i) {
        ServerOptions options;
        options.socket_mode = SOCKET_MODE_RDMA;
        options.idle_timeout_sec = 1;
        options.max_concurrency = 0;
        options.internal_port = -1;
        server[i].AddService(&svc[i], SERVER_DOESNT_OWN_SERVICE);
        ASSERT_EQ(0, server[i].Start(0, &options));
        server_eps[i] = butil::EndPoint(ip, server[i].listen_address().port);
    }

    int port = 0;
    butil::IOBuf attach;
    attach.resize(4096);
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 10000;
    chan_options.timeout_ms = 100000;
    chan_options.max_retry = 0;
    Channel channel[RPC_NUM];
    Server* svr[RPC_NUM];
    Controller cntl[RPC_NUM];
    test::EchoRequest req[RPC_NUM];
    test::EchoResponse res[RPC_NUM];
    for (int i = 0; i < RPC_NUM; ++i) {
        svr[i] = &server[i % num];
        ASSERT_EQ(0, channel[i].Init(server_eps[(port++) % num], &chan_options));
        req[i].set_message(__FUNCTION__);
        cntl[i].request_attachment().append(attach);
        google::protobuf::Closure* done = DoNothing();
        ::test::EchoService::Stub(&channel[i]).Echo(&cntl[i], &req[i], &res[i], done);
    }
    for (int i = 0; i < RPC_NUM; ++i) {
        bthread_id_join(cntl[i].call_id());
        if (cntl[i].ErrorCode() == ERPCTIMEDOUT) {
            SocketUniquePtr s;
            EXPECT_EQ(0, Socket::Address(cntl[i]._single_server_id, &s));
            if (s && svr[i] && svr[i]->_am) {
                std::vector<SocketId> sids;
                svr[i]->_am->ListConnections(&sids);
                for (size_t j = 0; j < sids.size(); ++j) {
                    SocketUniquePtr m;
                    if (Socket::AddressFailedAsWell(sids[j], &m) == 0) {
                        DumpRdmaEndpointInfo(s.get(), m.get());
                    }
                }
            }
        }
        EXPECT_EQ(0, cntl[i].ErrorCode()) << "req[" << i << "]";
    }

    for (int i = 0; i < num; ++i) {
        server[i].Stop(0);
        server[i].Join();
    }
}

void RdmaRpcTest::SendRpcsWithConnectionType(const char* connection_type) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }
    // 1024 connections with 128 receives on both ends consume the entire
    // 2 GiB pool before RPC data. Keep the fan-out and bound each private RQ.
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_rq_size = std::min(32, rdma::FLAGS_rdma_rq_size);
    StartServer();
    BRPC_SCOPE_EXIT { StopServer(); };

    Channel channel;
    ChannelOptions options;
    options.socket_mode = SOCKET_MODE_RDMA;
    options.connect_timeout_ms = 30000;
    options.timeout_ms = 30000;
    options.max_retry = 0;
    options.connection_type = connection_type;
    ASSERT_EQ(0, channel.Init(TestEndpoint(), &options));
    ASSERT_EQ(RPC_NUM, SendEchoRpcs(channel, RPC_NUM, 4096));
}

TEST_F(RdmaRpcTest, send_rpcs_as_pooled_connection) {
    SendRpcsWithConnectionType("pooled");
}

TEST_F(RdmaRpcTest, send_rpcs_as_short_connection) {
    SendRpcsWithConnectionType("short");
}

TEST_F(RdmaRpcTest, server_stop_during_rpc) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 3000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(TestEndpoint(), &chan_options));
    Controller cntl[RPC_NUM];
    test::EchoRequest req[RPC_NUM];
    test::EchoResponse res[RPC_NUM];

    butil::IOBuf attach;
    attach.resize(4096);
    for (int i = 0; i < RPC_NUM; ++i) {
        req[i].set_message(__FUNCTION__);
        cntl[i].request_attachment().append(attach);
        google::protobuf::Closure* done = DoNothing();
        ::test::EchoService::Stub(&channel).Echo(&cntl[i], &req[i], &res[i], done);
    }

    for (int i = 0; i < RPC_NUM; ++i) {
        bthread_id_join(cntl[i].call_id());
        if (i == 0) StopServer();
        int error_code = cntl[i].ErrorCode();
        ASSERT_TRUE(error_code == 0 ||
                    error_code == EEOF ||
                    error_code == ELOGOFF ||
                    error_code == EHOSTDOWN) << "req[" << i << "]: " << error_code;
    }
}

TEST_F(RdmaRpcTest, server_close_during_rpc) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 3000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(TestEndpoint(), &chan_options));
    Controller cntl[RPC_NUM];
    test::EchoRequest req[RPC_NUM];
    test::EchoResponse res[RPC_NUM];

    butil::IOBuf attach;
    attach.resize(4096);
    for (int i = 0; i < RPC_NUM; ++i) {
        req[i].set_message(__FUNCTION__);
        cntl[i].request_attachment().append(attach);
        if (i == RPC_NUM / 2) {
            req[i].set_close_fd(true);
        }
        google::protobuf::Closure* done = DoNothing();
        ::test::EchoService::Stub(&channel).Echo(&cntl[i], &req[i], &res[i], done);
    }

    for (int i = 0; i < RPC_NUM; ++i) {
        bthread_id_join(cntl[i].call_id());
        int error_code = cntl[i].ErrorCode();
        ASSERT_TRUE(error_code == 0 ||
                    error_code == EEOF ||
                    error_code == EFAILEDSOCKET ||
                    error_code == EHOSTDOWN) << "req[" << i << "]: " << error_code;
    }

    StopServer();
}

TEST_F(RdmaRpcTest, client_close_during_rpc) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    // Keep the first RPC in flight until the client closes the socket.
    bthread::CountdownEvent received;
    bthread::CountdownEvent resume;
    _svc.before_reply = [&](const ::test::EchoRequest& req) {
        if (req.code() == 1) {
            received.signal();
            resume.wait();
        }
    };
    StartServer();
    BRPC_SCOPE_EXIT { StopServer(); };

    Channel channel;
    ChannelOptions options;
    options.socket_mode = SOCKET_MODE_RDMA;
    options.max_retry = 0;
    options.timeout_ms = 10000;
    ASSERT_EQ(0, channel.Init(TestEndpoint(), &options));
    SocketUniquePtr client;
    ASSERT_EQ(0, Socket::Address(channel._server_id, &client));

    ::test::EchoService::Stub stub(&channel);
    Controller cntl[RPC_NUM];
    test::EchoRequest req[RPC_NUM];
    test::EchoResponse res[RPC_NUM];
    butil::IOBuf attach;
    ASSERT_EQ(0, attach.resize(4096));
    for (int i = 0; i < RPC_NUM; ++i) {
        req[i].set_message(__FUNCTION__);
        req[i].set_code(i + 1);
        cntl[i].request_attachment().append(attach);
        stub.Echo(&cntl[i], &req[i], &res[i], DoNothing());
    }

    EXPECT_EQ(0, received.timed_wait(butil::seconds_from_now(5)));
    EXPECT_EQ(0, client->SetFailed(ECLOSE, "Client closed the connection"));
    resume.signal();
    for (int i = 0; i < RPC_NUM; ++i) {
        bthread_id_join(cntl[i].call_id());
        const int error = cntl[i].ErrorCode();
        // Socket::non_zero_error_code() returns EFAILEDSOCKET if observed
        // between marking the Socket failed and storing _error_code = ECLOSE.
        EXPECT_TRUE(error == 0 || error == ECLOSE ||
                    error == EFAILEDSOCKET || error == EHOSTDOWN)
            << "req[" << i << "]: " << cntl[i].ErrorText();
    }
    EXPECT_TRUE(cntl[0].ErrorCode() == ECLOSE ||
                cntl[0].ErrorCode() == EFAILEDSOCKET)
        << cntl[0].ErrorText();
}

TEST_F(RdmaRpcTest, rdma_client_close_during_rpc_repeatedly) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 1000;
    chan_options.timeout_ms = 3000;
    chan_options.max_retry = 0;
    const int served_before = EchoCount().load(butil::memory_order_relaxed);
    int succeeded = 0;
    for (int round = 0; round < CHURN_ROUND_NUM; ++round) {
        Channel channel;
        ASSERT_EQ(0, channel.Init(TestEndpoint(), &chan_options));
        // Warm up so the cut lands on an established RDMA connection.
        ASSERT_EQ(1, SendEchoRpcs(channel, 1, 0)) << "round=" << round;
        const int before_round = EchoCount().load(butil::memory_order_relaxed);
        auto cut = [round, before_round](Controller& cntl) {
            // Earlier rounds race freely with receive/parse. In the final
            // round also cover a cut after the peer has processed data. CPU
            // contention must not decide whether this case is exercised.
            if (round == CHURN_ROUND_NUM - 1) {
                EXPECT_TRUE(WaitUntil([before_round] {
                    return EchoCount().load(butil::memory_order_relaxed) >
                        before_round;
                }));
            }
            ShutdownClientConnection(cntl);
        };
        succeeded += SendEchoRpcs(channel, CHURN_RPC_NUM, CHURN_ATTACH_SIZE,
                                  cut,
                                  round * CHURN_RPC_NUM / CHURN_ROUND_NUM);
        ASSERT_FALSE(HasFailure()) << "round=" << round;
    }

    const int served = EchoCount().load(butil::memory_order_relaxed) -
                       served_before - CHURN_ROUND_NUM;
    LOG(INFO) << "server served " << served << " of "
              << CHURN_ROUND_NUM * CHURN_RPC_NUM << " requests during the churn, "
              << succeeded << " replies made it back";
    ASSERT_GT(served, 0);

    Channel channel;
    ASSERT_EQ(0, channel.Init(TestEndpoint(), &chan_options));
    ASSERT_EQ(CHURN_RPC_NUM, SendEchoRpcs(channel, CHURN_RPC_NUM, CHURN_ATTACH_SIZE));

    StopServer();
}

TEST_F(RdmaRpcTest, private_rq_verbs_error_handling) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    // An untracked WR is valid only for this private-RQ error test. SRQ tests
    // inject the status of a tracked CQE in
    // `RdmaSrqPostTest.connection_errors_do_not_block_shared_worker`, which also
    // checks that the shared worker survives the connection-local error.
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = false;
    StartServer();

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
    // The QP below only exists once the handshake is over.
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, RdmaTransportOf(s));
    ibv_send_wr wr;
    memset(&wr, 0, sizeof(wr));
    ibv_sge sge;
    void* buf = malloc(8192);
    sge.addr = (uint64_t)buf;
    sge.length = 8192;
    sge.lkey = 1;  // incorrect lkey
    wr.sg_list = &sge;
    wr.num_sge = 1;
    ibv_send_wr* bad = nullptr;
    auto rdma_transport = RdmaTransportOf(s);
    auto connection = rdma_transport->_rdma_ep->_connection;
    auto rq = std::dynamic_pointer_cast<rdma::RqConnection>(connection);
    ASSERT_TRUE(rq);
    ibv_post_send(rq->_resource->qp, &wr, &bad);
    bthread_id_join(cntl.call_id());
    ASSERT_EQ(ERDMA, cntl.ErrorCode());
    free(buf);

    StopServer();
}

static std::string ServerListUrl(butil::TempFile* server_list) {
    EXPECT_EQ(0, server_list->save(butil::endpoint2str(TestEndpoint()).c_str()));
    return std::string("File://") + server_list->fname();
}

TEST_F(RdmaRpcTest, rdma_use_parallel_channel) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    butil::TempFile server_list;
    std::string naming_url = ServerListUrl(&server_list);
    const size_t NCHANS = 8;
    Channel subchans[NCHANS];
    ParallelChannel channel;
    ChannelOptions opts;
    opts.socket_mode = SOCKET_MODE_RDMA;
    for (size_t i = 0; i < NCHANS; ++i) {
        ASSERT_EQ(0, subchans[i].Init(naming_url.c_str(), "rR", &opts));
        ASSERT_EQ(0, channel.AddChannel(
                    &subchans[i], DOESNT_OWN_CHANNEL,
                    nullptr, nullptr));
    }
    ASSERT_EQ(0, channel.Init(nullptr));

    Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(__FUNCTION__);
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, nullptr);

    ASSERT_EQ(0, cntl.ErrorCode());
    ASSERT_EQ(NCHANS, (size_t)cntl.sub_count());

    StopServer();
}

TEST_F(RdmaRpcTest, rdma_use_selective_channel) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    butil::TempFile server_list;
    std::string naming_url = ServerListUrl(&server_list);
    const size_t NCHANS = 8;
    SelectiveChannel channel;
    ChannelOptions opts;
    opts.socket_mode = SOCKET_MODE_RDMA;
    ASSERT_EQ(0, channel.Init("rr", &opts));
    for (size_t i = 0; i < NCHANS; ++i) {
        Channel* subchan = new Channel;
        ASSERT_EQ(0, subchan->Init(naming_url.c_str(), "rR", &opts));
        ASSERT_EQ(0, channel.AddChannel(subchan, nullptr));
    }

    Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(__FUNCTION__);
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, nullptr);

    ASSERT_EQ(0, cntl.ErrorCode()) << cntl.ErrorText();
    ASSERT_EQ(1, cntl.sub_count());

    StopServer();
}

TEST_F(RdmaRpcTest, send_rpcs_with_user_defined_iobuf) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }

    StartServer();

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 5000;
    chan_options.timeout_ms = 15000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(TestEndpoint(), &chan_options));
    Controller cntl[RPC_NUM];
    test::EchoRequest req[RPC_NUM];
    test::EchoResponse res[RPC_NUM];

    butil::IOBuf attach;
    void* data = malloc(4096);
    ASSERT_NE(nullptr, data);
    ASSERT_EQ(0u, rdma::GetLKey(data));
    ASSERT_EQ(0, attach.append_user_data(data, 4096, nullptr));
    req[0].set_message(__FUNCTION__);
    cntl[0].request_attachment().append(attach);
    google::protobuf::Closure* done = DoNothing();
    ::test::EchoService::Stub(&channel).Echo(&cntl[0], &req[0], &res[0], done);
    bthread_id_join(cntl[0].call_id());
    ASSERT_EQ(ERDMAMEM, cntl[0].ErrorCode());
    attach.clear();
    sleep(2);  // wait for client recover from EHOSTDOWN
    cntl[0].Reset();

    size_t rpc_num = RPC_NUM;
    ibv_device_attr attr = {};
    if (rdma::IbvQueryDevice(rdma::GetRdmaContext(), &attr) == 0 &&
        attr.max_mr > 0) {
        // Each RPC registers 2 user MRs concurrently alongside pool MRs
        // (e.g., Soft-RoCE defaults to RXE_MAX_MR = 2048).
        rpc_num = std::min<size_t>(
            rpc_num, std::max<size_t>(1, static_cast<size_t>(attr.max_mr) / 4));
    }
    ASSERT_GT(rpc_num, 0u);

    std::vector<char*> mr(2 * rpc_num, nullptr);
    auto released = std::make_shared<butil::atomic<int>>(0);
    for (size_t i = 0; i < rpc_num; ++i) {
        for (size_t part = 0; part < 2; ++part) {
            const size_t index = 2 * i + part;
            mr[index] = static_cast<char*>(malloc(4096));
            ASSERT_NE(nullptr, mr[index]);
            memset(mr[index], i % 100, 4096);
            char* base = mr[index];
            auto release = [base, released](void*) {
                rdma::ReleaseRegisteredMemory(base, [released](void* p) {
                    free(p);
                    released->fetch_add(1, butil::memory_order_release);
                });
            };
            // Send one legacy and one tagged subrange in each RPC.
            auto& attachment = cntl[i].request_attachment();
            if (part == 0) {
                const uint32_t lkey = rdma::RegisterMemoryForRdma(base, 4096);
                ASSERT_NE(0u, lkey);
                ASSERT_EQ(0, attachment.append_user_data_with_meta(
                    base + i, 4096 - i, release, lkey));
            } else {
                rdma::MemoryRegistration keys;
                const auto access = rdma::RdmaAccess::LOCAL_ONLY;
                ASSERT_EQ(0, rdma::RegisterMemoryForRdma(base, 4096, access, &keys));
                ASSERT_EQ(0, rdma::AppendRegisteredMemory(
                    &attachment, base + i, 4096 - i, release, keys, access));
            }
        }
        req[i].set_message(__FUNCTION__);
        google::protobuf::Closure* done = DoNothing();
        ::test::EchoService::Stub(&channel).Echo(&cntl[i], &req[i], &res[i], done);
    }
    for (size_t i = 0; i < rpc_num; ++i) {
        bthread_id_join(cntl[i].call_id());
        ASSERT_EQ(0, cntl[i].ErrorCode()) << "req[" << i << "]";
        ASSERT_EQ(2 * (4096 - i), cntl[i].response_attachment().size());
        char tmp[8192];
        cntl[i].response_attachment().copy_to(tmp, 2 * (4096 - i));
        ASSERT_EQ(0, memcmp(mr[2 * i] + i, tmp, 4096 - i));
        ASSERT_EQ(0, memcmp(mr[2 * i + 1] + i, tmp + 4096 - i, 4096 - i));
        cntl[i].request_attachment().clear();
    }

    // The last SEND referencing user data must complete even if the connection
    // stays idle. Keep the connection open while checking that all MRs retire.
    EXPECT_TRUE(WaitUntil([&] {
        return released->load(butil::memory_order_acquire) ==
               static_cast<int>(2 * rpc_num);
    }));
    for (char* base : mr) {
        EXPECT_EQ(0u, rdma::GetLKey(base));
    }
    StopServer();
}

void RdmaRpcTest::CheckPoolRecovery() {
    rdma::FLAGS_rdma_memory_pool_initial_size_mb = 32;
    rdma::FLAGS_rdma_memory_pool_increase_size_mb = 32;
    StartServer();

    Channel channel;
    ChannelOptions options;
    options.socket_mode = SOCKET_MODE_RDMA;
    options.max_retry = 0;
    options.timeout_ms = 5000;
    ASSERT_EQ(0, channel.Init(TestEndpoint(), &options));
    ASSERT_EQ(1, SendEchoRpcs(channel, 1, 4096));

    {
        butil::IOBuf held;
        ASSERT_EQ(-1, held.resize(128 * 1024 * 1024));
        ASSERT_FALSE(held.empty());
        // Use the blocks already allocated for large attachments. Once they
        // run out, submit the remaining calls without an attachment.
        ::test::EchoService::Stub stub(&channel);
        Controller cntl[RPC_NUM];
        test::EchoRequest req[RPC_NUM];
        test::EchoResponse res[RPC_NUM];
        for (int i = 0; i < RPC_NUM; ++i) {
            req[i].set_message(__FUNCTION__);
            held.cutn(&cntl[i].request_attachment(), 8 * 1024 * 1024);
            stub.Echo(&cntl[i], &req[i], &res[i], DoNothing());
        }
        // Calls may fail under pressure, but all must complete.
        for (auto& call : cntl) {
            bthread_id_join(call.call_id());
        }
    }
    // A failed receive-buffer refill can force the channel to reconnect.
    ASSERT_TRUE(WaitUntil([&] { return SendEchoRpcs(channel, 1, 4096) == 1; }));
    StopServer();
}

TEST_F(RdmaRpcTest, try_memory_pool_empty) {
    if (!FLAGS_rdma_test_enable) {
        GTEST_SKIP() << "Enable RDMA hardware tests with --rdma_test_enable";
    }
    // Re-exec so the process-wide pool size is independent of test order.
#ifdef GTEST_FLAG_SET
    GTEST_FLAG_SET(death_test_style, "threadsafe");
#else
    ::testing::GTEST_FLAG(death_test_style) = "threadsafe";
#endif
    ASSERT_EXIT({
        CheckPoolRecovery();
        _exit(HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

#endif  // BRPC_WITH_RDMA

int main(int argc, char* argv[]) {
    return brpc::rdma_test::RunRdmaTests(argc, argv);
}
