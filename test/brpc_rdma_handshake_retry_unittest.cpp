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

DEFINE_bool(rdma_test_enable, false, "Enable tests requiring RDMA hardware.");

namespace brpc {
DECLARE_int32(connect_timeout_as_unreachable);
namespace rdma {
DECLARE_int32(rdma_client_handshake_version);
DECLARE_int32(rdma_srq_inline_size);
extern butil::atomic<bool> g_fail_srq_bringup_for_test;
}  // namespace rdma
}  // namespace brpc

using namespace brpc;
using namespace brpc::rdma_test;

// A raw peer can reject v3 exactly as an old server would, without adding a
// server-side version flag or requiring RDMA hardware.
class RdmaHandshakeRetryTest : public RdmaTest {
protected:
    RdmaHandshakeRetryTest() : _started(false) {}

    void SetUp() override {
        ListenOnLoopback(&_listener);
    }

    void TearDown() override {
        if (_socket && !_socket->Failed()) {
            _socket->SetFailed(ECANCELED, "Handshake test finished");
        }
        if (_started) {
            bthread_id_join(_cntl.call_id());
        }
        RdmaTest::TearDown();
    }

    void StartRpc(int connect_timeout_ms = 2000) {
        ChannelOptions options;
        options.socket_mode = SOCKET_MODE_RDMA;
        options.connection_type = CONNECTION_TYPE_SINGLE;
        options.connect_timeout_ms = connect_timeout_ms;
        options.timeout_ms = 5000;
        options.max_retry = 0;
        ASSERT_EQ(0, _channel.Init(TestEndpoint(), &options));
        _req.set_message("handshake retry");
        _started = true;
        test::EchoService::Stub(&_channel).Echo(&_cntl, &_req, &_res, DoNothing());
        ASSERT_EQ(0, Socket::Address(_cntl._single_server_id, &_socket));
    }

    int AcceptPeer() {
        return brpc::rdma_test::AcceptPeer(_listener);
    }

    // The client already targets the synthetic listener. Start the real
    // server on that port before triggering the handshake retry.
    void StartServerForRetry() {
        const int port = TestEndpoint().port;
        ASSERT_GT(port, 0);
        _listener.reset(-1);
        StartServerOnPort(port);
    }

    void ExpectNoConnection() {
        pollfd pfd = {_listener, POLLIN, 0};
        ASSERT_EQ(0, poll(&pfd, 1, 0));
    }

    void ReplyV2(int fd, bool use_rdma) {
        rdma::v2_wire::HelloMessage hello{};
        hello.msg_len = rdma::HELLO_V2_MSG_LEN_MIN;
        hello.hello_ver = use_rdma ? rdma::HELLO_V2_VERSION : 0;
        hello.impl_ver = rdma::IMPL_V2_VERSION;
        hello.block_size = 8192;
        hello.sq_size = 16;
        hello.rq_size = 16;
        hello.gid = rdma::GetRdmaGid();
        char packet[rdma::HELLO_V2_MSG_LEN_MIN];
        memcpy(packet, "RDMA", 4);
        hello.Serialize(packet + 4);
        ASSERT_TRUE(WriteAll(fd, packet, sizeof(packet)));
    }

    void ReadAck(int fd, bool use_rdma) {
        uint32_t ack_be;
        ASSERT_TRUE(ReadAll(fd, &ack_be, sizeof(ack_be)));
        ASSERT_EQ(use_rdma ? rdma::HELLO_ACK_RDMA_OK : 0,
                  butil::NetToHost32(ack_be));
    }

