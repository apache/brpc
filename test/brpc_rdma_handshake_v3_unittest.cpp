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
namespace rdma {
DECLARE_bool(rdma_ece);
namespace v3_wire {
bool ValidRdmaHello(const RdmaHello& msg);
bool IsLegacyDeclinedHello(const RdmaHello& msg);
void TranslateHello(const RdmaHello& msg, ParsedHello* out);
}  // namespace v3_wire
}  // namespace rdma
}  // namespace brpc

using namespace brpc;
using namespace brpc::rdma_test;

TEST_F(RdmaTest, v3_mtu_and_srq_wire_fields_are_independent) {
    rdma::RdmaHello msg = MakeValidV3Hello();
    msg.set_qp_num(1);
    std::string wire = msg.SerializeAsString();
    // Field 8 is the upstream MTU field. A legacy v3 hello must not select SRQ.
    wire.append("\x40\x05", 2);
    ASSERT_TRUE(msg.ParseFromString(wire));
    ASSERT_TRUE(rdma::v3_wire::ValidRdmaHello(msg));
    EXPECT_EQ(static_cast<uint32_t>(IBV_MTU_4096), msg.mtu());
    EXPECT_FALSE(msg.has_srq_protocol());
    EXPECT_FALSE(msg.has_fc_window());

    msg.set_rq_size(0);
    wire = msg.SerializeAsString();
    // Fields 9 and 10 select SRQ and its initial window independently of MTU.
    wire.append("\x48\x01\x50\x20", 4);
    ASSERT_TRUE(msg.ParseFromString(wire));
    ASSERT_TRUE(rdma::v3_wire::ValidRdmaHello(msg));
    rdma::ParsedHello parsed{};
    rdma::v3_wire::TranslateHello(msg, &parsed);
    ASSERT_TRUE(parsed.path_mtu.has_value());
    EXPECT_EQ(static_cast<uint32_t>(IBV_MTU_4096), *parsed.path_mtu);
    EXPECT_EQ(1u, parsed.srq_protocol);
    EXPECT_EQ(32u, parsed.fc_window);
    EXPECT_EQ(0u, parsed.rq_size);
}

TEST_F(RdmaTest, v3_recognizes_legacy_refusals) {
    using rdma::v3_wire::IsLegacyDeclinedHello;
    auto refusal = MakeV3Refusal();
    refusal.clear_declined();
    EXPECT_TRUE(IsLegacyDeclinedHello(refusal));
    refusal.set_fc_window(0);
    EXPECT_FALSE(IsLegacyDeclinedHello(refusal));
    refusal.clear_fc_window();
    refusal.set_read_max_size(0);
    EXPECT_FALSE(IsLegacyDeclinedHello(refusal));
    refusal.clear_read_max_size();
    refusal.set_gid("");
    EXPECT_FALSE(IsLegacyDeclinedHello(refusal));
    refusal.set_gid(std::string(sizeof(ibv_gid), '\x01'));
    EXPECT_FALSE(IsLegacyDeclinedHello(refusal));

    auto legacy = MakeValidV3Hello();
    legacy.set_gid(std::string(sizeof(ibv_gid), '\x01'));
    legacy.set_lid(1);
    legacy.set_qp_num(0);
    EXPECT_TRUE(IsLegacyDeclinedHello(legacy));
    legacy.set_qp_num(1);
    EXPECT_FALSE(IsLegacyDeclinedHello(legacy));
    legacy.set_qp_num(0);
    legacy.set_mtu(IBV_MTU_1024);
    EXPECT_FALSE(IsLegacyDeclinedHello(legacy));
    legacy.clear_mtu();
    legacy.set_srq_protocol(0);
    EXPECT_FALSE(IsLegacyDeclinedHello(legacy));
    legacy.clear_srq_protocol();
    auto* ece = legacy.mutable_ece();
    ece->set_vendor_id(1);
    ece->set_options(0);
    ece->set_comp_mask(0);
    EXPECT_FALSE(IsLegacyDeclinedHello(legacy));
    legacy.clear_ece();
    legacy.clear_gid();
    EXPECT_FALSE(IsLegacyDeclinedHello(legacy));
}

