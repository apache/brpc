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

#include <cstring>
#include <dlfcn.h>
#include <functional>
#include <limits>
#include <mutex>
#include <thread>
#include <map>
#include "bthread/bthread.h"
#include "butil/time.h"
#include <gtest/gtest.h>
#include <gflags/gflags.h>

#if BRPC_WITH_URMA
#include <atomic>
#include <cstdlib>
#include "butil/atomicops.h"
#include "butil/fd_guard.h"
#include "butil/sys_byteorder.h"
#include "urma_api.h"
#include "brpc/urma/urma_handshake.h"
#include "brpc/urma/urma_handshake.pb.h"
#include "brpc/urma/urma_helper.h"
#include "brpc/urma/urma_connection.h"
#include "brpc/urma/urma_dedicated_connection.h"
#include "brpc/urma/urma_endpoint.h"
#include "brpc/urma_transport.h"
#include "brpc/server.h"
#include "brpc/channel.h"
#include "brpc/controller.h"
#include "brpc/closure_guard.h"
#include "echo.pb.h"
#include "urma_types.h"

using namespace brpc;
DECLARE_int32(task_group_ntags);

namespace brpc {
namespace urma {

DECLARE_int32(urma_client_handshake_version);
DECLARE_string(urma_resource_mode);
DECLARE_int32(urma_buffer_size);
DECLARE_int32(urma_buffer_count);
DECLARE_int32(urma_max_sge);
DECLARE_int32(urma_sq_size);
DECLARE_int32(urma_rq_size);
DECLARE_int32(urma_prepared_jetty_cnt);
DECLARE_int32(urma_poller_num);
DECLARE_bool(urma_use_polling);
extern bool g_skip_urma_init;
extern butil::atomic<bool> g_urma_available;

}  // namespace urma
}  // namespace brpc

TEST(UrmaResourceModeTest, mode_and_provider_factory_contract) {
    const std::string saved = urma::FLAGS_urma_resource_mode;
    urma::FLAGS_urma_resource_mode = "pooled";
    EXPECT_EQ(0, urma::ConfigureUrmaResourceMode());
    EXPECT_EQ(urma::UrmaResourceMode::POOLED, urma::GetUrmaResourceMode());
    urma::FLAGS_urma_resource_mode = "dedicated";
    EXPECT_EQ(urma::UrmaResourceMode::POOLED, urma::GetUrmaResourceMode());
    EXPECT_EQ(0, urma::ConfigureUrmaResourceMode());
    EXPECT_EQ(urma::UrmaResourceMode::DEDICATED, urma::GetUrmaResourceMode());
    urma::FLAGS_urma_resource_mode = "invalid";
    EXPECT_EQ(-1, urma::ConfigureUrmaResourceMode());
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(urma::UrmaResourceMode::DEDICATED, urma::GetUrmaResourceMode());
    urma::FLAGS_urma_resource_mode = saved;
    EXPECT_EQ(0, urma::ConfigureUrmaResourceMode());

    std::unique_ptr<urma::UrmaConnectionProvider> provider;
    ASSERT_EQ(0, urma::CreateUrmaConnectionProvider(
        urma::UrmaResourceMode::DEDICATED, &provider));
    ASSERT_NE(nullptr, provider);
    EXPECT_TRUE(provider->Shutdown());
    provider.reset();
    errno = 0;
    EXPECT_EQ(-1, urma::CreateUrmaConnectionProvider(
        urma::UrmaResourceMode::POOLED, &provider));
    EXPECT_EQ(ENOTSUP, errno);
    EXPECT_EQ(nullptr, provider);
}

namespace {

bool HasUrmaLinkTimeMock() {
    urma_init_attr_t init_attr{};
    const urma_status_t status = urma_init(&init_attr);
    if (status != URMA_SUCCESS && status != URMA_EEXIST) {
        return false;
    }
    int num_devices = 0;
    urma_device_t** devices = urma_get_device_list(&num_devices);
    const bool using_mock = devices && num_devices > 0 &&
        strcmp(devices[0]->name, "mock_urma_device") == 0;
    if (devices) {
        urma_free_device_list(devices);
    }
    if (status == URMA_SUCCESS) {
        urma_uninit();
    }
    return using_mock;
}

std::atomic<int> g_exit_pollers_released{0};
urma::UrmaEndpoint* g_exit_endpoint = nullptr;
std::mutex g_polling_test_mutex;
std::map<SocketId, size_t> g_polling_test_bytes;

bool PollingTestDeliver(SocketUniquePtr& socket, const urma::UrmaConnection*,
                        butil::IOBuf data, InputMessageClosure*) {
    std::lock_guard<std::mutex> lock(g_polling_test_mutex);
    g_polling_test_bytes[socket->id()] += data.size();
    return true;
}

void PollingTestError(SocketId, const urma::UrmaConnectionHandle&, int) {}

void CheckPollingExit() {
    if (g_exit_pollers_released.load() != 2) {
        std::_Exit(91);
    }
    // This handler was registered before URMA initialization, so it runs
    // after the polling exit handler, like a late Socket/endpoint destructor.
    urma::FLAGS_urma_use_polling = true;
    delete g_exit_endpoint;
    g_exit_endpoint = nullptr;
}

}  // namespace

class UrmaPollingTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        urma::FLAGS_urma_use_polling = true;
        urma::FLAGS_urma_poller_num = 2;
        urma::FLAGS_urma_disable_bthread = GetParam();
        ASSERT_EQ(0, urma::CreateUrmaConnectionProvider(
            urma::UrmaResourceMode::DEDICATED, &_provider));
        urma::UrmaConnectionCallbacks callbacks;
        callbacks.on_deliver = PollingTestDeliver;
        callbacks.on_error = PollingTestError;
        ASSERT_EQ(0, _provider->Initialize(callbacks));
    }

    void TearDown() override {
        if (_provider) {
            _provider->ReleasePollingMode(0);
            EXPECT_TRUE(_provider->Shutdown());
        }
    }

    GFLAGS_NAMESPACE::FlagSaver _flags;
    std::unique_ptr<urma::UrmaConnectionProvider> _provider;
};

TEST_P(UrmaPollingTest, release_joins_and_can_be_repeated) {
    std::atomic<int> initialized{0};
    std::atomic<int> released{0};
    ASSERT_EQ(0, _provider->InitializePollingMode(
        0, nullptr, [&] { ++initialized; }, [&] { ++released; }));
    _provider->ReleasePollingMode(0);
    EXPECT_EQ(2, initialized.load());
    EXPECT_EQ(2, released.load());
    _provider->ReleasePollingMode(0);
    EXPECT_EQ(2, released.load());

    ASSERT_EQ(0, _provider->InitializePollingMode(
        0, nullptr, nullptr, [&] { ++released; }));
    _provider->ReleasePollingMode(0);
    EXPECT_EQ(4, released.load());
}

INSTANTIATE_TEST_SUITE_P(BthreadAndPthread, UrmaPollingTest,
                        ::testing::Bool());

namespace {

void RunStoppedPollersChild(bool use_pthread) {
    urma::FLAGS_urma_use_polling = true;
    urma::FLAGS_urma_poller_num = 1;
    urma::FLAGS_urma_disable_bthread = use_pthread;
    urma::FLAGS_urma_buffer_size = 4096;
    urma::FLAGS_urma_buffer_count = 1024;
    urma::FLAGS_urma_sq_size = 16;
    urma::FLAGS_urma_rq_size = 16;
    urma::FLAGS_urma_prepared_jetty_cnt = 0;
    urma::g_skip_urma_init = false;
    urma::GlobalUrmaInitializeOrDie();
    if (!urma::IsUrmaAvailable()) std::_Exit(91);

    std::unique_ptr<urma::UrmaConnectionProvider> provider;
    urma::UrmaConnectionCallbacks cbs{PollingTestDeliver, PollingTestError};
    if (urma::CreateUrmaConnectionProvider(
            urma::UrmaResourceMode::DEDICATED, &provider) != 0 ||
        provider->Initialize(cbs) != 0 ||
        provider->InitializePollingMode(0, nullptr, nullptr, nullptr) != 0) {
        std::_Exit(92);
    }
    struct Pair {
        SocketUniquePtr s_sock, r_sock;
        urma::UrmaConnectionHandle s, r;
        ~Pair() {
            if (s) s->Close();
            if (r) r->Close();
            s.reset();
            r.reset();
            if (s_sock) s_sock->SetFailed();
            if (r_sock) r_sock->SetFailed();
        }
    };
    auto make_pair = [&](Pair* p) {
        SocketOptions sopt;
        SocketId sid = INVALID_SOCKET_ID, rid = INVALID_SOCKET_ID;
        urma::UrmaConnectionOptions sopts, ropts;
        urma::UrmaConnectionDescription sd, rd;
        if (Socket::Create(sopt, &sid) != 0 || Socket::Address(sid, &p->s_sock) != 0 ||
            Socket::Create(sopt, &rid) != 0 || Socket::Address(rid, &p->r_sock) != 0) {
            return false;
        }
        sopts.socket_id = sid;
        sopts.role = urma::UrmaConnectionRole::CLIENT;
        ropts.socket_id = rid;
        ropts.role = urma::UrmaConnectionRole::SERVER;
        return provider->CreateConnection(sopts, &p->s) == 0 &&
               provider->CreateConnection(ropts, &p->r) == 0 &&
               p->s->GetLocalDescription(&sd) == 0 &&
               p->r->GetLocalDescription(&rd) == 0 &&
               p->s->ImportPeer(rd) == 0 && p->r->ImportPeer(sd) == 0 &&
               p->r->EnableReceive() == 0;
    };
    auto send_str = [](const urma::UrmaConnectionHandle& c, const char* s) {
        butil::IOBuf buf;
        buf.append(s);
        butil::IOBuf* list[] = {&buf};
        return c->CutFromIOBufList(list, 1);
    };
    auto rx_bytes = [](SocketId id) {
        std::lock_guard<std::mutex> lock(g_polling_test_mutex);
        return g_polling_test_bytes[id];
    };

    std::atomic<int> ticks{0};
    bool ok = false;
    {
        Pair p1, p2, p3;
        if (!make_pair(&p1)) std::_Exit(93);
        // Stop poller, then enable p2 (ADD skipped) and close p1 (REMOVE preserved).
        provider->ReleasePollingMode(0);
        if (!make_pair(&p2)) std::_Exit(94);
        p1.r->Close();
        if (send_str(p2.s, "skipped-while-stopped") <= 0) std::_Exit(95);

        if (provider->InitializePollingMode(
                0, [&] { ticks.fetch_add(1); }, nullptr, nullptr) != 0) {
            std::_Exit(96);
        }
        if (!make_pair(&p3)) std::_Exit(97);
        if (send_str(p3.s, "live-after-restart") != 18) std::_Exit(98);

        for (int i = 0; i < 5000 && (rx_bytes(p3.r_sock->id()) < 18 || ticks.load() < 10); ++i) {
            bthread_usleep(1000);
        }
        ok = rx_bytes(p1.r_sock->id()) == 0 &&
             rx_bytes(p2.r_sock->id()) == 0 &&
             rx_bytes(p3.r_sock->id()) == 18;
    }
    provider->ReleasePollingMode(0);
    std::_Exit(provider->Shutdown() && ok ? 0 : 99);
}

}  // namespace