    // Complete the queued RPC over TCP after an unnegotiable v2/v3 hello.
    // Reading its request proves the retry retained the original WriteRequest.
    void CompleteRpc(int fd) {
        uint32_t header[3];
        ASSERT_TRUE(ReadAll(fd, header, sizeof(header)));
        ASSERT_EQ(0, memcmp(header, "PRPC", 4));
        uint32_t body_size = butil::NetToHost32(header[1]);
        uint32_t meta_size = butil::NetToHost32(header[2]);
        ASSERT_LE(meta_size, body_size);
        ASSERT_GT(body_size, 0u);
        ASSERT_LT(body_size, 1024u * 1024u);
        std::string body(body_size, '\0');
        ASSERT_TRUE(ReadAll(fd, &body[0], body.size()));
        policy::RpcMeta request_meta;
        ASSERT_TRUE(request_meta.ParseFromArray(body.data(), meta_size));
        test::EchoRequest request;
        ASSERT_TRUE(request.ParseFromArray(body.data() + meta_size,
                                           body_size - meta_size));
        ASSERT_EQ(_req.message(), request.message());

        policy::RpcMeta response_meta;
        response_meta.set_correlation_id(request_meta.correlation_id());
        response_meta.mutable_response()->set_error_code(0);
        test::EchoResponse response;
        response.set_message(request.message());
        std::string meta = response_meta.SerializeAsString();
        std::string payload = response.SerializeAsString();
        header[1] = butil::HostToNet32(meta.size() + payload.size());
        header[2] = butil::HostToNet32(meta.size());
        ASSERT_TRUE(WriteAll(fd, header, sizeof(header)));
        ASSERT_TRUE(WriteAll(fd, meta.data(), meta.size()));
        ASSERT_TRUE(WriteAll(fd, payload.data(), payload.size()));
        bthread_id_join(_cntl.call_id());
        ASSERT_FALSE(_cntl.Failed()) << _cntl.ErrorText();
        ASSERT_EQ(_req.message(), _res.message());
        ASSERT_EQ(0, _cntl.retried_count());
    }

    void CheckEstablishedPrivateRq(int version) {
        auto* client = RdmaTransportOf(_socket);
        ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, client);
        auto peer = WaitForServerSocket(_socket->id());
        ASSERT_NE(nullptr, peer);
        auto* server = RdmaTransportOf(peer);
        ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, server);
        for (auto* transport : {client, server}) {
            auto* ep = transport->GetRdmaEp();
            EXPECT_EQ(version, ep->_handshake_version);
            EXPECT_EQ(rdma::RdmaQueueMode::PRIVATE_RQ, ep->_queue_mode);
        }
        if (FLAGS_rdma_test_enable) {
            bthread_id_join(_cntl.call_id());
            ASSERT_FALSE(_cntl.Failed()) << _cntl.ErrorText();
            EXPECT_EQ("MyEchoService", _res.message());
        }
    }

    void ExchangeSrqHello(const rdma::RdmaHello& reply, int fd) {
        ASSERT_NO_FATAL_FAILURE(ReadHello(fd, 3, true));
        std::string packet = MakeV3Packet(reply);
        ASSERT_TRUE(WriteAll(fd, packet.data(), packet.size()));
        ASSERT_NO_FATAL_FAILURE(ReadAck(fd, false));
    }

    void CheckServerSrqFallback(bool accept_srq);

    void CheckPrivateRetryAfterV3Reply(const rdma::RdmaHello& reply) {
        if (rdma::FLAGS_rdma_use_polling) {
            GTEST_SKIP() << "The first hello must offer an SRQ";
        }
        GFLAGS_NAMESPACE::FlagSaver flags;
        rdma::FLAGS_rdma_connect_srq = true;
        ASSERT_NO_FATAL_FAILURE(StartRpc());
        butil::fd_guard first(AcceptPeer());
        ASSERT_GE(first, 0);
        ASSERT_NO_FATAL_FAILURE(StartServerForRetry());
        ASSERT_NO_FATAL_FAILURE(ExchangeSrqHello(reply, first));
        ASSERT_NO_FATAL_FAILURE(CheckEstablishedPrivateRq(3));
    }

    void CheckPooledTimeoutConversion(bool retry_v2) {
        GFLAGS_NAMESPACE::FlagSaver saved_flags;
        FLAGS_connect_timeout_as_unreachable = 2;
        Channel channel;
        ChannelOptions options;
        options.socket_mode = SOCKET_MODE_RDMA;
        options.connection_type = CONNECTION_TYPE_POOLED;
        options.connect_timeout_ms = 500;
        options.timeout_ms = 5000;
        options.max_retry = 0;
        ASSERT_EQ(0, channel.Init(TestEndpoint(), &options));
        SocketUniquePtr main_socket;
        for (int i = 0; i < 2; ++i) {
            Controller cntl;
            test::EchoRequest req;
            test::EchoResponse res;
            req.set_message("pooled handshake timeout");
            test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, DoNothing());
            auto join_rpc = butil::MakeScopeGuard([&cntl] {
                bthread_id_join(cntl.call_id());
            });
            if (!main_socket) {
                ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &main_socket));
            }
            butil::fd_guard peer(AcceptPeer());
            ASSERT_GE(peer, 0);
            ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3));
            if (retry_v2) {
                peer.reset(-1);
                peer.reset(AcceptPeer());
                ASSERT_GE(peer, 0);
                ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 2));
            }
            // Leave the hello unanswered until the original connect deadline.
            bthread_id_join(cntl.call_id());
            EXPECT_EQ(i == 0 ? ETIMEDOUT : ENETUNREACH, cntl.ErrorCode());
            EXPECT_EQ(i != 0, main_socket->Failed());
            EXPECT_EQ(0, cntl.retried_count());
        }
    }

    bool _started;
    butil::fd_guard _listener;
    Channel _channel;
    Controller _cntl;
    test::EchoRequest _req;
    test::EchoResponse _res;
    SocketUniquePtr _socket;
};