TEST_F(RdmaTest, v3_srq_profile_requires_explicit_valid_window_and_zero_rq) {
    rdma::RdmaHello msg = MakeValidV3Hello();
    msg.set_qp_num(1);
    ASSERT_TRUE(rdma::v3_wire::ValidRdmaHello(msg));
    msg.set_srq_protocol(1);
    msg.set_fc_window(32);
    EXPECT_FALSE(rdma::v3_wire::ValidRdmaHello(msg));
    msg.set_rq_size(0);
    ASSERT_TRUE(rdma::v3_wire::ValidRdmaHello(msg));
    rdma::ParsedHello parsed{};
    rdma::v3_wire::TranslateHello(msg, &parsed);
    EXPECT_EQ(1u, parsed.srq_protocol);
    EXPECT_EQ(32u, parsed.fc_window);
    EXPECT_EQ(0u, parsed.rq_size);
    for (uint32_t window : {0u, 1u, 3u, 65536u, UINT32_MAX}) {
        msg.set_fc_window(window);
        EXPECT_FALSE(rdma::v3_wire::ValidRdmaHello(msg));
    }
    for (uint32_t window : {4u, 32u, 65535u}) {
        msg.set_fc_window(window);
        EXPECT_TRUE(rdma::v3_wire::ValidRdmaHello(msg));
    }
    msg.set_srq_protocol(2);
    EXPECT_FALSE(rdma::v3_wire::ValidRdmaHello(msg));
    msg.clear_srq_protocol();
    msg.set_rq_size(16);
    EXPECT_FALSE(rdma::v3_wire::ValidRdmaHello(msg));
    msg.clear_fc_window();
    EXPECT_TRUE(rdma::v3_wire::ValidRdmaHello(msg));
}

// Both directions use the same framing and required fields.
static void ReadV3Hello(int fd, rdma::RdmaHello* hello) {
    char magic[4];
    ASSERT_TRUE(ReadAll(fd, magic, sizeof(magic)));
    ASSERT_EQ(0, memcmp(magic, "RDM3", sizeof(magic)));
    uint32_t size_be;
    ASSERT_TRUE(ReadAll(fd, &size_be, sizeof(size_be)));
    const uint32_t size = butil::NetToHost32(size_be);
    ASSERT_GT(size, 0u);
    ASSERT_LE(size, rdma::HELLO_V3_MAX_PB_SIZE);
    std::string body(size, '\0');
    ASSERT_TRUE(ReadAll(fd, &body[0], body.size()));
    ASSERT_TRUE(hello->ParseFromString(body));
    ASSERT_TRUE(hello->has_block_size());
    ASSERT_TRUE(hello->has_sq_size());
    ASSERT_TRUE(hello->has_rq_size());
    ASSERT_TRUE(hello->has_lid());
    ASSERT_TRUE(hello->has_gid());
    ASSERT_TRUE(hello->has_qp_num());
    ASSERT_EQ(sizeof(ibv_gid), hello->gid().size());
}

// Complete the synthetic handshake with ACK=0 to exercise TCP fallback.
static void ExchangeV3Hello(int fd, const SocketUniquePtr& s,
                            rdma::RdmaHello hello, rdma::RdmaHello* reply) {
    // The raw TCP peer never posts data, but hardware handshakes require a
    // nonzero QP number. Keep the peer QP alive until the server sees ACK=0.
    std::shared_ptr<rdma::RqConnection> peer;
    if (!rdma::g_skip_rdma_init && hello.qp_num() == 0) {
        peer = rdma::RqConnection::Create(s.get());
        ASSERT_NE(nullptr, peer);
        rdma::RdmaLocalInfo info;
        peer->GetLocalInfo(&info);
        ASSERT_NE(0u, info.qp_num);
        hello.set_qp_num(info.qp_num);
        hello.set_lid(rdma::GetRdmaLid());
    }
    const std::string packet = MakeV3Packet(hello);
    ASSERT_TRUE(WriteAll(fd, packet.data(), packet.size()));
    auto* transport = RdmaTransportOf(s);
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s.get());
    ASSERT_NO_FATAL_FAILURE(ReadV3Hello(fd, reply));
    if (reply->declined()) {
        ASSERT_FALSE(transport->UpgradeActive());
    }
    ASSERT_FALSE(s->Failed());
    uint32_t ack = 0;
    ASSERT_TRUE(WriteAll(fd, &ack, sizeof(ack)));
    ASSERT_HANDSHAKE_PHASE(handshake::FALLBACK_TCP, s.get());
    ASSERT_FALSE(s->Failed());
}