TEST(UrmaPollingDeathTest, stopped_pollers_skip_add_and_preserve_remove) {
    if (!HasUrmaLinkTimeMock()) {
        GTEST_SKIP() << "Requires the URMA link-time mock";
    }
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    for (bool use_pthread : {false, true}) {
        EXPECT_EXIT(RunStoppedPollersChild(use_pthread),
                    ::testing::ExitedWithCode(0), "");
    }
}

TEST(UrmaPollingDeathTest, global_shutdown_joins_all_tags) {
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    EXPECT_EXIT({
        urma::FLAGS_urma_use_polling = true;
        urma::FLAGS_urma_poller_num = 2;
        FLAGS_task_group_ntags = 2;
        if (urma::UrmaEndpoint::GlobalInitialize() != 0 ||
            urma::UrmaEndpoint::PollingModeInitialize(
                0, nullptr, nullptr,
                [] { ++g_exit_pollers_released; }) != 0) {
            std::_Exit(92);
        }
        if (urma::UrmaEndpoint::PollingModeInitialize(
                1, nullptr, nullptr,
                [] { ++g_exit_pollers_released; }) != 0) {
            std::_Exit(92);
        }
        urma::FLAGS_urma_use_polling = false;
        urma::UrmaEndpoint::GlobalPollingModeRelease();
        urma::UrmaEndpoint::GlobalPollingModeRelease();
        if (g_exit_pollers_released.load() != 4) {
            std::_Exit(93);
        }
        std::_Exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST(UrmaPollingDeathTest, exit_stops_pollers_before_late_endpoint_cleanup) {
    if (!HasUrmaLinkTimeMock()) {
        GTEST_SKIP() << "Polling exit test requires the URMA link-time mock";
    }
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    EXPECT_EXIT({
        urma::FLAGS_urma_use_polling = true;
        urma::FLAGS_urma_poller_num = 2;
        urma::FLAGS_urma_buffer_size = 4096;
        urma::FLAGS_urma_buffer_count = 512;
        urma::FLAGS_urma_sq_size = 16;
        urma::FLAGS_urma_rq_size = 16;
        urma::FLAGS_urma_prepared_jetty_cnt = 0;
        urma::g_skip_urma_init = false;
        if (std::atexit(CheckPollingExit) != 0) {
            std::_Exit(94);
        }
        urma::GlobalUrmaInitializeOrDie();
        if (!urma::IsUrmaAvailable() ||
            urma::UrmaEndpoint::PollingModeInitialize(
                0, nullptr, nullptr,
                [] { ++g_exit_pollers_released; }) != 0) {
            std::_Exit(95);
        }
        SocketOptions sopt;
        SocketId sid = INVALID_SOCKET_ID;
        SocketUniquePtr sock;
        if (Socket::Create(sopt, &sid) != 0 ||
            Socket::Address(sid, &sock) != 0) {
            std::_Exit(96);
        }
        g_exit_endpoint = new urma::UrmaEndpoint(sock.get());
        if (g_exit_endpoint->AllocateResources(urma::UrmaConnectionRole::CLIENT) != 0 ||
            g_exit_endpoint->EnableReceive() != 0) {
            std::_Exit(97);
        }
        sock.release();
        urma::FLAGS_urma_use_polling = false;
        std::exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

// ---------------------------------------------------------------------------
// v2 binary HelloMessage: serialize + deserialize round-trips.
// ---------------------------------------------------------------------------
TEST(UrmaHandshakeTest, v2_serialize_deserialize_roundtrip) {
    urma::v2_wire::HelloMessage m;
    m.msg_len = urma::v2_wire::HELLO_PACKET_LEN;
    m.hello_ver = urma::v2_wire::HELLO_V2_VERSION;
    m.impl_ver = urma::v2_wire::IMPL_V2_VERSION;
    m.buffer_size = 8192;
    m.recv_buffer_cnt = 127;
    m.jetty_id = 0x12345678;
    for (int i = 0; i < 16; ++i) {
        m.eid[i] = static_cast<uint8_t>(i + 1);
    }
    m.uasid = 0xdeadbeef;
    m.tp_type = 1;  // URMA_CTP
    for (int i = 0; i < 16; ++i) {
        m.seg_eid[i] = static_cast<uint8_t>(16 - i);
    }
    m.seg_uasid = 0xcafebabe;
    m.seg_va = 0x1122334455667788ULL;
    m.seg_len = 1ULL << 20;
    m.seg_token_id = 0x42424242;

    uint8_t buf[urma::v2_wire::HELLO_BODY_LEN];
    m.Serialize(buf);

    urma::v2_wire::HelloMessage m2;
    m2.Deserialize(buf);
    EXPECT_EQ(m.msg_len, m2.msg_len);
    EXPECT_EQ(m.hello_ver, m2.hello_ver);
    EXPECT_EQ(m.impl_ver, m2.impl_ver);
    EXPECT_EQ(m.buffer_size, m2.buffer_size);
    EXPECT_EQ(m.recv_buffer_cnt, m2.recv_buffer_cnt);
    EXPECT_EQ(m.jetty_id, m2.jetty_id);
    EXPECT_EQ(0, memcmp(m.eid, m2.eid, 16));
    EXPECT_EQ(m.uasid, m2.uasid);
    EXPECT_EQ(m.tp_type, m2.tp_type);
    EXPECT_EQ(0, memcmp(m.seg_eid, m2.seg_eid, 16));
    EXPECT_EQ(m.seg_uasid, m2.seg_uasid);
    EXPECT_EQ(m.seg_va, m2.seg_va);
    EXPECT_EQ(m.seg_len, m2.seg_len);
    EXPECT_EQ(m.seg_token_id, m2.seg_token_id);
}

// ---------------------------------------------------------------------------
// v2 packet on the wire: "URMA" magic + body.
// ---------------------------------------------------------------------------
TEST(UrmaHandshakeTest, v2_packet_magic_is_urma) {
    EXPECT_EQ(4u, urma::v2_wire::MAGIC_STR_LEN);
    char magic[4] = {'U', 'R', 'M', 'A'};
    EXPECT_EQ(0, memcmp(magic, "URMA", 4));
    EXPECT_EQ(4u + 82u, urma::v2_wire::HELLO_PACKET_LEN);
}

// ---------------------------------------------------------------------------
// v3 protobuf UrmaHello: serialize + parse round-trips.
// ---------------------------------------------------------------------------
TEST(UrmaHandshakeTest, v3_protobuf_roundtrip) {
    urma::UrmaHello msg;
    msg.set_buffer_size(8192);
    msg.set_recv_buffer_cnt(127);
    msg.set_jetty_id(0x12345678);
    uint8_t eid[16];
    for (int i = 0; i < 16; ++i) {
        eid[i] = static_cast<uint8_t>(i + 1);
    }
    msg.set_eid(eid, 16);
    msg.set_uasid(0xdeadbeef);
    msg.set_tp_type(1);
    uint8_t seg_eid[16];
    for (int i = 0; i < 16; ++i) {
        seg_eid[i] = static_cast<uint8_t>(16 - i);
    }
    msg.set_seg_eid(seg_eid, 16);
    msg.set_seg_uasid(0xcafebabe);
    msg.set_seg_va(0x1122334455667788ULL);
    msg.set_seg_len(1ULL << 20);
    msg.set_seg_token_id(0x42424242);

    std::string body;
    ASSERT_TRUE(msg.SerializeToString(&body));
    urma::UrmaHello msg2;
    ASSERT_TRUE(msg2.ParseFromString(body));
    EXPECT_EQ(msg.buffer_size(), msg2.buffer_size());
    EXPECT_EQ(msg.recv_buffer_cnt(), msg2.recv_buffer_cnt());
    EXPECT_EQ(msg.jetty_id(), msg2.jetty_id());
    EXPECT_EQ(16, msg2.eid().size());
    EXPECT_EQ(0, memcmp(msg.eid().data(), msg2.eid().data(), 16));
    EXPECT_EQ(msg.uasid(), msg2.uasid());
    EXPECT_EQ(msg.tp_type(), msg2.tp_type());
    EXPECT_EQ(16, msg2.seg_eid().size());
    EXPECT_EQ(msg.seg_uasid(), msg2.seg_uasid());
    EXPECT_EQ(msg.seg_va(), msg2.seg_va());
    EXPECT_EQ(msg.seg_len(), msg2.seg_len());
    EXPECT_EQ(msg.seg_token_id(), msg2.seg_token_id());
}

// ---------------------------------------------------------------------------
// CreateServerHandshakeByMagic dispatches on the magic bytes.
// ---------------------------------------------------------------------------
TEST(UrmaHandshakeTest, server_handshake_factory_dispatches_on_magic) {
    // We cannot fully exercise the server handshake without a real socket +
    // endpoint, but we can verify the factory returns the right protocol
    // version for each magic, and nullptr for an unknown magic.
    uint8_t magic_v2[4] = {'U', 'R', 'M', 'A'};
    uint8_t magic_v3[4] = {'U', 'R', 'M', '3'};
    uint8_t magic_bad[4] = {'P', 'R', 'P', 'C'};

    // v2 magic -> protocol version 2
    urma::UrmaHandshake* hs2 =
        urma::CreateServerHandshakeByMagic(nullptr, magic_v2);
    // Note: the factory dereferences the endpoint only inside SendLocalHello /
    // ReceiveAndParseRemoteHello; passing nullptr is safe for the version query.
    // (We delete immediately to avoid touching the endpoint.)
    if (hs2) {
        EXPECT_EQ(2, hs2->ProtocolVersion());
        delete hs2;
    }
    // v3 magic -> protocol version 3
    urma::UrmaHandshake* hs3 =
        urma::CreateServerHandshakeByMagic(nullptr, magic_v3);
    if (hs3) {
        EXPECT_EQ(3, hs3->ProtocolVersion());
        delete hs3;
    }
    // unknown magic -> nullptr (caller falls back to TCP)
    urma::UrmaHandshake* hsb =
        urma::CreateServerHandshakeByMagic(nullptr, magic_bad);
    EXPECT_EQ(nullptr, hsb);
}

// ---------------------------------------------------------------------------
// CreateClientHandshake picks the version from the gflag.
// ---------------------------------------------------------------------------
TEST(UrmaHandshakeTest, client_handshake_factory_respects_flag) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;

    urma::FLAGS_urma_client_handshake_version = 2;
    urma::UrmaHandshake* hs2 = urma::CreateClientHandshake(nullptr);
    if (hs2) {
        EXPECT_EQ(2, hs2->ProtocolVersion());
        delete hs2;
    }

    urma::FLAGS_urma_client_handshake_version = 3;
    urma::UrmaHandshake* hs3 = urma::CreateClientHandshake(nullptr);
    if (hs3) {
        EXPECT_EQ(3, hs3->ProtocolVersion());
        delete hs3;
    }
}

// ---------------------------------------------------------------------------
// 4-byte ACK: HELLO_ACK_URMA_OK bit.
// ---------------------------------------------------------------------------
TEST(UrmaHandshakeTest, ack_bit_is_urma_ok) {
    // The ACK is a 4-byte big-endian flags word; bit 0 means "I want URMA".
    // Verify the round-trip: host -> net -> host preserves the bit.
    uint32_t flags = 0x1;  // HELLO_ACK_URMA_OK
    uint32_t flags_be = butil::HostToNet32(flags);
    uint32_t flags_back = butil::NetToHost32(flags_be);
    EXPECT_EQ(flags, flags_back);
    EXPECT_NE(0u, flags_back & 0x1);
}

// ---------------------------------------------------------------------------
// ParsedHello field layout: covers the flattened segment (seg_* fields).
// ---------------------------------------------------------------------------
TEST(UrmaHandshakeTest, parsed_hello_segment_fields) {
    urma::ParsedHello p{};
    p.buffer_size = 8192;
    p.recv_buffer_cnt = 127;
    p.jetty_id = 42;
    p.tp_type = 1;
    p.seg_va = 0x1000;
    p.seg_len = 0x100000;
    p.seg_token_id = 7;
    EXPECT_EQ(8192u, p.buffer_size);
    EXPECT_EQ(127u, p.recv_buffer_cnt);
    EXPECT_EQ(42u, p.jetty_id);
    EXPECT_EQ(1u, p.tp_type);
    EXPECT_EQ(0x1000u, p.seg_va);
    EXPECT_EQ(0x100000u, p.seg_len);
    EXPECT_EQ(7u, p.seg_token_id);
}

TEST(UrmaHandshakeTest, rejects_invalid_resource_and_window_values) {
    urma::ParsedHello hello;
    hello.buffer_size = 8192;
    hello.recv_buffer_cnt = 127;
    hello.jetty_id = 1;
    hello.tp_type = URMA_CTP;
    hello.seg_va = 0x1000;
    hello.seg_len = 8192;
    EXPECT_TRUE(urma::ValidHello(hello));

    hello.recv_buffer_cnt = 2;
    EXPECT_FALSE(urma::ValidHello(hello));
    hello.recv_buffer_cnt = 127;
    hello.seg_len = 0;
    EXPECT_FALSE(urma::ValidHello(hello));
    hello.seg_len = 8192;
    hello.jetty_id = 0;
    EXPECT_FALSE(urma::ValidHello(hello));

    hello.jetty_id = 1;
    hello.seg_va = std::numeric_limits<uint64_t>::max() - 7;
    hello.seg_len = 8;
    EXPECT_FALSE(urma::ValidHello(hello));
}

TEST(UrmaHelperTest, selects_priority_matching_transport_path_type) {
    urma_device_attr_t attr{};
    attr.dev_cap.priority_info[3].tp_type.bs.rtp = 1;
    attr.dev_cap.priority_info[6].tp_type.bs.ctp = 1;

    EXPECT_EQ(3, urma::FindUrmaPriorityForTpType(attr, URMA_RTP));
    EXPECT_EQ(6, urma::FindUrmaPriorityForTpType(attr, URMA_CTP));
    EXPECT_EQ(-1, urma::FindUrmaPriorityForTpType(attr, URMA_UTP));
}

// ---------------------------------------------------------------------------
// SupportedByUrma: only baidu_std.
// ---------------------------------------------------------------------------
TEST(UrmaHelperTest, event_mode_polling_init_needs_no_provider) {
    gflags::FlagSaver flags;
    urma::FLAGS_urma_use_polling = false;
    EXPECT_EQ(0, urma::UrmaEndpoint::PollingModeInitialize(
        0, nullptr, nullptr, nullptr));
}

TEST(UrmaHandshakeTest, supported_by_urma_protocol_allowlist) {
    EXPECT_TRUE(urma::SupportedByUrma("baidu_std"));
    EXPECT_FALSE(urma::SupportedByUrma("http"));
    EXPECT_FALSE(urma::SupportedByUrma("hulu_pbrpc"));
    EXPECT_FALSE(urma::SupportedByUrma("nshead"));
}

// ---------------------------------------------------------------------------
// URMA mock smoke test: drives urma_init / device enumeration / context /
// jetty / post / poll. These tests rely on mock semantics and are skipped
// when the test binary links a real liburma provider.
// ---------------------------------------------------------------------------
class UrmaMockTest : public ::testing::Test {
protected:
    void SetUp() override {
        _saved_skip_urma_init = urma::g_skip_urma_init;
        _saved_urma_available =
            urma::g_urma_available.load(butil::memory_order_acquire);
        urma::g_skip_urma_init = false;

        urma_init_attr_t init_attr{};
        const urma_status_t status = urma_init(&init_attr);
        ASSERT_TRUE(status == URMA_SUCCESS || status == URMA_EEXIST);
        _owns_urma_init = status == URMA_SUCCESS;

        int num_devices = 0;
        urma_device_t** devices = urma_get_device_list(&num_devices);
        ASSERT_NE(nullptr, devices);
        ASSERT_GT(num_devices, 0);
        const bool using_mock =
            strcmp(devices[0]->name, "mock_urma_device") == 0;
        urma_free_device_list(devices);
        if (!using_mock) {
            if (_owns_urma_init) {
                EXPECT_EQ(URMA_SUCCESS, urma_uninit());
                _owns_urma_init = false;
            }
            GTEST_SKIP() << "UrmaMockTest requires the URMA link-time mock";
        }
    }

    void TearDown() override {
        if (_owns_urma_init) {
            EXPECT_EQ(URMA_SUCCESS, urma_uninit());
        }
        urma::g_skip_urma_init = _saved_skip_urma_init;
        urma::g_urma_available.store(_saved_urma_available,
                                     butil::memory_order_release);
    }

private:
    bool _owns_urma_init{false};
    bool _saved_skip_urma_init{true};
    bool _saved_urma_available{true};
};

TEST_F(UrmaMockTest, init_and_enumerate_device) {
    urma_init_attr_t init_attr{};
    EXPECT_EQ(URMA_EEXIST, urma_init(&init_attr));

    int num_devices = 0;
    urma_device_t** devices = urma_get_device_list(&num_devices);
    ASSERT_NE(nullptr, devices);
    ASSERT_GE(num_devices, 1);
    EXPECT_STREQ("mock_urma_device", devices[0]->name);
    urma_free_device_list(devices);
}

TEST_F(UrmaMockTest, create_context_and_query_device) {
    int num_devices = 0;
    urma_device_t** devices = urma_get_device_list(&num_devices);
    ASSERT_NE(nullptr, devices);
    ASSERT_GE(num_devices, 1);

    uint32_t eid_cnt = 0;
    urma_eid_info_t* eids = urma_get_eid_list(devices[0], &eid_cnt);
    ASSERT_NE(nullptr, eids);
    ASSERT_GE(eid_cnt, 1u);
    urma_free_eid_list(eids);

    urma_context_t* ctx = urma_create_context(devices[0], 0);
    ASSERT_NE(nullptr, ctx);

    urma_device_attr_t attr{};
    ASSERT_EQ(URMA_SUCCESS, urma_query_device(devices[0], &attr));
    EXPECT_GE(attr.dev_cap.max_jfc, 1u);
    EXPECT_GE(attr.dev_cap.max_jetty, 1u);

    EXPECT_EQ(URMA_SUCCESS, urma_delete_context(ctx));
    urma_free_device_list(devices);
}

TEST_F(UrmaMockTest, rejects_send_without_target_jetty) {
    // A SEND without a target jetty is invalid. Keeping the mock strict here
    // prevents tests from relying on input that a real provider cannot post.
    int num_devices = 0;
    urma_device_t** devices = urma_get_device_list(&num_devices);
    ASSERT_NE(nullptr, devices);
    ASSERT_GE(num_devices, 1);
    uint32_t eid_cnt = 0;
    urma_eid_info_t* eids = urma_get_eid_list(devices[0], &eid_cnt);
    urma_free_eid_list(eids);
    urma_context_t* ctx = urma_create_context(devices[0], 0);
    ASSERT_NE(nullptr, ctx);

    urma_jfce_t* jfce = urma_create_jfce(ctx);
    ASSERT_NE(nullptr, jfce);
    urma_jfc_cfg_t jfc_cfg{};
    jfc_cfg.depth = 16;
    jfc_cfg.jfce = jfce;
    urma_jfc_t* jfc = urma_create_jfc(ctx, &jfc_cfg);
    ASSERT_NE(nullptr, jfc);

    urma_jfr_cfg_t jfr_cfg{};
    jfr_cfg.depth = 16;
    jfr_cfg.trans_mode = URMA_TM_RM;
    jfr_cfg.max_sge = 1;
    jfr_cfg.min_rnr_timer = URMA_TYPICAL_MIN_RNR_TIMER;
    jfr_cfg.jfc = jfc;
    urma_jfr_t* jfr = urma_create_jfr(ctx, &jfr_cfg);
    ASSERT_NE(nullptr, jfr);

    urma_jetty_cfg_t jetty_cfg{};
    jetty_cfg.flag.bs.share_jfr = 1;
    jetty_cfg.jfs_cfg.depth = 16;
    jetty_cfg.jfs_cfg.trans_mode = URMA_TM_RM;
    jetty_cfg.jfs_cfg.priority = URMA_MAX_PRIORITY;
    jetty_cfg.jfs_cfg.max_sge = 1;
    jetty_cfg.jfs_cfg.rnr_retry = URMA_TYPICAL_RNR_RETRY;
    jetty_cfg.jfs_cfg.err_timeout = URMA_TYPICAL_ERR_TIMEOUT;
    jetty_cfg.jfs_cfg.jfc = jfc;
    jetty_cfg.shared.jfr = jfr;
    jetty_cfg.shared.jfc = jfc;
    urma_jetty_t* jetty = urma_create_jetty(ctx, &jetty_cfg);
    ASSERT_NE(nullptr, jetty);

    urma_jfs_wr_t wr{};
    memset(&wr, 0, sizeof(wr));
    wr.opcode = URMA_OPC_SEND;
    wr.flag.bs.complete_enable = 1;
    wr.user_ctx = 0xABCD;
    wr.next = nullptr;
    urma_jfs_wr_t* bad = nullptr;
    EXPECT_EQ(URMA_EINVAL, urma_post_jetty_send_wr(jetty, &wr, &bad));
    EXPECT_EQ(&wr, bad);

    urma_cr_t crs[4];
    EXPECT_EQ(0, urma_poll_jfc(jfc, 4, crs));

    urma_delete_jetty(jetty);
    urma_delete_jfr(jfr);
    urma_delete_jfc(jfc);
    urma_delete_jfce(jfce);
    urma_delete_context(ctx);
    urma_free_device_list(devices);
}

TEST_F(UrmaMockTest,
       paired_send_is_bidirectional_and_separates_immediate_credit) {
    int num_devices = 0;
    urma_device_t** devices = urma_get_device_list(&num_devices);
    ASSERT_NE(nullptr, devices);
    ASSERT_GT(num_devices, 0);
    urma_context_t* ctx = urma_create_context(devices[0], 0);
    ASSERT_NE(nullptr, ctx);

    urma_jfce_t* sender_jfce = urma_create_jfce(ctx);
    urma_jfce_t* receiver_jfce = urma_create_jfce(ctx);
    ASSERT_NE(nullptr, sender_jfce);
    ASSERT_NE(nullptr, receiver_jfce);
    urma_jfc_cfg_t sender_jfc_cfg{};
    sender_jfc_cfg.depth = 8;
    sender_jfc_cfg.jfce = sender_jfce;
    urma_jfc_t* sender_jfc = urma_create_jfc(ctx, &sender_jfc_cfg);
    ASSERT_NE(nullptr, sender_jfc);
    urma_jfc_cfg_t receiver_jfc_cfg{};
    receiver_jfc_cfg.depth = 8;
    receiver_jfc_cfg.jfce = receiver_jfce;
    urma_jfc_t* receiver_jfc = urma_create_jfc(ctx, &receiver_jfc_cfg);
    ASSERT_NE(nullptr, receiver_jfc);

    urma_jfr_cfg_t sender_jfr_cfg{};
    sender_jfr_cfg.depth = 4;
    sender_jfr_cfg.trans_mode = URMA_TM_RM;
    sender_jfr_cfg.max_sge = 1;
    sender_jfr_cfg.jfc = sender_jfc;
    urma_jfr_t* sender_jfr = urma_create_jfr(ctx, &sender_jfr_cfg);
    ASSERT_NE(nullptr, sender_jfr);
    urma_jfr_cfg_t receiver_jfr_cfg = sender_jfr_cfg;
    receiver_jfr_cfg.jfc = receiver_jfc;
    urma_jfr_t* receiver_jfr = urma_create_jfr(ctx, &receiver_jfr_cfg);
    ASSERT_NE(nullptr, receiver_jfr);

    auto create_jetty = [&](urma_jfc_t* jfc, urma_jfr_t* jfr) {
        urma_jetty_cfg_t cfg{};
        cfg.flag.bs.share_jfr = 1;
        cfg.jfs_cfg.depth = 4;
        cfg.jfs_cfg.trans_mode = URMA_TM_RM;
        cfg.jfs_cfg.max_sge = 1;
        cfg.jfs_cfg.jfc = jfc;
        cfg.shared.jfr = jfr;
        cfg.shared.jfc = jfc;
        return urma_create_jetty(ctx, &cfg);
    };
    urma_jetty_t* sender = create_jetty(sender_jfc, sender_jfr);
    urma_jetty_t* receiver = create_jetty(receiver_jfc, receiver_jfr);
    ASSERT_NE(nullptr, sender);
    ASSERT_NE(nullptr, receiver);

    urma_rjetty_t remote{};
    remote.jetty_id = receiver->jetty_id;
    remote.trans_mode = URMA_TM_RM;
    remote.type = URMA_JETTY;
    remote.tp_type = URMA_CTP;
    urma_token_t token{};
    urma_target_jetty_t* target =
        urma_import_jetty(ctx, &remote, &token);
    ASSERT_NE(nullptr, target);

    char recv_buf[64]{};
    urma_sge_t recv_sge{
        reinterpret_cast<uint64_t>(recv_buf), sizeof(recv_buf), nullptr,
        nullptr};
    urma_sg_t recv_sg{&recv_sge, 1};
    urma_jfr_wr_t recv_wr{recv_sg, 99, nullptr};
    char credit_recv_buf[1]{};
    urma_sge_t credit_recv_sge{
        reinterpret_cast<uint64_t>(credit_recv_buf),
        sizeof(credit_recv_buf), nullptr, nullptr};
    urma_sg_t credit_recv_sg{&credit_recv_sge, 1};
    urma_jfr_wr_t credit_recv_wr{credit_recv_sg, 100, nullptr};
    recv_wr.next = &credit_recv_wr;
    urma_jfr_wr_t* bad_recv = nullptr;
    ASSERT_EQ(URMA_SUCCESS,
              urma_post_jfr_wr(receiver_jfr, &recv_wr, &bad_recv));

    const char payload[] = "urma-payload";
    urma_sge_t send_sge{
        reinterpret_cast<uint64_t>(payload), sizeof(payload), nullptr,
        nullptr};
    urma_sg_t send_sg{&send_sge, 1};
    urma_jfs_wr_t send_wr{};
    send_wr.opcode = URMA_OPC_SEND;
    send_wr.flag.bs.complete_enable = 1;
    send_wr.tjetty = target;
    send_wr.user_ctx = 7;
    send_wr.send.src = send_sg;
    urma_jfs_wr_t credit_wr{};
    credit_wr.opcode = URMA_OPC_SEND_IMM;
    credit_wr.flag.bs.complete_enable = 1;
    credit_wr.tjetty = target;
    credit_wr.user_ctx = 8;
    credit_wr.send.imm_data = 13;
    send_wr.next = &credit_wr;
    urma_jfs_wr_t* bad_send = nullptr;
    ASSERT_EQ(URMA_SUCCESS,
              urma_post_jetty_send_wr(sender, &send_wr, &bad_send));

    urma_cr_t sender_cr[2]{};
    ASSERT_EQ(2, urma_poll_jfc(sender_jfc, 2, sender_cr));
    EXPECT_EQ(0, sender_cr[0].flag.bs.s_r);
    EXPECT_EQ(7u, sender_cr[0].user_ctx);
    EXPECT_EQ(0, sender_cr[1].flag.bs.s_r);
    EXPECT_EQ(8u, sender_cr[1].user_ctx);

    urma_cr_t receiver_cr[2]{};
    ASSERT_EQ(2, urma_poll_jfc(receiver_jfc, 2, receiver_cr));
    EXPECT_EQ(1, receiver_cr[0].flag.bs.s_r);
    EXPECT_EQ(URMA_CR_OPC_SEND, receiver_cr[0].opcode);
    EXPECT_EQ(0u, receiver_cr[0].imm_data);
    EXPECT_EQ(sizeof(payload), receiver_cr[0].completion_len);
    EXPECT_EQ(0, memcmp(payload, recv_buf, sizeof(payload)));
    EXPECT_EQ(1, receiver_cr[1].flag.bs.s_r);
    EXPECT_EQ(URMA_CR_OPC_SEND_WITH_IMM, receiver_cr[1].opcode);
    EXPECT_EQ(13u, receiver_cr[1].imm_data);
    EXPECT_EQ(0u, receiver_cr[1].completion_len);

    // Exercise the response direction as well. Production posts all receive
    // WRs through the shared JFR.
    urma_rjetty_t sender_remote = remote;
    sender_remote.jetty_id = sender->jetty_id;
    urma_target_jetty_t* sender_target =
        urma_import_jetty(ctx, &sender_remote, &token);
    ASSERT_NE(nullptr, sender_target);
    char response_buf[64]{};
    urma_sge_t response_recv_sge{
        reinterpret_cast<uint64_t>(response_buf), sizeof(response_buf),
        nullptr, nullptr};
    urma_sg_t response_recv_sg{&response_recv_sge, 1};
    urma_jfr_wr_t response_recv_wr{response_recv_sg, 101, nullptr};
    ASSERT_EQ(URMA_SUCCESS,
              urma_post_jfr_wr(sender_jfr, &response_recv_wr, &bad_recv));

    const char response[] = "urma-response";
    urma_sge_t response_send_sge{
        reinterpret_cast<uint64_t>(response), sizeof(response), nullptr,
        nullptr};
    urma_sg_t response_send_sg{&response_send_sge, 1};
    urma_jfs_wr_t response_send_wr{};
    response_send_wr.opcode = URMA_OPC_SEND;
    response_send_wr.flag.bs.complete_enable = 1;
    response_send_wr.tjetty = sender_target;
    response_send_wr.user_ctx = 9;
    response_send_wr.send.src = response_send_sg;
    ASSERT_EQ(URMA_SUCCESS,
              urma_post_jetty_send_wr(receiver, &response_send_wr, &bad_send));

    urma_cr_t response_send_cr{};
    ASSERT_EQ(1, urma_poll_jfc(receiver_jfc, 1, &response_send_cr));
    EXPECT_EQ(0, response_send_cr.flag.bs.s_r);
    EXPECT_EQ(9u, response_send_cr.user_ctx);

    urma_cr_t response_recv_cr{};
    ASSERT_EQ(1, urma_poll_jfc(sender_jfc, 1, &response_recv_cr));
    EXPECT_EQ(1, response_recv_cr.flag.bs.s_r);
    EXPECT_EQ(URMA_CR_OPC_SEND, response_recv_cr.opcode);
    EXPECT_EQ(sizeof(response), response_recv_cr.completion_len);
    EXPECT_EQ(0, memcmp(response, response_buf, sizeof(response)));

    urma_unimport_jetty(sender_target);
    urma_unimport_jetty(target);
    urma_delete_jetty(receiver);
    urma_delete_jetty(sender);
    urma_delete_jfr(receiver_jfr);
    urma_delete_jfr(sender_jfr);
    urma_delete_jfc(receiver_jfc);
    urma_delete_jfc(sender_jfc);
    urma_delete_jfce(receiver_jfce);
    urma_delete_jfce(sender_jfce);
    urma_delete_context(ctx);
    urma_free_device_list(devices);
}


namespace {
std::mutex connection_test_mutex;
std::map<SocketId, butil::IOBuf> connection_received;
std::map<SocketId, bthread_tag_t> connection_received_tag;
int connection_errors = 0;
bool close_connection_on_callback = false;

bool ConnectionDelivered(SocketUniquePtr& socket,
                         const urma::UrmaConnection* connection,
                         butil::IOBuf data,
                         InputMessageClosure* last_msg) {
    EXPECT_EQ(nullptr, last_msg);
    const SocketId id = socket->id();
    std::lock_guard<std::mutex> lock(connection_test_mutex);
    connection_received[id].append(data.movable());
    connection_received_tag[id] = bthread_self_tag();
    if (close_connection_on_callback) {
        const_cast<urma::UrmaConnection*>(connection)->Close();
    }
    return true;
}

void ConnectionError(SocketId, const urma::UrmaConnectionHandle& connection, int) {
    std::lock_guard<std::mutex> lock(connection_test_mutex);
    ++connection_errors;
    if (close_connection_on_callback) {
        connection->Close();
    }
}

class ResourceEchoService : public test::EchoService {
public:
    std::function<void(const std::string&)> on_echo;
    void Echo(google::protobuf::RpcController* base, const test::EchoRequest* req,
              test::EchoResponse* resp, google::protobuf::Closure* done) override {
        brpc::ClosureGuard guard(done);
        auto* cntl = static_cast<brpc::Controller*>(base);
        resp->set_message(req->message());
        cntl->response_attachment().append(cntl->request_attachment());
        if (on_echo) {
            on_echo(req->message());
        }
    }
};

}  // namespace

class UrmaConnectionTest : public ::testing::Test {
protected:
    struct MockHooks {
        void (*fail_send_after)(int, int) = nullptr;
        void (*hold_send_eagain)(bool) = nullptr;
        int (*send_eagain_hits)() = nullptr;
        void (*hold_send_imm_eagain)(bool) = nullptr;
        int (*send_imm_eagain_hits)() = nullptr;
        void (*fail_send_imm_status)(int, int) = nullptr;
        void (*fail_next_jetty_import)() = nullptr;
        void (*fail_jetty_delete_status)(int, int) = nullptr;
        void (*fail_jfc_delete_consumed)(int) = nullptr;
        int (*jfc_delete_calls)() = nullptr;
        int (*jfc_invalid_delete_calls)() = nullptr;
        void (*pause_send_copy)(bool) = nullptr;
        bool (*send_copy_entered)() = nullptr;
    };

    struct ConnSlot {
        SocketUniquePtr socket;
        SocketId id = INVALID_SOCKET_ID;
        urma::UrmaConnectionHandle conn;
        urma::UrmaConnectionDescription desc;
        void CloseAndReset() {
            if (conn) conn->Close();
            conn.reset();
            if (socket) socket->SetFailed();
            socket.reset();
        }
        ~ConnSlot() { CloseAndReset(); }
    };

    template <typename Fn>
    static bool LoadMock(Fn* out, const char* name) {
        *out = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, name));
        return *out != nullptr;
    }

    template <typename Pred>
    static bool WaitUntil(Pred pred, int timeout_ms = 1000) {
        for (int i = 0; i < timeout_ms; ++i) {
            if (pred()) return true;
            usleep(1000);
        }
        return pred();
    }

    static size_t ReceivedSize(SocketId id) {
        std::lock_guard<std::mutex> lock(connection_test_mutex);
        return connection_received[id].size();
    }
    static std::string ReceivedString(SocketId id) {
        std::lock_guard<std::mutex> lock(connection_test_mutex);
        return connection_received[id].to_string();
    }
    static bthread_tag_t ReceivedTag(SocketId id) {
        std::lock_guard<std::mutex> lock(connection_test_mutex);
        return connection_received_tag[id];
    }
    static int ErrorCount() {
        std::lock_guard<std::mutex> lock(connection_test_mutex);
        return connection_errors;
    }
    static bool WaitReceived(SocketId id, size_t expected, int timeout_ms = 1000) {
        return WaitUntil([&] { return ReceivedSize(id) >= expected; }, timeout_ms);
    }
    static ssize_t CutOne(const urma::UrmaConnectionHandle& conn, butil::IOBuf* buf) {
        butil::IOBuf* data[] = {buf};
        return conn->CutFromIOBufList(data, 1);
    }

    void ResetMockHooks() {
        if (!hooks_loaded) return;
        hooks.fail_send_after(-1, static_cast<int>(URMA_EINVAL));
        hooks.hold_send_eagain(false);
        hooks.hold_send_imm_eagain(false);
        hooks.fail_send_imm_status(0, static_cast<int>(URMA_EINVAL));
        hooks.fail_jetty_delete_status(0, EBUSY);
        hooks.fail_jfc_delete_consumed(0);
        hooks.pause_send_copy(false);
    }

    void CreateStandaloneProvider(
            std::unique_ptr<urma::UrmaConnectionProvider>* out) {
        ASSERT_EQ(0, urma::CreateUrmaConnectionProvider(
            urma::UrmaResourceMode::DEDICATED, out));
        ASSERT_EQ(0, (*out)->Initialize({ConnectionDelivered, ConnectionError}));
    }

    void CreateSlot(urma::UrmaConnectionProvider* prov,
                    urma::UrmaConnectionRole role,
                    bthread_tag_t tag,
                    ConnSlot* slot,
                    SocketUser* user = nullptr) {
        SocketOptions sopt;
        sopt.user = user;
        ASSERT_EQ(0, Socket::Create(sopt, &slot->id));
        ASSERT_EQ(0, Socket::Address(slot->id, &slot->socket));
        urma::UrmaConnectionOptions opts;
        opts.socket_id = slot->id;
        opts.role = role;
        opts.tag = tag;
        ASSERT_EQ(0, prov->CreateConnection(opts, &slot->conn));
        ASSERT_EQ(0, slot->conn->GetLocalDescription(&slot->desc));
    }

    void BindPair(ConnSlot* sender, ConnSlot* receiver, bool enable_rx = true) {
        ASSERT_EQ(0, sender->conn->ImportPeer(receiver->desc));
        ASSERT_EQ(0, receiver->conn->ImportPeer(sender->desc));
        if (enable_rx) {
            ASSERT_EQ(0, sender->conn->EnableReceive());
            ASSERT_EQ(0, receiver->conn->EnableReceive());
        }
    }

    void CreateBoundPair(urma::UrmaConnectionProvider* prov,
                         ConnSlot* sender, ConnSlot* receiver,
                         bool enable_rx = true) {
        CreateSlot(prov, urma::UrmaConnectionRole::CLIENT, 0, sender);
        CreateSlot(prov, urma::UrmaConnectionRole::SERVER, 0, receiver);
        BindPair(sender, receiver, enable_rx);
    }

    void MakeUrmaEndpointSocket(SocketUniquePtr* socket,
                                UrmaTransport** transport,
                                urma::UrmaEndpoint** endpoint,
                                butil::fd_guard* peer_fd = nullptr) {
        int fd = -1;
        if (peer_fd) {
            int fds[2];
            ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
            fd = fds[0];
            peer_fd->reset(fds[1]);
        }
        SocketOptions options;
        options.fd = fd;
        options.socket_mode = SOCKET_MODE_URMA;
        options.need_on_edge_trigger = (fd >= 0);
        SocketId id = INVALID_SOCKET_ID;
        ASSERT_EQ(0, Socket::Create(options, &id));
        ASSERT_EQ(0, Socket::Address(id, socket));
        *transport = static_cast<UrmaTransport*>((*socket)->_transport.get());
        ASSERT_NE(nullptr, *transport);
        *endpoint = (*transport)->GetUrmaEp();
        ASSERT_NE(nullptr, *endpoint);
    }

    static butil::IOBuf MakeRegisteredPayload(
            size_t len, char fill,
            const std::shared_ptr<butil::atomic<int>>& released) {
        char* mem = new char[len];
        memset(mem, fill, len);
        const uint64_t seg = urma::RegisterMemoryForUrma(mem, len);
        EXPECT_NE(0u, seg);
        butil::IOBuf payload;
        payload.append_user_data_with_meta(
            mem, len,
            [released](void* p) {
                if (released) {
                    released->fetch_add(1, butil::memory_order_release);
                }
                urma::DeregisterMemoryForUrma(p);
                delete[] static_cast<char*>(p);
            },
            seg);
        return payload;
    }

    // Stage a tracked registered user buffer in conn's _sbuf across Close()
    // so the buffer remains retained until work-queue teardown completes.
    void StagePausedSend(const urma::UrmaConnectionHandle& conn,
                         const std::shared_ptr<butil::atomic<int>>& released) {
        butil::IOBuf payload = MakeRegisteredPayload(64, 's', released);
        hooks.pause_send_copy(true);
        std::thread sender([&, c = conn] { (void)CutOne(c, &payload); });
        const bool entered = WaitUntil([&] { return hooks.send_copy_entered(); });
        conn->Close();
        hooks.pause_send_copy(false);
        sender.join();
        ASSERT_TRUE(entered);
        EXPECT_EQ(0, released->load(butil::memory_order_acquire));
    }

    static size_t SendRepeated(const urma::UrmaConnectionHandle& conn,
                               const butil::IOBuf& seed,
                               size_t target,
                               int max_retries = 500) {
        size_t sent = 0;
        butil::IOBuf payload;
        for (int retries = 0; sent < target && retries < max_retries;) {
            if (payload.empty()) payload = seed;
            const ssize_t n = CutOne(conn, &payload);
            if (n > 0) {
                sent += static_cast<size_t>(n);
                retries = 0;
                continue;
            }
            EXPECT_EQ(EAGAIN, errno);
            if (errno != EAGAIN) break;
            ++retries;
            usleep(1000);
        }
        return sent;
    }

    static void StartUrmaEchoServer(brpc::Server* server,
                                    test::EchoService* service) {
        ASSERT_EQ(0, server->AddService(service, brpc::SERVER_DOESNT_OWN_SERVICE));
        brpc::ServerOptions sopt;
        sopt.socket_mode = SOCKET_MODE_URMA;
        ASSERT_EQ(0, server->Start("127.0.0.1:0", &sopt));
    }

    static void InitUrmaChannel(brpc::Channel* ch, const brpc::Server& server,
                                const std::string& group,
                                int timeout_ms = 3000) {
        brpc::ChannelOptions copt;
        copt.socket_mode = SOCKET_MODE_URMA;
        copt.connection_group = group;
        copt.timeout_ms = timeout_ms;
        copt.max_retry = 0;
        ASSERT_EQ(0, ch->Init(server.listen_address(), &copt));
    }

    static void CallEcho(test::EchoService_Stub* stub, const std::string& msg,
                         const std::string& body = "",
                         brpc::Controller* cntl_out = nullptr,
                         test::EchoResponse* resp_out = nullptr) {
        brpc::Controller local_cntl;
        test::EchoResponse local_resp;
        brpc::Controller* cntl = cntl_out ? cntl_out : &local_cntl;
        test::EchoResponse* resp = resp_out ? resp_out : &local_resp;
        test::EchoRequest req;
        req.set_message(msg);
        if (!body.empty()) cntl->request_attachment().append(body);
        stub->Echo(cntl, &req, resp, nullptr);
        if (!cntl_out) {
            EXPECT_FALSE(cntl->Failed()) << cntl->ErrorText();
            EXPECT_EQ(msg, resp->message());
            if (!body.empty()) {
                EXPECT_EQ(body, cntl->response_attachment().to_string());
            }
        }
    }

    void SetUp() override {
        if (!HasUrmaLinkTimeMock()) {
            GTEST_SKIP() << "Requires link-time mock";
        }
#define LOAD_URMA_MOCK(field) LoadMock(&hooks.field, "brpc_urma_mock_" #field)
        ASSERT_TRUE(
            LOAD_URMA_MOCK(fail_send_after) &&
            LOAD_URMA_MOCK(hold_send_eagain) &&
            LOAD_URMA_MOCK(send_eagain_hits) &&
            LOAD_URMA_MOCK(hold_send_imm_eagain) &&
            LOAD_URMA_MOCK(send_imm_eagain_hits) &&
            LOAD_URMA_MOCK(fail_send_imm_status) &&
            LOAD_URMA_MOCK(fail_next_jetty_import) &&
            LOAD_URMA_MOCK(fail_jetty_delete_status) &&
            LOAD_URMA_MOCK(fail_jfc_delete_consumed) &&
            LOAD_URMA_MOCK(jfc_delete_calls) &&
            LOAD_URMA_MOCK(jfc_invalid_delete_calls) &&
            LOAD_URMA_MOCK(pause_send_copy) &&
            LOAD_URMA_MOCK(send_copy_entered));
#undef LOAD_URMA_MOCK
        hooks_loaded = true;
        ResetMockHooks();

        urma::FLAGS_urma_buffer_size = 4096;
        urma::FLAGS_urma_buffer_count = 16384;
        if (urma::FLAGS_urma_max_sge <= 0) urma::FLAGS_urma_max_sge = 8;
        urma::FLAGS_urma_prepared_jetty_cnt = 0;
        urma::g_skip_urma_init = false;
        urma::GlobalUrmaInitializeOrDie();
        CreateStandaloneProvider(&provider);
        ASSERT_EQ(0, provider->InitializePollingMode(0, nullptr, nullptr, nullptr));
        CreateSlot(provider.get(), urma::UrmaConnectionRole::CLIENT, 0, &a_slot);
        CreateSlot(provider.get(), urma::UrmaConnectionRole::SERVER, 0, &b_slot);
        std::lock_guard<std::mutex> lock(connection_test_mutex);
        connection_received.clear();
        connection_received_tag.clear();
        connection_errors = 0;
        close_connection_on_callback = false;
    }

    void TearDown() override {
        ResetMockHooks();
        a_slot.CloseAndReset();
        b_slot.CloseAndReset();
        if (provider) {
            EXPECT_TRUE(WaitUntil([&] { return provider->Shutdown(); }));
        }
    }

    void Bind() { BindPair(&a_slot, &b_slot); }

    MockHooks hooks;
    bool hooks_loaded = false;
    std::unique_ptr<urma::UrmaConnectionProvider> provider;
    ConnSlot a_slot, b_slot;
};

TEST_F(UrmaConnectionTest, send_consumes_input_and_transfers_bytes) {
    Bind();
    butil::IOBuf first, second;
    first.append("first");
    second.append(std::string(9000, 'b'));
    butil::IOBuf* data[] = {&first, &second};
    ASSERT_EQ(9005, a_slot.conn->CutFromIOBufList(data, 2));
    EXPECT_TRUE(first.empty());
    EXPECT_TRUE(second.empty());
    ASSERT_TRUE(WaitReceived(b_slot.id, 9005));
    EXPECT_EQ("first" + std::string(9000, 'b'), ReceivedString(b_slot.id));
    EXPECT_EQ(0, ErrorCount());
}

TEST_F(UrmaConnectionTest, validates_preconditions_and_import_contract) {
    // Empty input returns 0 and WaitWritable fails with ENOTCONN before import.
    butil::IOBuf empty;
    EXPECT_EQ(0, CutOne(a_slot.conn, &empty));
    const timespec deadline = butil::milliseconds_from_now(10);
    EXPECT_EQ(-1, a_slot.conn->WaitWritable(
        a_slot.socket->_epollout_butex,
        a_slot.socket->_epollout_butex->load(), &deadline));
    EXPECT_EQ(ENOTCONN, errno);

    // Out-of-range bthread tags are rejected by CreateConnection().
    const int ntags = FLAGS_task_group_ntags > 0 ? FLAGS_task_group_ntags : 1;
    for (bthread_tag_t bad_tag : {-1, ntags, ntags + 3}) {
        urma::UrmaConnectionOptions opts;
        opts.socket_id = a_slot.id;
        opts.tag = bad_tag;
        urma::UrmaConnectionHandle handle;
        errno = 0;
        EXPECT_EQ(-1, provider->CreateConnection(opts, &handle));
        EXPECT_EQ(EINVAL, errno);
        EXPECT_FALSE(handle);
    }

    // Invalid peer description returns EPROTO; failed import seals with EPIPE.
    auto bad_desc = b_slot.desc;
    bad_desc.recv_buffer_size = 1;
    EXPECT_EQ(-1, a_slot.conn->ImportPeer(bad_desc));
    EXPECT_EQ(EPROTO, errno);
    bad_desc = b_slot.desc;
    bad_desc.segment.va = std::numeric_limits<uint64_t>::max();
    bad_desc.segment.length = 2;
    EXPECT_EQ(-1, a_slot.conn->ImportPeer(bad_desc));
    EXPECT_EQ(EPROTO, errno);

    hooks.fail_next_jetty_import();
    EXPECT_EQ(-1, a_slot.conn->ImportPeer(b_slot.desc));
    EXPECT_EQ(-1, a_slot.conn->ImportPeer(b_slot.desc));
    EXPECT_EQ(EPIPE, errno);
    EXPECT_FALSE(a_slot.conn->IsWritable());
}

TEST_F(UrmaConnectionTest, send_error_and_sge_rollback_preserve_unsent_inputs) {
    // 1. Provider failure on WR 0 restores multi-IOBuf inputs intact.
    if (urma::GetUrmaMaxSge() >= 3) {
        ConnSlot s, r;
        CreateBoundPair(provider.get(), &s, &r);
        butil::IOBuf first, empty, second, third;
        first.append("first");
        second.append("second");
        third.append(std::string(6000, 't'));
        butil::IOBuf* data[] = {&first, &empty, &second, &third};
        hooks.fail_send_after(0, static_cast<int>(URMA_EINVAL));
        EXPECT_EQ(-1, s.conn->CutFromIOBufList(data, 4));
        EXPECT_EQ(EIO, errno);
        EXPECT_EQ("first", first.to_string());
        EXPECT_TRUE(empty.empty());
        EXPECT_EQ("second", second.to_string());
        EXPECT_EQ(std::string(6000, 't'), third.to_string());
    }

    // 2. Unregistered SGE rolls back without failing the connection; a full
    //    prefix before an unregistered tail still sends; mid-batch post failure
    //    keeps unsent suffix, fails further writes & WaitWritable with EIO, and
    //    delivers the submitted prefix.
    b_slot.desc.recv_buffer_size = 1024;
    Bind();
    if (urma::GetUrmaMaxSge() >= 2) {
        butil::IOBuf good, bad;
        good.append("registered-prefix");
        char unregistered[] = "unregistered-tail";
        bad.append_user_data(unregistered, sizeof(unregistered), [](void*) {});
        butil::IOBuf* data[] = {&good, &bad};
        EXPECT_EQ(-1, a_slot.conn->CutFromIOBufList(data, 2));
        EXPECT_EQ(ERDMAMEM, errno);
        EXPECT_EQ("registered-prefix", good.to_string());
        EXPECT_EQ(sizeof(unregistered), bad.size());
        EXPECT_TRUE(a_slot.conn->IsWritable());
    }
    {
        butil::IOBuf good, bad;
        good.append(std::string(1024, 'g'));
        char unregistered[32] = {};
        bad.append_user_data(unregistered, sizeof(unregistered), [](void*) {});
        butil::IOBuf* data[] = {&good, &bad};
        EXPECT_EQ(1024, a_slot.conn->CutFromIOBufList(data, 2));
        EXPECT_TRUE(good.empty());
        EXPECT_EQ(32u, bad.size());
    }
    butil::IOBuf payload;
    payload.append(std::string(1024, 'a'));
    payload.append(std::string(1024, 'b'));
    const int errors_before = ErrorCount();
    hooks.fail_send_after(1, static_cast<int>(URMA_EINVAL));
    EXPECT_EQ(1024, CutOne(a_slot.conn, &payload));
    EXPECT_EQ(std::string(1024, 'b'), payload.to_string());
    EXPECT_FALSE(a_slot.conn->IsWritable());
    EXPECT_EQ(-1, CutOne(a_slot.conn, &payload));
    EXPECT_EQ(EIO, errno);
    const timespec deadline = butil::milliseconds_from_now(50);
    EXPECT_EQ(-1, a_slot.conn->WaitWritable(
        a_slot.socket->_epollout_butex,
        a_slot.socket->_epollout_butex->load(), &deadline));
    EXPECT_EQ(EIO, errno);
    ASSERT_TRUE(WaitReceived(b_slot.id, 2048));
    EXPECT_EQ(std::string(1024, 'g') + std::string(1024, 'a'),
              ReceivedString(b_slot.id));
    EXPECT_EQ(errors_before + 1, ErrorCount());
}

TEST_F(UrmaConnectionTest, send_eagain_backpressure_retries_without_failing_connection) {
    b_slot.desc.recv_buffer_size = 1024;
    Bind();

    // Immediate and partial URMA_EAGAIN with stale errno retry cleanly.
    butil::IOBuf single;
    single.append("retry-me");
    hooks.fail_send_after(0, static_cast<int>(URMA_EAGAIN));
    errno = ECONNRESET;
    EXPECT_EQ(-1, CutOne(a_slot.conn, &single));
    EXPECT_EQ(EAGAIN, errno);
    EXPECT_EQ("retry-me", single.to_string());
    EXPECT_FALSE(a_slot.conn->IsWritable());
    const timespec retry_deadline = butil::milliseconds_from_now(50);
    EXPECT_EQ(0, a_slot.conn->WaitWritable(
        a_slot.socket->_epollout_butex,
        a_slot.socket->_epollout_butex->load(), &retry_deadline));
    EXPECT_TRUE(a_slot.conn->IsWritable());

    butil::IOBuf multi;
    multi.append(std::string(1024, 'p'));
    multi.append(std::string(1024, 'q'));
    hooks.fail_send_after(1, static_cast<int>(URMA_EAGAIN));
    errno = ECONNRESET;
    EXPECT_EQ(1024, CutOne(a_slot.conn, &multi));
    EXPECT_EQ(EAGAIN, errno);
    EXPECT_EQ(std::string(1024, 'q'), multi.to_string());
    EXPECT_EQ(1024, CutOne(a_slot.conn, &multi));
    EXPECT_TRUE(multi.empty());
    ASSERT_TRUE(WaitReceived(b_slot.id, 2048));
    EXPECT_EQ(std::string(1024, 'p') + std::string(1024, 'q'),
              ReceivedString(b_slot.id));
    EXPECT_EQ(0, ErrorCount());

    // Sustained URMA_EAGAIN over live RPC throttles retries without busy-spinning.
    ResourceEchoService service;
    brpc::Server server;
    StartUrmaEchoServer(&server, &service);
    brpc::Channel channel;
    InitUrmaChannel(&channel, server, "sustained-eagain-test");
    test::EchoService_Stub stub(&channel);
    CallEcho(&stub, "warmup");

    hooks.hold_send_eagain(true);
    const std::string body(16384, 'e');
    brpc::Controller cntl;
    test::EchoResponse resp;
    std::thread caller([&] {
        CallEcho(&stub, "sustained-backpressure", body, &cntl, &resp);
    });
    ASSERT_TRUE(WaitUntil([&] { return hooks.send_eagain_hits() > 0; }));
    usleep(30000);
    const int hits_during_hold = hooks.send_eagain_hits();
    hooks.hold_send_eagain(false);
    caller.join();

    EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
    EXPECT_EQ("sustained-backpressure", resp.message());
    EXPECT_EQ(body, cntl.response_attachment().to_string());
    EXPECT_GE(hits_during_hold, 2);
    EXPECT_LE(hits_during_hold, 100);
    server.Stop(0);
    server.Join();
}

TEST_F(UrmaConnectionTest, close_does_not_wait_for_admitted_send_and_retains_user_data) {
    Bind();

    // 1. Registered user buffer stays pinned until DMA copy and TX CQE finish.
    auto released = std::make_shared<butil::atomic<int>>(0);
    butil::IOBuf payload = MakeRegisteredPayload(64, 'r', released);
    hooks.pause_send_copy(true);
    ssize_t sent = -1;
    std::thread sender([&, c = a_slot.conn] { sent = CutOne(c, &payload); });
    ASSERT_TRUE(WaitUntil([&] { return hooks.send_copy_entered(); }));
    usleep(20000);
    EXPECT_EQ(0, released->load(butil::memory_order_acquire));
    hooks.pause_send_copy(false);
    sender.join();
    EXPECT_EQ(64, sent);
    EXPECT_TRUE(payload.empty());
    ASSERT_TRUE(WaitUntil([&] { return released->load(butil::memory_order_acquire) == 1; }));
    ASSERT_TRUE(WaitReceived(b_slot.id, 64));
    EXPECT_EQ(std::string(64, 'r'), ReceivedString(b_slot.id));

    // 2. Close() returns promptly during paused in-flight send; later writes -> EPIPE.
    payload.append("in-flight");
    hooks.pause_send_copy(true);
    sent = -1;
    std::thread in_flight([&, c = a_slot.conn] { sent = CutOne(c, &payload); });
    ASSERT_TRUE(WaitUntil([&] { return hooks.send_copy_entered(); }));
    butil::atomic<bool> closed{false};
    std::thread closer([&, c = a_slot.conn] { c->Close(); closed.store(true); });
    EXPECT_TRUE(WaitUntil([&] { return closed.load(); }, 500));
    hooks.pause_send_copy(false);
    in_flight.join();
    closer.join();
    EXPECT_EQ(9, sent);
    EXPECT_FALSE(a_slot.conn->IsWritable());
    payload.append("after-close");
    EXPECT_EQ(-1, CutOne(a_slot.conn, &payload));
    EXPECT_EQ(EPIPE, errno);
    EXPECT_EQ("after-close", payload.to_string());
}

TEST_F(UrmaConnectionTest, close_is_idempotent_wakes_waiter_and_allows_socket_recycle) {
    // 1. Holding a UrmaConnectionHandle must not pin a recycled Socket.
    {
        struct RecycleObserver : SocketUser {
            bool recycled = false;
            void BeforeRecycle(Socket*) override { recycled = true; }
        } observer;
        ConnSlot slot;
        CreateSlot(provider.get(), urma::UrmaConnectionRole::CLIENT, 0, &slot, &observer);
        ASSERT_EQ(0, slot.conn->ImportPeer(b_slot.desc));
        slot.socket->SetFailed();
        slot.socket.reset();
        EXPECT_TRUE(observer.recycled);
    }

    // 2. Idempotent Close() wakes a blocked WaitWritable() caller with EPIPE.
    {
        ConnSlot slot;
        CreateSlot(provider.get(), urma::UrmaConnectionRole::CLIENT, 0, &slot);
        auto* wait = slot.socket->_epollout_butex;
        const int before_send = wait->load();
        auto peer = b_slot.desc;
        peer.recv_buffer_count = 3;  // 1 data credit + reserved ACK slots.
        ASSERT_EQ(0, slot.conn->ImportPeer(peer));
        ASSERT_EQ(0, slot.conn->EnableReceive());
        butil::IOBuf payload;
        payload.append("x");
        ASSERT_EQ(1, CutOne(slot.conn, &payload));
        ASSERT_TRUE(WaitUntil([&] { return wait->load() != before_send; }));
        const int expected = wait->load();
        int result = 0, error = 0;
        std::thread waiter([&] {
            const timespec dl = butil::seconds_from_now(2);
            result = slot.conn->WaitWritable(wait, expected, &dl);
            error = errno;
        });
        usleep(10000);
        slot.conn->Close();
        slot.conn->Close();
        waiter.join();
        EXPECT_NE(expected, wait->load());
        EXPECT_EQ(-1, result);
        EXPECT_EQ(EPIPE, error);
    }

    // 3. Receive and error callbacks can close their own connection cleanly.
    Bind();
    {
        std::lock_guard<std::mutex> lock(connection_test_mutex);
        close_connection_on_callback = true;
    }
    butil::IOBuf payload;
    payload.append("close-from-receive");
    ASSERT_EQ(18, CutOne(a_slot.conn, &payload));
    EXPECT_TRUE(WaitUntil([&] { return !b_slot.conn->IsWritable(); }));
    payload.append("close-from-error");
    hooks.fail_send_after(0, static_cast<int>(URMA_EINVAL));
    EXPECT_EQ(-1, CutOne(a_slot.conn, &payload));
    EXPECT_FALSE(a_slot.conn->IsWritable());
}

TEST_F(UrmaConnectionTest, enable_receive_defers_callbacks_and_ignores_stale_connection) {
    // 1. Early packets wait for EnableReceive() before delivery.
    ASSERT_EQ(0, a_slot.conn->ImportPeer(b_slot.desc));
    ASSERT_EQ(0, b_slot.conn->ImportPeer(a_slot.desc));
    butil::IOBuf early;
    early.append("early-before-enable");
    ASSERT_EQ(19, CutOne(a_slot.conn, &early));
    usleep(20000);
    EXPECT_EQ(0u, ReceivedSize(b_slot.id));
    ASSERT_EQ(0, b_slot.conn->EnableReceive());
    ASSERT_EQ(0, a_slot.conn->EnableReceive());
    ASSERT_TRUE(WaitReceived(b_slot.id, 19));
    EXPECT_EQ("early-before-enable", ReceivedString(b_slot.id));

    // 2. Endpoint rejects delivery before ESTABLISHED and ignores stale handles.
    SocketUniquePtr socket;
    UrmaTransport* transport = nullptr;
    urma::UrmaEndpoint* endpoint = nullptr;
    MakeUrmaEndpointSocket(&socket, &transport, &endpoint);
    ASSERT_EQ(0, endpoint->AllocateResources(urma::UrmaConnectionRole::SERVER));
    auto old = endpoint->PinConnection();
    ASSERT_TRUE(old);
    butil::IOBuf buf;
    buf.append("before-est");
    EXPECT_FALSE(urma::UrmaEndpoint::OnDeliver(socket, old.get(), buf.movable(), nullptr));
    EXPECT_TRUE(endpoint->_input_processor.read_buf().empty());

    endpoint->Reset();
    buf.append("unowned");
    EXPECT_FALSE(urma::UrmaEndpoint::OnDeliver(socket, nullptr, buf.movable(), nullptr));
    urma::UrmaEndpoint::OnConnectionError(socket->id(), {}, EIO);
    EXPECT_FALSE(socket->Failed());

    ASSERT_EQ(0, endpoint->AllocateResources(urma::UrmaConnectionRole::SERVER));
    ASSERT_TRUE(endpoint->CompleteHandshake(transport));
    buf.append("old data");
    EXPECT_FALSE(urma::UrmaEndpoint::OnDeliver(socket, old.get(), buf.movable(), nullptr));
    urma::UrmaEndpoint::OnConnectionError(socket->id(), old, EIO);
    EXPECT_TRUE(endpoint->_input_processor.read_buf().empty());
    EXPECT_FALSE(socket->Failed());
    socket->SetFailed();
}

TEST_F(UrmaConnectionTest, endpoint_tcp_fallback_and_urma_failed_isolation) {
    // 1. FallbackToTcp wakes reader, detaches _connection, ignores stale errors,
    //    and routes URMA_OFF writes to TCP.
    {
        butil::fd_guard peer;
        SocketUniquePtr socket;
        UrmaTransport* tp = nullptr;
        urma::UrmaEndpoint* ep = nullptr;
        MakeUrmaEndpointSocket(&socket, &tp, &ep, &peer);
        ASSERT_EQ(0, ep->AllocateResources(urma::UrmaConnectionRole::CLIENT));
        auto conn = ep->PinConnection();
        std::weak_ptr<urma::UrmaConnection> weak_conn = conn;
        int progress = Socket::PROGRESS_INIT;
        socket->_nevent.store(progress);
        ep->FallbackToTcp(tp, true);
        EXPECT_TRUE(socket->MoreReadEvents(&progress));
        EXPECT_FALSE(socket->MoreReadEvents(&progress));
        EXPECT_EQ(nullptr, ep->BorrowConnection());
        EXPECT_EQ(UrmaTransport::URMA_OFF, tp->_urma_state.load(butil::memory_order_acquire));

        urma::UrmaEndpoint::OnConnectionError(socket->id(), conn, EIO);
        EXPECT_FALSE(socket->Failed());
        conn.reset();
        EXPECT_TRUE(weak_conn.expired());

        butil::IOBuf tcp_buf;
        tcp_buf.append("tcp-fallback");
        EXPECT_EQ(12, tp->CutFromIOBuf(&tcp_buf));
        char probe[32]{};
        EXPECT_EQ(12, recv(peer, probe, sizeof(probe), MSG_DONTWAIT));
        EXPECT_EQ("tcp-fallback", std::string(probe, 12));
        socket->SetFailed();
    }

    // 2. OnConnectionError commits terminal URMA_FAILED, keeps borrowed handle
    //    returning EPIPE until socket recycle, and blocks TCP fallback/writes.
    {
        butil::fd_guard peer;
        SocketUniquePtr socket;
        UrmaTransport* tp = nullptr;
        urma::UrmaEndpoint* ep = nullptr;
        MakeUrmaEndpointSocket(&socket, &tp, &ep, &peer);
        ASSERT_EQ(0, ep->AllocateResources(urma::UrmaConnectionRole::CLIENT));
        ASSERT_TRUE(ep->CompleteHandshake(tp));
        socket->_nevent.store(Socket::PROGRESS_INIT);

        urma::UrmaConnection* borrowed = ep->BorrowConnection();
        std::weak_ptr<urma::UrmaConnection> weak_conn;
        {
            auto pinned = ep->PinConnection();
            weak_conn = pinned;
            urma::UrmaEndpoint::OnConnectionError(socket->id(), pinned, EIO);
        }
        EXPECT_TRUE(socket->Failed());
        EXPECT_EQ(UrmaTransport::URMA_FAILED, tp->_urma_state.load(butil::memory_order_acquire));
        EXPECT_EQ(urma::UrmaEndpoint::FAILED, ep->_state.load(butil::memory_order_acquire));
        ASSERT_FALSE(weak_conn.expired());
        EXPECT_FALSE(borrowed->IsWritable());

        ep->FallbackToTcp(tp, true);
        EXPECT_EQ(UrmaTransport::URMA_FAILED, tp->_urma_state.load(butil::memory_order_acquire));
        EXPECT_EQ(static_cast<int>(Socket::PROGRESS_INIT), socket->_nevent.load());
        EXPECT_FALSE(ep->CompleteHandshake(tp));

        butil::IOBuf single, list_buf;
        single.append("no-tcp");
        list_buf.append("no-tcp");
        butil::IOBuf* bufs[] = {&list_buf};
        EXPECT_EQ(-1, borrowed->CutFromIOBufList(bufs, 1));
        EXPECT_EQ(EPIPE, errno);
        EXPECT_EQ(-1, tp->CutFromIOBuf(&single));
        EXPECT_EQ(EIO, errno);
        EXPECT_EQ(-1, tp->CutFromIOBufList(bufs, 1));
        EXPECT_EQ(EIO, errno);
        butil::atomic<int> butex{0};
        EXPECT_EQ(1, tp->WaitEpollOut(&butex, false, butil::milliseconds_from_now(50)));
        char probe[32];
        EXPECT_EQ(-1, recv(peer, probe, sizeof(probe), MSG_DONTWAIT));
        EXPECT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK);

        socket.reset();
        EXPECT_TRUE(WaitUntil([&] { return weak_conn.expired(); }, 2000));
    }
}

TEST_F(UrmaConnectionTest, hardware_delete_retry_and_permanent_failure_retention) {
    // 1. Retryable busy delete codes (URMA_EAGAIN, EBUSY) drain on Shutdown().
    hooks.fail_jetty_delete_status(100, static_cast<int>(URMA_EAGAIN));
    b_slot.CloseAndReset();
    hooks.fail_jetty_delete_status(100, EBUSY);
    a_slot.CloseAndReset();
    EXPECT_FALSE(provider->Shutdown());
    hooks.fail_jetty_delete_status(100, static_cast<int>(URMA_EAGAIN));
    EXPECT_FALSE(provider->Shutdown());
    hooks.fail_jetty_delete_status(0, EBUSY);
    EXPECT_TRUE(provider->Shutdown());

    // 2. Retired busy resources reclaim at runtime while peers stay active;
    //    permanent JFC failure frees DMA buffers without double-deleting JFC;
    //    permanent jetty failure keeps staged DMA buffers pinned.
    auto run_staged = [&](int mode) {
        std::unique_ptr<urma::UrmaConnectionProvider> prov;
        CreateStandaloneProvider(&prov);
        ConnSlot peer, slot;
        CreateBoundPair(prov.get(), &peer, &slot, false);
        auto released = std::make_shared<butil::atomic<int>>(0);
        StagePausedSend(slot.conn, released);
        if (mode == 0) {
            hooks.fail_jetty_delete_status(1, EBUSY);
            slot.CloseAndReset();
            EXPECT_EQ(0, released->load(butil::memory_order_acquire));
            EXPECT_TRUE(WaitUntil([&] { return released->load(butil::memory_order_acquire) == 1; }));
            EXPECT_TRUE(peer.conn->IsWritable());
            peer.CloseAndReset();
            EXPECT_TRUE(prov->Shutdown());
        } else if (mode == 1) {
            hooks.fail_jfc_delete_consumed(1);
            slot.CloseAndReset();
            EXPECT_EQ(1, hooks.jfc_delete_calls());
            EXPECT_EQ(0, hooks.jfc_invalid_delete_calls());
            EXPECT_EQ(1, released->load(butil::memory_order_acquire));
            peer.CloseAndReset();
            EXPECT_FALSE(prov->Shutdown());
            EXPECT_FALSE(prov->Shutdown());
            EXPECT_EQ(2, hooks.jfc_delete_calls());
            EXPECT_EQ(0, hooks.jfc_invalid_delete_calls());
            hooks.fail_jfc_delete_consumed(0);
        } else {
            hooks.fail_jetty_delete_status(1, static_cast<int>(URMA_FAIL));
            slot.CloseAndReset();
            EXPECT_EQ(0, released->load(butil::memory_order_acquire));
            peer.CloseAndReset();
            EXPECT_FALSE(prov->Shutdown());
            EXPECT_EQ(0, released->load(butil::memory_order_acquire));
            hooks.fail_jetty_delete_status(0, EBUSY);
        }
    };
    run_staged(0);
    run_staged(1);
    run_staged(2);
}

TEST_F(UrmaConnectionTest, carrier_honors_explicit_connection_tag) {
    if (FLAGS_task_group_ntags < 2) GTEST_SKIP() << "Run with --task_group_ntags=2";
    ASSERT_EQ(0, bthread_setconcurrency_by_tag(8, 1));
    ASSERT_EQ(0, provider->InitializePollingMode(1, nullptr, nullptr, nullptr));
    ConnSlot tagged;
    CreateSlot(provider.get(), urma::UrmaConnectionRole::CLIENT, 1, &tagged);
    BindPair(&b_slot, &tagged);
    butil::IOBuf payload;
    payload.append("tagged");
    ASSERT_EQ(6, CutOne(b_slot.conn, &payload));
    ASSERT_TRUE(WaitReceived(tagged.id, 6));
    EXPECT_EQ("tagged", ReceivedString(tagged.id));
    EXPECT_EQ(1, ReceivedTag(tagged.id));
}

TEST_F(UrmaConnectionTest, multiconnection_rpc_preserves_v2_v3_and_credit_progress) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    urma::FLAGS_urma_sq_size = 128;
    urma::FLAGS_urma_rq_size = 128;
    ResourceEchoService service;
    brpc::Server server;
    StartUrmaEchoServer(&server, &service);

    for (int version : {2, 3}) {
        urma::FLAGS_urma_client_handshake_version = version;
        std::vector<std::unique_ptr<brpc::Channel>> channels(8);
        for (int i = 0; i < 8; ++i) {
            channels[i].reset(new brpc::Channel);
            InitUrmaChannel(channels[i].get(), server,
                            "v" + std::to_string(version) + "-" + std::to_string(i));
        }
        std::vector<std::thread> writers;
        for (int i = 0; i < 8; ++i) {
            writers.emplace_back([&, i] {
                test::EchoService_Stub stub(channels[i].get());
                // 6 * 100 KiB exceeds the 128-entry window and requires credit ACKs.
                for (int round = 0; round < 12; ++round) {
                    const std::string body(round % 2 ? 102400 : 64,
                                           static_cast<char>('a' + i));
                    CallEcho(&stub, "resource-contract", body);
                }
            });
        }
        for (auto& w : writers) w.join();
        for (const auto& ch : channels) {
            SocketUniquePtr sock;
            ASSERT_EQ(0, Socket::Address(ch->_server_id, &sock));
            auto* tp = static_cast<UrmaTransport*>(sock->_transport.get());
            ASSERT_NE(nullptr, tp);
            EXPECT_EQ(UrmaTransport::URMA_ON,
                      tp->_urma_state.load(butil::memory_order_acquire));
            EXPECT_EQ(urma::UrmaEndpoint::ESTABLISHED,
                      tp->_urma_ep->_state.load(butil::memory_order_acquire));
            EXPECT_EQ(version, tp->_urma_ep->_handshake_version);
        }
    }
    server.Stop(0);
    server.Join();
}

TEST_F(UrmaConnectionTest, sync_response_send_failure_does_not_deadlock_endpoint) {
    for (bool disable_bthread : {false, true}) {
        GFLAGS_NAMESPACE::FlagSaver flag_saver;
        urma::FLAGS_urma_disable_bthread = disable_bthread;
        ResourceEchoService service;
        service.on_echo = [&](const std::string& msg) {
            if (msg == "fail-response") {
                hooks.fail_send_after(0, static_cast<int>(URMA_EINVAL));
            }
        };
        brpc::Server server;
        StartUrmaEchoServer(&server, &service);
        brpc::Channel channel;
        InitUrmaChannel(&channel, server,
                        disable_bthread ? "sync-fail-inline" : "sync-fail-default", 2000);
        test::EchoService_Stub stub(&channel);
        CallEcho(&stub, "warmup");

        brpc::Controller fail_cntl;
        const int64_t start_us = butil::gettimeofday_us();
        CallEcho(&stub, "fail-response", "", &fail_cntl);
        EXPECT_TRUE(fail_cntl.Failed());
        EXPECT_LT((butil::gettimeofday_us() - start_us) / 1000, 1500);
        hooks.fail_send_after(-1, static_cast<int>(URMA_EINVAL));
        server.Stop(0);
        server.Join();
    }
}

TEST_F(UrmaConnectionTest, asymmetric_queues_and_credit_ack_eagain_make_progress) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    butil::IOBuf seed;
    seed.append(std::string(64, 'w'));

    // 1. Asymmetric SQ/RQ depths make one-way progress in both directions.
    auto run_one_way = [&](int s_sq, int s_rq, int r_sq, int r_rq, size_t wrs) {
        ConnSlot sender, receiver;
        urma::FLAGS_urma_sq_size = s_sq;
        urma::FLAGS_urma_rq_size = s_rq;
        CreateSlot(provider.get(), urma::UrmaConnectionRole::CLIENT, 0, &sender);
        urma::FLAGS_urma_sq_size = r_sq;
        urma::FLAGS_urma_rq_size = r_rq;
        CreateSlot(provider.get(), urma::UrmaConnectionRole::SERVER, 0, &receiver);
        BindPair(&sender, &receiver);
        const size_t target = wrs * 64;
        EXPECT_EQ(target, SendRepeated(sender.conn, seed, target));
        EXPECT_TRUE(WaitReceived(receiver.id, target));
    };
    run_one_way(64, 64, 256, 256, 300);
    run_one_way(256, 256, 64, 64, 200);

    // 2. Trailing credit ACK hitting URMA_EAGAIN retries without more CQEs.
    urma::FLAGS_urma_sq_size = 64;
    urma::FLAGS_urma_rq_size = 64;
    {
        ConnSlot sender, receiver;
        CreateBoundPair(provider.get(), &sender, &receiver);
        const size_t target = (64 - 3) * 64;
        hooks.hold_send_imm_eagain(true);
        ASSERT_EQ(target, SendRepeated(sender.conn, seed, target, 1000));
        ASSERT_TRUE(WaitReceived(receiver.id, target));
        ASSERT_GT(hooks.send_imm_eagain_hits(), 0);
        ASSERT_FALSE(sender.conn->IsWritable());

        hooks.hold_send_imm_eagain(false);
        EXPECT_TRUE(WaitUntil([&] { return sender.conn->IsWritable(); }));
        butil::IOBuf payload = seed;
        EXPECT_EQ(64, CutOne(sender.conn, &payload));
        EXPECT_TRUE(WaitReceived(receiver.id, target + 64));
    }

    // 3. Non-EAGAIN fatal SEND_IMM failure surfaces on_error.
    {
        ConnSlot sender, receiver;
        CreateBoundPair(provider.get(), &sender, &receiver);
        const int errors_before = ErrorCount();
        hooks.fail_send_imm_status(1, static_cast<int>(URMA_EINVAL));
        for (size_t i = 0; i < 40; ++i) {
            butil::IOBuf payload = seed;
            if (CutOne(sender.conn, &payload) < 0) break;
        }
        EXPECT_TRUE(WaitUntil([&] { return ErrorCount() > errors_before; }));
        hooks.fail_send_imm_status(0, static_cast<int>(URMA_EINVAL));
    }
}