TEST_F(RdmaHandshakeRetryTest, eof_retries_v2_rdma) {
    ASSERT_NO_FATAL_FAILURE(StartRpc());
    butil::fd_guard first(AcceptPeer());
    ASSERT_GE(first, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(first, 3));
    first.reset(-1);

    butil::fd_guard second(AcceptPeer());
    ASSERT_GE(second, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(second, 2));
    ASSERT_NO_FATAL_FAILURE(ReplyV2(second, true));
    ASSERT_NO_FATAL_FAILURE(ReadAck(second, true));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, RdmaTransportOf(_socket));
    EXPECT_EQ(2, RdmaTransportOf(_socket)->_rdma_ep->_handshake_version);
    EXPECT_FALSE(RdmaTransportOf(_socket)->_rdma_ep->_outgoing_ece.has_value());
    EXPECT_FALSE(_socket->Failed());
}

TEST_F(RdmaHandshakeRetryTest, srq_client_retries_v2_with_a_dedicated_rq) {
    if (rdma::FLAGS_rdma_use_polling) {
        GTEST_SKIP() << "The first hello must offer an SRQ";
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = true;
    rdma::FLAGS_rdma_accept_srq = false;
    ASSERT_NO_FATAL_FAILURE(StartRpc());
    butil::fd_guard first(AcceptPeer());
    ASSERT_GE(first, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(first, 3));

    // Close the first connection only once the server can accept the v2 retry.
    ASSERT_NO_FATAL_FAILURE(StartServerForRetry());
    first.reset(-1);
    ASSERT_NO_FATAL_FAILURE(CheckEstablishedPrivateRq(2));
}

TEST_F(RdmaHandshakeRetryTest, reset_retries_v2_and_completes_rpc) {
    ASSERT_NO_FATAL_FAILURE(StartRpc());
    butil::fd_guard first(AcceptPeer());
    ASSERT_GE(first, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(first, 3));
    linger reset = {1, 0};
    ASSERT_EQ(0, setsockopt(first, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)));
    first.reset(-1);

    butil::fd_guard second(AcceptPeer());
    ASSERT_GE(second, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(second, 2));
    ASSERT_NO_FATAL_FAILURE(ReplyV2(second, false));
    ASSERT_NO_FATAL_FAILURE(ReadAck(second, false));
    ASSERT_NO_FATAL_FAILURE(CompleteRpc(second));
    EXPECT_EQ(2, RdmaTransportOf(_socket)->_rdma_ep->_handshake_version);
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, v2_reply_retries_on_new_connection) {
    ASSERT_NO_FATAL_FAILURE(StartRpc());
    butil::fd_guard first(AcceptPeer());
    ASSERT_GE(first, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(first, 3));
    ASSERT_NO_FATAL_FAILURE(ReplyV2(first, false));

    butil::fd_guard second(AcceptPeer());
    ASSERT_GE(second, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(second, 2));
    ASSERT_NO_FATAL_FAILURE(ReplyV2(second, false));
    ASSERT_NO_FATAL_FAILURE(ReadAck(second, false));
    ASSERT_NO_FATAL_FAILURE(CompleteRpc(second));
}