TEST_F(RdmaTest, v3_client_hello_bytes_baseline) {
    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(ListenOnLoopback(&sockfd));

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
    google::protobuf::Closure* done = DoNothing();
    butil::fd_guard acc_fd;
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);
    auto join = butil::MakeScopeGuard([&] { bthread_id_join(cntl.call_id()); });

    acc_fd.reset(AcceptPeer(sockfd));
    ASSERT_GE(acc_fd, 0);
    rdma::RdmaHello msg;
    ASSERT_NO_FATAL_FAILURE(ReadV3Hello(acc_fd, &msg));
    EXPECT_TRUE(msg.has_mtu());
    EXPECT_EQ(rdma::GetRdmaActiveMtu(), msg.mtu());
    const bool offer_read = msg.srq_protocol() == 0 && rdma::RqConnection::CanNegotiateRead();
    EXPECT_EQ(offer_read, msg.has_read_frame_version());
    if (offer_read) {
        EXPECT_EQ(rdma::GetRdmaReadCapabilities().responder_depth, msg.responder_read_depth());
        EXPECT_EQ(rdma::FLAGS_rdma_read_min_size, msg.read_min_size());
        EXPECT_GT(msg.max_read_segments(), 0u);
        EXPECT_TRUE(msg.has_read_max_size());
    }
}

TEST_F(RdmaTest, v3_server_hello_bytes_baseline) {
    StartServer();
    butil::fd_guard fd;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&fd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_NE(nullptr, s);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());

    rdma::RdmaHello reply;
    ASSERT_NO_FATAL_FAILURE(ExchangeV3Hello(fd, s, MakeValidV3Hello(), &reply));
    EXPECT_FALSE(reply.declined());
    EXPECT_FALSE(reply.has_mtu());
    // A legacy client did not offer READ, even if this server supports it.
    EXPECT_FALSE(reply.has_read_frame_version());

    fd.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());
    StopServer();
}

TEST_F(RdmaTest, v3_server_rejects_zero_pb_size) {
    StartServer();

    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);

    // "RDM3" + `pb_size` = 0 (4B big-endian zero).
    uint8_t buf[8] = {'R', 'D', 'M', '3', 0, 0, 0, 0};
    ASSERT_TRUE(WriteAll(sockfd, buf, sizeof(buf)));
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    sockfd.reset(-1);
    StopServer();
}

TEST_F(RdmaTest, v3_server_rejects_oversized_pb_size) {
    StartServer();

    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);

    uint8_t buf[8];
    memcpy(buf, "RDM3", 4);
    // `pb_size` just above the allowed maximum -> rejected.
    uint32_t pb_size_be =
        butil::HostToNet32(static_cast<uint32_t>(rdma::HELLO_V3_MAX_PB_SIZE + 1));
    memcpy(buf + 4, &pb_size_be, 4);
    ASSERT_TRUE(WriteAll(sockfd, buf, sizeof(buf)));
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    sockfd.reset(-1);
    StopServer();
}