TEST_F(UrmaConnectionTest, pool_deallocate_handles_pool_blocks_when_skip_urma_init_enabled) {
    butil::IOBuf pool_backed;
    std::thread allocator([&] { pool_backed.append(std::string(2048, 'z')); });
    allocator.join();
    ASSERT_FALSE(pool_backed.empty());
    ASSERT_NE(nullptr, urma::GetPoolSegFor(
        const_cast<char*>(pool_backed.backing_block(0).data())));

    const bool saved_skip = urma::g_skip_urma_init;
    urma::g_skip_urma_init = true;
    std::thread releaser([buf = std::move(pool_backed)]() mutable {
        buf.clear();
        butil::IOBuf non_pool;
        non_pool.append(std::string(2048, 'y'));
        non_pool.clear();
    });
    releaser.join();
    urma::g_skip_urma_init = saved_skip;
}

#else  // BRPC_WITH_URMA

// When URMA is not compiled in, the test file is a no-op so the build stays
// clean. The brpc_urma_unittest target still links (against brpc-shared which
// provides the empty stubs).

#endif  // BRPC_WITH_URMA

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    gflags::ParseCommandLineFlags(&argc, &argv, true);
#if BRPC_WITH_URMA
    urma::g_skip_urma_init = true;
    urma::g_urma_available.store(true, butil::memory_order_relaxed);
#endif
    return RUN_ALL_TESTS();
}