TEST_F(RdmaHandshakeRetryTest, v3_reply_establishes_without_retry) {
    if (!rdma::g_skip_rdma_init) {
        GTEST_SKIP() << "Synthetic hello has no peer QP for a hardware handshake";
    }
    ASSERT_NO_FATAL_FAILURE(StartRpc());
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3));
    auto reply = MakeValidV3Hello();
    reply.set_declined(false);
    std::string packet = MakeV3Packet(reply);
    ASSERT_TRUE(WriteAll(peer, packet.data(), packet.size()));
    ASSERT_NO_FATAL_FAILURE(ReadAck(peer, true));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, RdmaTransportOf(_socket));
    EXPECT_EQ(3, RdmaTransportOf(_socket)->_rdma_ep->_handshake_version);
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, deprecated_version_flag_does_not_select_v2) {
    if (!rdma::g_skip_rdma_init) {
        GTEST_SKIP() << "Synthetic hello has no peer QP for a hardware handshake";
    }
    GFLAGS_NAMESPACE::FlagSaver saved_flags;
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "rdma_client_handshake_version", "2").empty());
    ASSERT_EQ(2, rdma::FLAGS_rdma_client_handshake_version);
    ASSERT_NO_FATAL_FAILURE(StartRpc());
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3));
    std::string packet = MakeV3Packet(MakeValidV3Hello());
    ASSERT_TRUE(WriteAll(peer, packet.data(), packet.size()));
    ASSERT_NO_FATAL_FAILURE(ReadAck(peer, true));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, RdmaTransportOf(_socket));
    EXPECT_EQ(3, RdmaTransportOf(_socket)->_rdma_ep->_handshake_version);
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, invalid_v3_parameters_do_not_retry) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = true;
    ASSERT_NO_FATAL_FAILURE(StartRpc());
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3));
    rdma::RdmaHello hello = MakeValidV3Hello();
    hello.set_block_size(0);
    std::string packet = MakeV3Packet(hello);
    ASSERT_TRUE(WriteAll(peer, packet.data(), packet.size()));
    ASSERT_NO_FATAL_FAILURE(ReadAck(peer, false));
    ASSERT_NO_FATAL_FAILURE(CompleteRpc(peer));
    EXPECT_EQ(3, RdmaTransportOf(_socket)->_rdma_ep->_handshake_version);
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, srq_client_retries_v3_private_rq_if_peer_omits_srq) {
    auto reply = MakeValidV3Hello();
    reply.set_qp_num(1);
    CheckPrivateRetryAfterV3Reply(reply);
}

TEST_F(RdmaHandshakeRetryTest, srq_client_retries_private_rq_after_early_v3_refusal) {
    // Early v3 servers returned private parameters with QPN zero and no refusal flag.
    CheckPrivateRetryAfterV3Reply(MakeValidV3Hello());
}

TEST_F(RdmaHandshakeRetryTest, explicit_v3_refusal_takes_precedence_over_valid_srq_parameters) {
    auto reply = MakeValidV3Hello();
    reply.set_qp_num(1);
    reply.set_srq_protocol(1);
    reply.set_rq_size(0);
    reply.set_fc_window(32);
    reply.set_declined(true);
    CheckPrivateRetryAfterV3Reply(reply);
}