TEST_F(RdmaTest, v3_server_rejects_invalid_pb_bytes) {
    StartServer();

    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);

    // "RDM3" + `pb_size` = 8 + 8 bytes of 0xff (invalid protobuf body).
    uint8_t buf[16];
    memcpy(buf, "RDM3", 4);
    uint32_t pb_size_be = butil::HostToNet32(8);
    memcpy(buf + 4, &pb_size_be, 4);
    memset(buf + 8, 0xff, 8);
    ASSERT_TRUE(WriteAll(sockfd, buf, sizeof(buf)));
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    sockfd.reset(-1);
    StopServer();
}

TEST_F(RdmaTest, v3_server_invalid_sq_size_falls_back) {
    StartServer();

    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);

    rdma::RdmaHello msg = MakeValidV3Hello();
    msg.set_qp_num(1);
    msg.set_sq_size(0);  // Below MIN_QP_SIZE.
    rdma::RdmaHello reply;
    ASSERT_NO_FATAL_FAILURE(ExchangeV3Hello(sockfd, s, msg, &reply));
    EXPECT_TRUE(reply.declined());

    sockfd.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

TEST_F(RdmaTest, v3_servers_send_explicit_refusal_with_legacy_zero_fields) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_accept_srq = false;
    auto hello = MakeValidV3Hello();
    hello.set_qp_num(1);
    hello.set_srq_protocol(1);
    hello.set_rq_size(0);
    hello.set_fc_window(32);
    std::string packet = MakeV3Packet(hello);
    // Initialize registered IOBuf blocks before either server processes TCP bytes.
    for (auto mode : {SOCKET_MODE_RDMA, SOCKET_MODE_TCP}) {
        SCOPED_TRACE(mode);
        ServerOptions options;
        options.socket_mode = mode;
        Server server;
        ASSERT_EQ(0, server.Start(0, &options));
        TestEndpoint().port = server.listen_address().port;
        butil::fd_guard fd;
        ASSERT_NO_FATAL_FAILURE(ConnectToServer(&fd));
        ASSERT_TRUE(WriteAll(fd, packet.data(), packet.size()));
        rdma::RdmaHello reply;
        ASSERT_NO_FATAL_FAILURE(ReadV3Hello(fd, &reply));
        EXPECT_EQ(MakeV3Refusal().SerializeAsString(), reply.SerializeAsString());
        uint32_t ack = 0;
        ASSERT_TRUE(WriteAll(fd, &ack, sizeof(ack)));
    }
}

class RdmaServerQueueModeTest : public RdmaTest {
protected:
    void SetUp() override {
        if (!rdma::g_skip_rdma_init) {
            GTEST_SKIP() << "Synthetic hello has no peer QP for a hardware handshake";
        }
    }

    void CheckReply(bool request_srq, bool expect_rdma) {
        SCOPED_TRACE(::testing::Message() << "server_prefers_srq=" << rdma::FLAGS_rdma_connect_srq
                                          << ", request_srq=" << request_srq);
        butil::fd_guard fd;
        ASSERT_NO_FATAL_FAILURE(ConnectToServer(&fd));
        SocketUniquePtr server_socket = WaitForServerSocket();
        ASSERT_NE(nullptr, server_socket);
        auto hello = MakeValidV3Hello();
        if (request_srq) {
            hello.set_srq_protocol(1);
            hello.set_rq_size(0);
            hello.set_fc_window(32);
        }
        const std::string packet = MakeV3Packet(hello);
        ASSERT_TRUE(WriteAll(fd, packet.data(), packet.size()));
        rdma::RdmaHello reply;
        ASSERT_NO_FATAL_FAILURE(ReadV3Hello(fd, &reply));
        ASSERT_EQ(expect_rdma, rdma::v3_wire::ValidRdmaHello(reply));
        if (expect_rdma) {
            EXPECT_FALSE(reply.has_declined());
            EXPECT_EQ(request_srq ? 1u : 0u, reply.srq_protocol());
            if (request_srq) {
                EXPECT_EQ(static_cast<uint32_t>(rdma::FLAGS_rdma_srq_window), reply.fc_window());
            }
        } else {
            EXPECT_EQ(MakeV3Refusal().SerializeAsString(), reply.SerializeAsString());
        }
        uint32_t ack = butil::HostToNet32(expect_rdma ? rdma::HELLO_ACK_RDMA_OK : 0);
        ASSERT_TRUE(WriteAll(fd, &ack, sizeof(ack)));
        auto* transport = RdmaTransportOf(server_socket);
        if (expect_rdma) {
            ASSERT_HANDSHAKE_PHASE(handshake::ESTABLISHED, server_socket.get());
            auto mode = request_srq ? rdma::RdmaQueueMode::SHARED_RQ
                                    : rdma::RdmaQueueMode::PRIVATE_RQ;
            EXPECT_EQ(mode, transport->_rdma_ep->_queue_mode);
        } else {
            ASSERT_HANDSHAKE_PHASE(handshake::FALLBACK_TCP, server_socket.get());
        }
        fd.reset(-1);
        server_socket.reset();
        ASSERT_TRUE(WaitForServerSocketGone());
    }
};