TEST_F(RdmaHandshakeRetryTest, invalid_srq_options_send_private_hello_on_original_fd) {
    if (!rdma::g_skip_rdma_init) {
        GTEST_SKIP() << "Uses per-test startup options and simulated QP activation";
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = true;
    rdma::FLAGS_rdma_srq_workers = 0;
    ASSERT_NO_FATAL_FAILURE(StartRpc());
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3, false));
    std::string packet = MakeV3Packet(MakeValidV3Hello());
    ASSERT_TRUE(WriteAll(peer, packet.data(), packet.size()));
    ASSERT_NO_FATAL_FAILURE(ReadAck(peer, true));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::ESTABLISHED, RdmaTransportOf(_socket));
    EXPECT_EQ(rdma::RdmaQueueMode::PRIVATE_RQ, RdmaTransportOf(_socket)->_rdma_ep->_queue_mode);
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

namespace {
decltype(rdma::IbvCreateQp) g_real_create_qp;
butil::atomic<int> g_srq_qp_attempts{0};

ibv_qp* RefuseSecondSrqQp(ibv_pd* pd, ibv_qp_init_attr* attr) {
    if (attr->srq != nullptr && g_srq_qp_attempts.fetch_add(1) != 0) {
        errno = ENOMEM;
        return nullptr;
    }
    return g_real_create_qp(pd, attr);
}
}  // namespace

void RdmaHandshakeRetryTest::CheckServerSrqFallback(bool accept_srq) {
    if (!FLAGS_rdma_test_enable || rdma::FLAGS_rdma_use_polling) {
        GTEST_SKIP() << "Requires event-mode RDMA hardware";
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = true;
    // One create call per endpoint, including on devices that refuse inline data.
    rdma::FLAGS_rdma_srq_inline_size = 0;
    _listener.reset(-1);
    StartServer();
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "rdma_accept_srq", accept_srq ? "true" : "false").empty());
    g_srq_qp_attempts.store(0);
    g_real_create_qp = rdma::IbvCreateQp;
    rdma::IbvCreateQp = RefuseSecondSrqQp;
    auto restore = butil::MakeScopeGuard([] { rdma::IbvCreateQp = g_real_create_qp; });

    int served_before = EchoCount().load(butil::memory_order_relaxed);
    ASSERT_NO_FATAL_FAILURE(StartRpc());
    bthread_id_join(_cntl.call_id());
    ASSERT_FALSE(_cntl.Failed()) << _cntl.ErrorText();
    EXPECT_EQ(0, _cntl.retried_count());
    EXPECT_EQ(served_before + 1, EchoCount().load(butil::memory_order_relaxed));
    // Only the outgoing QP is created when the server declines SRQ by policy.
    EXPECT_EQ(accept_srq ? 2 : 1, g_srq_qp_attempts.load());
    ASSERT_NO_FATAL_FAILURE(CheckEstablishedPrivateRq(3));
}

TEST_F(RdmaHandshakeRetryTest, server_srq_qp_failure_completes_rpc_over_private_rq) {
    CheckServerSrqFallback(true);
}

TEST_F(RdmaHandshakeRetryTest, server_declines_srq_before_creating_an_srq_qp) {
    CheckServerSrqFallback(false);
}

TEST_F(RdmaHandshakeRetryTest, rejected_srq_retries_private_once_then_completes_rpc_over_tcp) {
    if (rdma::FLAGS_rdma_use_polling) {
        GTEST_SKIP() << "The first hello must offer an SRQ";
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = true;
    ASSERT_NO_FATAL_FAILURE(StartRpc());
    butil::fd_guard first(AcceptPeer());
    ASSERT_GE(first, 0);
    int64_t deadline_us = _socket->_connect_deadline_us;
    auto refusal = MakeV3Refusal();
    refusal.clear_declined();  // All-zero refusal from an older v3 server.
    ASSERT_NO_FATAL_FAILURE(ExchangeSrqHello(refusal, first));

    butil::fd_guard second(AcceptPeer());
    ASSERT_GE(second, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(second, 3, false));
    EXPECT_EQ(deadline_us, _socket->_connect_deadline_us);
    std::string packet = MakeV3Packet(refusal);
    ASSERT_TRUE(WriteAll(second, packet.data(), packet.size()));
    ASSERT_NO_FATAL_FAILURE(ReadAck(second, false));
    ASSERT_NO_FATAL_FAILURE(CompleteRpc(second));
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FALLBACK_TCP, RdmaTransportOf(_socket));
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, polling_sends_private_hello_when_client_prefers_srq) {
    if (!rdma::FLAGS_rdma_use_polling) {
        GTEST_SKIP() << "Requires polling mode";
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = true;
    ASSERT_NO_FATAL_FAILURE(StartRpc());
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3, false));
    std::string packet = MakeV3Packet(MakeV3Refusal());
    ASSERT_TRUE(WriteAll(peer, packet.data(), packet.size()));
    ASSERT_NO_FATAL_FAILURE(ReadAck(peer, false));
    ASSERT_NO_FATAL_FAILURE(CompleteRpc(peer));
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, private_allocation_failure_keeps_acknowledged_tcp_connection) {
    if (!rdma::g_skip_rdma_init || rdma::FLAGS_rdma_use_polling) {
        GTEST_SKIP() << "Requires a simulated event-mode SRQ";
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = true;
    ASSERT_NO_FATAL_FAILURE(StartRpc());
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3, true));

    bool saved = rdma::g_fail_resource_alloc_for_test.exchange(true);
    auto restore = butil::MakeScopeGuard([saved] {
        rdma::g_fail_resource_alloc_for_test = saved;
    });
    std::string packet = MakeV3Packet(MakeV3Refusal());
    ASSERT_TRUE(WriteAll(peer, packet.data(), packet.size()));
    ASSERT_NO_FATAL_FAILURE(ReadAck(peer, false));
    ASSERT_NO_FATAL_FAILURE(CompleteRpc(peer));
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, private_retry_eof_after_srq_bringup_failure_finishes_rpc) {
    if (!rdma::g_skip_rdma_init || rdma::FLAGS_rdma_use_polling) {
        GTEST_SKIP() << "Requires a simulated event-mode SRQ";
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = true;
    bool saved = rdma::g_fail_srq_bringup_for_test.exchange(true);
    auto restore = butil::MakeScopeGuard([saved] {
        rdma::g_fail_srq_bringup_for_test = saved;
    });
    ASSERT_NO_FATAL_FAILURE(StartRpc());
    butil::fd_guard first(AcceptPeer());
    ASSERT_GE(first, 0);
    auto hello = MakeValidV3Hello();
    hello.set_srq_protocol(1);
    hello.set_rq_size(0);
    hello.set_fc_window(32);
    ASSERT_NO_FATAL_FAILURE(ExchangeSrqHello(hello, first));

    butil::fd_guard second(AcceptPeer());
    ASSERT_GE(second, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(second, 3, false));
    second.reset(-1);
    bthread_id_join(_cntl.call_id());
    EXPECT_EQ(EEOF, _cntl.ErrorCode());
    EXPECT_EQ(0, _cntl.retried_count());
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, malformed_v3_reply_is_not_retried) {
    ASSERT_NO_FATAL_FAILURE(StartRpc());
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3));
    ASSERT_TRUE(WriteAll(peer, "RDM3\0\0\0\0", 8));
    bthread_id_join(_cntl.call_id());
    EXPECT_EQ(EPROTO, _cntl.ErrorCode());
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, truncated_v3_reply_is_not_retried) {
    ASSERT_NO_FATAL_FAILURE(StartRpc());
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3));
    ASSERT_TRUE(WriteAll(peer, "RDM3", 4));
    peer.reset(-1);
    bthread_id_join(_cntl.call_id());
    EXPECT_EQ(EEOF, _cntl.ErrorCode());
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, reconnect_failure_finishes_rpc) {
    ASSERT_NO_FATAL_FAILURE(StartRpc());
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3));
    _listener.reset(-1);
    peer.reset(-1);
    bthread_id_join(_cntl.call_id());
    EXPECT_EQ(ECONNREFUSED, _cntl.ErrorCode());
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FAILED, RdmaTransportOf(_socket));
}