TEST_F(RdmaServerQueueModeTest, honors_client_queue_mode_with_either_local_preference) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_use_polling = false;
    rdma::FLAGS_rdma_accept_srq = true;
    for (bool server_prefers_srq : {false, true}) {
        rdma::FLAGS_rdma_connect_srq = server_prefers_srq;
        StartServer();
        ASSERT_NO_FATAL_FAILURE(CheckReply(false, true));
        ASSERT_NO_FATAL_FAILURE(CheckReply(true, true));
        StopServer();
    }
}

TEST_F(RdmaServerQueueModeTest, unavailable_srq_declines_then_accepts_private_rq) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_use_polling = false;
    rdma::FLAGS_rdma_connect_srq = false;
    rdma::FLAGS_rdma_accept_srq = true;
    rdma::FLAGS_rdma_srq_workers = 0;
    StartServer();
    ASSERT_NO_FATAL_FAILURE(CheckReply(true, false));
    ASSERT_NO_FATAL_FAILURE(CheckReply(false, true));
    StopServer();
}

TEST_F(RdmaServerQueueModeTest, reloading_srq_admission_changes_new_handshakes) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_use_polling = false;
    GFLAGS_NAMESPACE::CommandLineFlagInfo info;
    ASSERT_TRUE(GFLAGS_NAMESPACE::GetCommandLineFlagInfo("rdma_accept_srq", &info));
    ASSERT_TRUE(info.has_validator_fn);
    StartServer();
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption("rdma_accept_srq", "false").empty());
    ASSERT_NO_FATAL_FAILURE(CheckReply(true, false));
    ASSERT_NO_FATAL_FAILURE(CheckReply(false, true));
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption("rdma_accept_srq", "true").empty());
    ASSERT_NO_FATAL_FAILURE(CheckReply(true, true));
    StopServer();
}

static rdma::RdmaHello MakeV3HelloWithEce() {
    auto hello = MakeValidV3Hello();
    auto* ece = hello.mutable_ece();
    ece->set_vendor_id(0x02c9);
    ece->set_options(1);
    ece->set_comp_mask(0);
    return hello;
}

TEST_F(RdmaTest, v3_server_accepts_client_hello_with_ece) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_ece = true;
    StartServer();
    butil::fd_guard fd;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&fd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_NE(nullptr, s);

    rdma::RdmaHello reply;
    ASSERT_NO_FATAL_FAILURE(ExchangeV3Hello(fd, s, MakeV3HelloWithEce(), &reply));
    EXPECT_FALSE(reply.declined());
    if (rdma::g_skip_rdma_init) {
        // Mock QP bring-up yields no negotiated ECE to advertise.
        EXPECT_FALSE(reply.has_ece());
    } else {
        const auto& negotiated = RdmaTransportOf(s)->_rdma_ep->_outgoing_ece;
        EXPECT_EQ(negotiated.has_value(), reply.has_ece());
        if (negotiated.has_value()) {
            EXPECT_EQ(negotiated->vendor_id, reply.ece().vendor_id());
            EXPECT_EQ(negotiated->options, reply.ece().options());
            EXPECT_EQ(negotiated->comp_mask, reply.ece().comp_mask());
        }
    }

    fd.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());
    StopServer();
}