TEST_F(RdmaHandshakeRetryTest, v2_failure_finishes_without_another_retry) {
    ASSERT_NO_FATAL_FAILURE(StartRpc());
    butil::fd_guard first(AcceptPeer());
    ASSERT_GE(first, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(first, 3));
    first.reset(-1);
    butil::fd_guard second(AcceptPeer());
    ASSERT_GE(second, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(second, 2));
    second.reset(-1);
    bthread_id_join(_cntl.call_id());
    EXPECT_EQ(EEOF, _cntl.ErrorCode());
    EXPECT_EQ(0, _cntl.retried_count());
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, retry_keeps_original_deadline) {
    ASSERT_NO_FATAL_FAILURE(StartRpc(500));
    butil::fd_guard first(AcceptPeer());
    ASSERT_GE(first, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(first, 3));
    int64_t deadline_us = _socket->_connect_deadline_us;
    bthread_usleep(100000);
    first.reset(-1);
    butil::fd_guard second(AcceptPeer());
    ASSERT_GE(second, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(second, 2));
    EXPECT_EQ(deadline_us, _socket->_connect_deadline_us);
    bthread_id_join(_cntl.call_id());
    EXPECT_EQ(ETIMEDOUT, _cntl.ErrorCode());
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FAILED, RdmaTransportOf(_socket));
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaTest, expired_deadline_before_client_allocation_fails_handshake) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = false;
    SocketOptions options;
    options.socket_mode = SOCKET_MODE_RDMA;
    SocketId sid;
    ASSERT_EQ(0, Socket::Create(options, &sid));
    SocketUniquePtr socket;
    ASSERT_EQ(0, Socket::Address(sid, &socket));
    BUTIL_SCOPE_EXIT { socket->SetFailed(); };

    socket->_connect_deadline_us = butil::gettimeofday_us() - 1;
    auto* ep = RdmaTransportOf(socket)->GetRdmaEp();
    errno = 0;
    EXPECT_EQ(rdma::RdmaEndpoint::FAILED, ep->NegotiateAtClient());
    EXPECT_EQ(ETIMEDOUT, errno);
}

TEST_F(RdmaTest, expired_deadline_after_terminal_ack_preserves_outcome) {
    if (!rdma::g_skip_rdma_init) {
        GTEST_SKIP() << "Publishing a synthetic RDMA result requires mock QP activation";
    }
    for (auto outcome : {rdma::RdmaEndpoint::ESTABLISHED, rdma::RdmaEndpoint::FALLBACK_TCP}) {
        SocketOptions options;
        options.socket_mode = SOCKET_MODE_RDMA;
        SocketId sid;
        ASSERT_EQ(0, Socket::Create(options, &sid));
        SocketUniquePtr socket;
        ASSERT_EQ(0, Socket::Address(sid, &socket));
        BUTIL_SCOPE_EXIT { socket->SetFailed(); };
        auto* transport = RdmaTransportOf(socket);
        auto* ep = transport->GetRdmaEp();

        // Model a bthread resuming after it wrote the final ACK in time.
        ep->_state = rdma::RdmaEndpoint::C_ACK_SEND;
        socket->_connect_deadline_us = butil::gettimeofday_us() - 1;
        ASSERT_EQ(0, ep->FinishClientHandshake(outcome));
        EXPECT_EQ(outcome, ep->_state.load());
        EXPECT_EQ(outcome == rdma::RdmaEndpoint::ESTABLISHED ?
                      RdmaTransport::RDMA_ON : RdmaTransport::RDMA_OFF,
                  transport->_rdma_state);
    }
}

TEST_F(RdmaHandshakeRetryTest, silent_v3_peer_obeys_connect_timeout) {
    ASSERT_NO_FATAL_FAILURE(StartRpc(200));
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3));
    bthread_id_join(_cntl.call_id());
    EXPECT_EQ(ETIMEDOUT, _cntl.ErrorCode());
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

TEST_F(RdmaHandshakeRetryTest, pooled_handshake_timeout_marks_main_unreachable) {
    ASSERT_NO_FATAL_FAILURE(CheckPooledTimeoutConversion(false));
}