TEST_F(RdmaTest, v3_server_reply_has_no_ece_when_disabled) {
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_ece = false;
    StartServer();
    butil::fd_guard fd;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&fd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_NE(nullptr, s);

    rdma::RdmaHello reply;
    ASSERT_NO_FATAL_FAILURE(ExchangeV3Hello(fd, s, MakeV3HelloWithEce(), &reply));
    EXPECT_FALSE(reply.declined());
    EXPECT_FALSE(reply.has_ece());

    fd.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());
    StopServer();
}

class ResourceAllocFailGuard {
public:
    explicit ResourceAllocFailGuard(bool v)
        : _saved(rdma::g_fail_resource_alloc_for_test) {
        rdma::g_fail_resource_alloc_for_test = v;
    }

    ~ResourceAllocFailGuard() {
        rdma::g_fail_resource_alloc_for_test = _saved;
    }
private:
    bool _saved;
};

TEST_F(RdmaTest, client_alloc_resource_fail_fallback_tcp) {
    if (!rdma::g_skip_rdma_init) {
        GTEST_SKIP() << "Requires simulated resource allocation failure";
    }
    StartServer();
    ResourceAllocFailGuard alloc_fail_guard(true);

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
    ASSERT_FALSE(RdmaTransportOf(s)->UpgradeActive());
    // The socket must not be failed, otherwise it can no longer carry TCP.
    ASSERT_FALSE(s->Failed());

    // The RPC still completes over TCP.
    bthread_id_join(cntl.call_id());
    ASSERT_EQ(0, cntl.ErrorCode()) << cntl.ErrorText();

    StopServer();
}

TEST_F(RdmaTest, server_alloc_resource_fail_fallback_tcp) {
    if (!rdma::g_skip_rdma_init) {
        GTEST_SKIP() << "Requires simulated resource allocation failure";
    }
    StartServer();
    ResourceAllocFailGuard alloc_fail_guard(true);

    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());

    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    MakeV2ClientHello(data);
    ASSERT_TRUE(WriteAll(sockfd, data, sizeof(data)));
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s.get());
    ASSERT_FALSE(RdmaTransportOf(s)->UpgradeActive());
    ASSERT_FALSE(s->Failed());

    // Ack without RDMA so that the server finishes the handshake in TCP mode.
    uint32_t flags = 0;
    ASSERT_TRUE(WriteAll(sockfd, &flags, sizeof(flags)));
    ASSERT_HANDSHAKE_PHASE(handshake::FALLBACK_TCP, s.get());
    ASSERT_FALSE(s->Failed());

    sockfd.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

TEST_F(RdmaTest, v3_server_reply_has_negotiated_mtu) {
    StartServer();
    butil::fd_guard fd;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&fd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_NE(nullptr, s);

    auto hello = MakeValidV3Hello();
    hello.set_mtu(IBV_MTU_4096);
    rdma::RdmaHello reply;
    ASSERT_NO_FATAL_FAILURE(ExchangeV3Hello(fd, s, hello, &reply));
    EXPECT_FALSE(reply.declined());
    EXPECT_TRUE(reply.has_mtu());
    EXPECT_EQ(std::min(rdma::GetRdmaActiveMtu(), hello.mtu()), reply.mtu());

    fd.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());
    StopServer();
}

TEST_F(RdmaTest, v3_server_rejects_invalid_mtu) {
    StartServer();
    for (uint32_t mtu : {0u, 6u}) {
        SCOPED_TRACE(mtu);
        butil::fd_guard fd;
        ASSERT_NO_FATAL_FAILURE(ConnectToServer(&fd));
        SocketUniquePtr s = WaitForServerSocket();
        ASSERT_NE(nullptr, s);

        auto hello = MakeValidV3Hello();
        hello.set_qp_num(1);
        hello.set_mtu(mtu);
        rdma::RdmaHello reply;
        ASSERT_NO_FATAL_FAILURE(ExchangeV3Hello(fd, s, hello, &reply));
        EXPECT_TRUE(reply.declined());
        EXPECT_FALSE(reply.has_mtu());

        fd.reset(-1);
        s.reset();
        ASSERT_TRUE(WaitForServerSocketGone());
    }
    StopServer();
}