TEST_F(RdmaHandshakeRetryTest, pooled_retry_timeout_marks_main_unreachable) {
    ASSERT_NO_FATAL_FAILURE(CheckPooledTimeoutConversion(true));
}

TEST_F(RdmaHandshakeRetryTest, failed_socket_stops_handshake_without_deadline) {
    ASSERT_NO_FATAL_FAILURE(StartRpc(0));
    butil::fd_guard peer(AcceptPeer());
    ASSERT_GE(peer, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(peer, 3));
    _socket->SetFailed(ECANCELED, "Cancel during handshake");
    bthread_id_join(_cntl.call_id());
    EXPECT_EQ(ECANCELED, _cntl.ErrorCode());
    ASSERT_RDMA_STATE(rdma::RdmaEndpoint::FAILED, RdmaTransportOf(_socket));
    ASSERT_NO_FATAL_FAILURE(ExpectNoConnection());
}

class RdmaHandshakeFdReplacementTest : public RdmaTest {
protected:
    void SetUp() override {
        int fds[2];
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        butil::fd_guard original(fds[0]);
        _old_peer.reset(fds[1]);
        _old_fd = original;

        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        _new_fd.reset(fds[0]);
        _new_peer.reset(fds[1]);

        SocketOptions options;
        options.fd = original.release();
        options.socket_mode = SOCKET_MODE_RDMA;
        // Exercise both removal of the old consumer and registration of the
        // replacement. No peer sends data, so the callback stays idle.
        options.on_edge_triggered_events = [](Socket*) {};
        SocketId id;
        ASSERT_EQ(0, Socket::Create(options, &id));
        ASSERT_EQ(0, Socket::Address(id, &_socket));
    }

    void TearDown() override {
        if (_socket) {
            _socket->SetFailed(ECANCELED, "Replacement test finished");
            _socket.reset();
        }
        RdmaTest::TearDown();
    }

    void CheckRejectedReplacement(int expected_error) {
        int new_fd = _new_fd.release();
        int rc = RdmaTransportOf(_socket)->GetRdmaEp()->ReplaceHandshakeFd(new_fd);
        int error = errno;
        EXPECT_EQ(-1, rc);
        EXPECT_EQ(expected_error, error);
        EXPECT_EQ(_old_fd, _socket->fd());
        EXPECT_NE(-1, fcntl(_old_fd, F_GETFD));
        EXPECT_EQ(-1, fcntl(new_fd, F_GETFD));
        EXPECT_EQ(EBADF, errno);
        char byte;
        EXPECT_EQ(0, recv(_new_peer, &byte, sizeof(byte), MSG_DONTWAIT));

        // A caller may retain the failed Socket; only the replacement must
        // close immediately. Recycling must still close the original fd.
        _socket->SetFailed(ECANCELED, "Replacement test finished");
        _socket.reset();
        EXPECT_EQ(0, recv(_old_peer, &byte, sizeof(byte), MSG_DONTWAIT));
    }

    int _old_fd = -1;
    butil::fd_guard _old_peer;
    butil::fd_guard _new_fd;
    butil::fd_guard _new_peer;
    SocketUniquePtr _socket;
};

TEST_F(RdmaHandshakeFdReplacementTest, failed_socket_rejects_replacement) {
    // Model SetFailed after ReconnectForHandshake's last pre-check and before
    // fd replacement, without relying on thread scheduling to hit the window.
    ASSERT_EQ(0, _socket->SetFailed(ECANCELED, "Cancel before replacement"));
    CheckRejectedReplacement(ECANCELED);
}

TEST_F(RdmaHandshakeFdReplacementTest, expired_deadline_rejects_replacement) {
    // The same window also permits the original connection deadline to expire.
    _socket->_connect_deadline_us = butil::gettimeofday_us() - 1;
    CheckRejectedReplacement(ETIMEDOUT);
}

#endif  // BRPC_WITH_RDMA

int main(int argc, char* argv[]) {
    return brpc::rdma_test::RunRdmaTests(argc, argv);
}