static rdma::RdmaHello MakeReadHello() {
    auto msg = MakeValidV3Hello();
    msg.set_read_frame_version(1);
    msg.set_responder_read_depth(16);
    msg.set_read_min_size(64 * 1024);
    msg.set_read_max_size(4 * 1024 * 1024);
    msg.set_max_read_segments(128);
    return msg;
}

static rdma::ParsedHello TranslateReadHello(const rdma::RdmaHello& msg) {
    rdma::ParsedHello out{};
    rdma::v3_wire::TranslateHello(msg, &out);
    return out;
}

TEST(RdmaHandshakeReadTest, translate_v3_read_capabilities) {
    auto msg = MakeReadHello();
    const auto out = TranslateReadHello(msg);
    EXPECT_EQ(16u, out.read_depth);
    EXPECT_EQ(64u * 1024, out.read_min_size);
    EXPECT_EQ(4u * 1024 * 1024, out.read_max_size);
    EXPECT_EQ(128u, out.max_read_segments);

    msg.set_srq_protocol(1);
    EXPECT_EQ(0u, TranslateReadHello(msg).read_depth);
}

TEST(RdmaHandshakeReadTest, read_requires_all_four_frame_capabilities) {
    auto msg = MakeReadHello();
    msg.clear_read_frame_version();
    EXPECT_EQ(0u, TranslateReadHello(msg).read_depth);
    msg.set_read_frame_version(0);
    EXPECT_EQ(0u, TranslateReadHello(msg).read_depth);
    msg.set_read_frame_version(2);
    EXPECT_EQ(0u, TranslateReadHello(msg).read_depth);

    msg = MakeReadHello();
    msg.clear_responder_read_depth();
    EXPECT_EQ(0u, TranslateReadHello(msg).read_depth);
    msg.set_responder_read_depth(0);
    EXPECT_EQ(0u, TranslateReadHello(msg).read_depth);
    msg.set_responder_read_depth(UINT8_MAX);
    EXPECT_EQ(UINT8_MAX, TranslateReadHello(msg).read_depth);
    msg.set_responder_read_depth(UINT8_MAX + 1);
    EXPECT_EQ(0u, TranslateReadHello(msg).read_depth);

    msg = MakeReadHello();
    msg.clear_read_min_size();
    EXPECT_EQ(0u, TranslateReadHello(msg).read_depth);
    msg.set_read_min_size(0);
    EXPECT_EQ(0u, TranslateReadHello(msg).read_depth);

    msg = MakeReadHello();
    msg.clear_max_read_segments();
    EXPECT_EQ(0u, TranslateReadHello(msg).read_depth);
    msg.set_max_read_segments(0);
    EXPECT_EQ(0u, TranslateReadHello(msg).read_depth);
}

TEST(RdmaHandshakeReadTest, peer_receive_limit_is_independent_of_frame_capabilities) {
    auto msg = MakeReadHello();
    msg.clear_read_max_size();
    auto out = TranslateReadHello(msg);
    EXPECT_EQ(16u, out.read_depth);
    EXPECT_EQ(0u, out.read_max_size);

    msg.set_read_max_size(0);
    out = TranslateReadHello(msg);
    EXPECT_EQ(16u, out.read_depth);
    EXPECT_EQ(0u, out.read_max_size);

    msg.set_read_max_size(UINT32_MAX);
    out = TranslateReadHello(msg);
    EXPECT_EQ(16u, out.read_depth);
    EXPECT_EQ(UINT32_MAX, out.read_max_size);
}

#endif  // BRPC_WITH_RDMA

int main(int argc, char* argv[]) {
    return brpc::rdma_test::RunRdmaTests(argc, argv);
}
