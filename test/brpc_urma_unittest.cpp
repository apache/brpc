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
#include <limits>
#include <mutex>
#include <sstream>
#include <thread>
#include <map>
#include "bthread/butex.h"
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
#include "brpc/acceptor.h"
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

TEST(UrmaResourceModeTest, mode_is_fixed_until_explicit_startup_configuration) {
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
    if (!urma::IsUrmaAvailable()) {
        std::_Exit(91);
    }
    std::unique_ptr<urma::UrmaConnectionProvider> provider;
    urma::UrmaConnectionCallbacks callbacks;
    callbacks.on_deliver = PollingTestDeliver;
    callbacks.on_error = PollingTestError;
    if (urma::CreateUrmaConnectionProvider(
            urma::UrmaResourceMode::DEDICATED, &provider) != 0 ||
        provider->Initialize(callbacks) != 0 ||
        provider->InitializePollingMode(0, nullptr, nullptr, nullptr) != 0) {
        std::_Exit(92);
    }
    auto make_pair = [&](SocketUniquePtr* s_sock, SocketUniquePtr* r_sock,
                         urma::UrmaConnectionHandle* sender,
                         urma::UrmaConnectionHandle* receiver,
                         bool enable_rx) -> bool {
        SocketOptions sopt;
        SocketId sid = INVALID_SOCKET_ID;
        SocketId rid = INVALID_SOCKET_ID;
        if (Socket::Create(sopt, &sid) != 0 ||
            Socket::Address(sid, s_sock) != 0 ||
            Socket::Create(sopt, &rid) != 0 ||
            Socket::Address(rid, r_sock) != 0) {
            return false;
        }
        urma::UrmaConnectionOptions opts;
        opts.socket_id = sid;
        opts.role = urma::UrmaConnectionRole::CLIENT;
        if (provider->CreateConnection(opts, sender) != 0) {
            return false;
        }
        opts.socket_id = rid;
        opts.role = urma::UrmaConnectionRole::SERVER;
        if (provider->CreateConnection(opts, receiver) != 0) {
            return false;
        }
        urma::UrmaConnectionDescription sdesc, rdesc;
        if ((*sender)->GetLocalDescription(&sdesc) != 0 ||
            (*receiver)->GetLocalDescription(&rdesc) != 0 ||
            (*sender)->ImportPeer(rdesc) != 0 ||
            (*receiver)->ImportPeer(sdesc) != 0) {
            return false;
        }
        if (enable_rx && (*receiver)->EnableReceive() != 0) {
            return false;
        }
        return true;
    };
    SocketUniquePtr s1_sock, r1_sock, s2_sock, r2_sock, s3_sock, r3_sock;
    urma::UrmaConnectionHandle s1, r1, s2, r2, s3, r3;
    if (!make_pair(&s1_sock, &r1_sock, &s1, &r1, true)) {
        std::_Exit(93);
    }
    // Stop the poller while r1 may still have a queued ADD, then add r2
    // (must be skipped while stopped) and close r1 (must preserve REMOVE).
    provider->ReleasePollingMode(0);
    if (!make_pair(&s2_sock, &r2_sock, &s2, &r2, true)) {
        std::_Exit(94);
    }
    r1->Close();
    butil::IOBuf skipped_payload;
    skipped_payload.append("skipped-while-stopped");
    butil::IOBuf* skipped_list[] = {&skipped_payload};
    if (s2->CutFromIOBufList(skipped_list, 1) <= 0) {
        std::_Exit(95);
    }
    // Restart the poller: queued ADD+REMOVE for r1 is consumed cleanly,
    // r2 remains unpolled, and a newly enabled r3 receives normally.
    std::atomic<int> ticks{0};
    if (provider->InitializePollingMode(
            0, [&] { ticks.fetch_add(1); }, nullptr, nullptr) != 0) {
        std::_Exit(96);
    }
    if (!make_pair(&s3_sock, &r3_sock, &s3, &r3, true)) {
        std::_Exit(97);
    }
    butil::IOBuf live_payload;
    live_payload.append("live-after-restart");
    butil::IOBuf* live_list[] = {&live_payload};
    if (s3->CutFromIOBufList(live_list, 1) != 18) {
        std::_Exit(98);
    }
    for (int i = 0; i < 5000; ++i) {
        size_t got = 0;
        {
            std::lock_guard<std::mutex> lock(g_polling_test_mutex);
            got = g_polling_test_bytes[r3_sock->id()];
        }
        if (got == 18 && ticks.load() >= 10) {
            break;
        }
        bthread_usleep(1000);
    }
    size_t r1_bytes = 0, r2_bytes = 0, r3_bytes = 0;
    {
        std::lock_guard<std::mutex> lock(g_polling_test_mutex);
        r1_bytes = g_polling_test_bytes[r1_sock->id()];
        r2_bytes = g_polling_test_bytes[r2_sock->id()];
        r3_bytes = g_polling_test_bytes[r3_sock->id()];
    }
    s1->Close(); r1->Close();
    s2->Close(); r2->Close();
    s3->Close(); r3->Close();
    s1.reset(); r1.reset();
    s2.reset(); r2.reset();
    s3.reset(); r3.reset();
    s1_sock->SetFailed(); r1_sock->SetFailed();
    s2_sock->SetFailed(); r2_sock->SetFailed();
    s3_sock->SetFailed(); r3_sock->SetFailed();
    provider->ReleasePollingMode(0);
    if (!provider->Shutdown() || r1_bytes != 0 || r2_bytes != 0 ||
        r3_bytes != 18) {
        std::_Exit(99);
    }
    std::_Exit(0);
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
butil::atomic<int> connection_user_buffer_released{0};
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
    if (close_connection_on_callback) connection->Close();
}

}

class UrmaConnectionTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Use the real connection implementation with the link-time provider.
        urma_init_attr_t attr{};
        const urma_status_t init_status = urma_init(&attr);
        int n = 0;
        urma_device_t** devices = urma_get_device_list(&n);
        const bool mock = devices && n &&
            strcmp(devices[0]->name, "mock_urma_device") == 0;
        if (devices) urma_free_device_list(devices);
        if (!mock) {
            if (init_status == URMA_SUCCESS) {
                urma_uninit();
            }
            GTEST_SKIP() << "Requires link-time mock";
        }
        urma::FLAGS_urma_buffer_size = 4096;
        urma::FLAGS_urma_buffer_count = 16384;
        if (urma::FLAGS_urma_max_sge <= 0) urma::FLAGS_urma_max_sge = 8;
        urma::FLAGS_urma_prepared_jetty_cnt = 0;
        urma::g_skip_urma_init = false;
        urma::GlobalUrmaInitializeOrDie();
        ASSERT_EQ(0, urma::CreateUrmaConnectionProvider(
            urma::UrmaResourceMode::DEDICATED, &provider));
        urma::UrmaConnectionCallbacks callbacks;
        callbacks.on_deliver = ConnectionDelivered;
        callbacks.on_error = ConnectionError;
        ASSERT_EQ(0, provider->Initialize(callbacks));
        ASSERT_EQ(0, provider->InitializePollingMode(0, nullptr, nullptr, nullptr));
        urma::UrmaConnectionOptions opts;
        SocketOptions socket_options;
        ASSERT_EQ(0, Socket::Create(socket_options, &a_id));
        ASSERT_EQ(0, Socket::Address(a_id, &a_socket));
        ASSERT_EQ(0, Socket::Create(socket_options, &b_id));
        ASSERT_EQ(0, Socket::Address(b_id, &b_socket));
        opts.socket_id = a_id;
        ASSERT_EQ(0, provider->CreateConnection(opts, &a));
        opts.socket_id = b_id;
        opts.role = urma::UrmaConnectionRole::SERVER;
        ASSERT_EQ(0, provider->CreateConnection(opts, &b));
        ASSERT_EQ(0, a->GetLocalDescription(&ad));
        ASSERT_EQ(0, b->GetLocalDescription(&bd));
        std::lock_guard<std::mutex> lock(connection_test_mutex);
        connection_received.clear();
        connection_received_tag.clear();
        connection_errors = 0;
        close_connection_on_callback = false;
    }
    void TearDown() override {
        if (a) a->Close();
        if (b) b->Close();
        a.reset(); b.reset();
        if (a_socket) a_socket->SetFailed();
        if (b_socket) b_socket->SetFailed();
        a_socket.reset(); b_socket.reset();
        if (provider) {
            bool stopped = false;
            for (int i = 0; i < 1000 && !stopped; ++i) {
                stopped = provider->Shutdown();
                if (!stopped) usleep(1000);
            }
            EXPECT_TRUE(stopped);
        }
    }
    void Bind() {
        ASSERT_EQ(0, a->ImportPeer(bd));
        ASSERT_EQ(0, b->ImportPeer(ad));
        ASSERT_EQ(0, a->EnableReceive());
        ASSERT_EQ(0, b->EnableReceive());
    }
    void CreateSocketConnection(SocketUniquePtr* socket,
                                urma::UrmaConnectionHandle* connection) {
        SocketOptions options;
        SocketId id;
        ASSERT_EQ(0, Socket::Create(options, &id));
        ASSERT_EQ(0, Socket::Address(id, socket));
        urma::UrmaConnectionOptions opts;
        opts.socket_id = id;
        ASSERT_EQ(0, provider->CreateConnection(opts, connection));
    }
    std::unique_ptr<urma::UrmaConnectionProvider> provider;
    urma::UrmaConnectionHandle a, b;
    SocketId a_id = INVALID_SOCKET_ID, b_id = INVALID_SOCKET_ID;
    SocketUniquePtr a_socket, b_socket;
    urma::UrmaConnectionDescription ad, bd;
};

TEST_F(UrmaConnectionTest, send_consumes_input_and_transfers_bytes) {
    Bind();
    butil::IOBuf first, second;
    first.append("first"); second.append(std::string(9000, 'b'));
    butil::IOBuf* data[] = {&first, &second};
    ASSERT_EQ(9005, a->CutFromIOBufList(data, 2));
    EXPECT_TRUE(first.empty());
    EXPECT_TRUE(second.empty());
    for (int i = 0; i < 1000; ++i) {
        { std::lock_guard<std::mutex> lock(connection_test_mutex);
          if (connection_received[b_id].size() == 9005) break; }
        usleep(1000);
    }
    std::lock_guard<std::mutex> lock(connection_test_mutex);
    EXPECT_EQ("first" + std::string(9000, 'b'), connection_received[b_id].to_string());
    EXPECT_EQ(0, connection_errors);
}

TEST_F(UrmaConnectionTest, invalid_tail_consumes_only_accepted_prefix) {
    bd.recv_buffer_size = 1024;
    Bind();
    butil::IOBuf good, bad;
    good.append(std::string(1024, 'g'));
    char unregistered[32] = {};
    bad.append_user_data(unregistered, sizeof(unregistered), [](void*) {});
    butil::IOBuf* data[] = {&good, &bad};
    EXPECT_EQ(1024, a->CutFromIOBufList(data, 2));
    EXPECT_TRUE(good.empty());
    EXPECT_EQ(32u, bad.size());
}

TEST_F(UrmaConnectionTest, invalid_sge_restores_unsubmitted_wr_inputs) {
    if (urma::GetUrmaMaxSge() < 2) GTEST_SKIP() << "Requires multiple SGEs";
    Bind();
    butil::IOBuf good, bad;
    good.append("registered-prefix");
    char unregistered[] = "unregistered-tail";
    bad.append_user_data(unregistered, sizeof(unregistered), [](void*) {});
    butil::IOBuf* data[] = {&good, &bad};
    EXPECT_EQ(-1, a->CutFromIOBufList(data, 2));
    EXPECT_EQ(ERDMAMEM, errno);
    EXPECT_EQ("registered-prefix", good.to_string());
    EXPECT_EQ(sizeof(unregistered), bad.size());
    EXPECT_TRUE(a->IsWritable());
    std::lock_guard<std::mutex> lock(connection_test_mutex);
    EXPECT_EQ(0, connection_errors);
}

TEST_F(UrmaConnectionTest, rejected_wr_restores_multiple_input_buffers) {
    if (urma::GetUrmaMaxSge() < 3) GTEST_SKIP() << "Requires multiple SGEs";
    using FailSend = void (*)(int);
    auto fail = reinterpret_cast<FailSend>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_fail_send_after"));
    ASSERT_TRUE(fail);
    Bind();
    butil::IOBuf first, empty, second, third;
    first.append("first"); second.append("second");
    third.append(std::string(6000, 't'));
    butil::IOBuf* data[] = {&first, &empty, &second, &third};
    fail(0);
    EXPECT_EQ(-1, a->CutFromIOBufList(data, 4));
    EXPECT_EQ(EIO, errno);
    EXPECT_EQ("first", first.to_string());
    EXPECT_TRUE(empty.empty());
    EXPECT_EQ("second", second.to_string());
    EXPECT_EQ(std::string(6000, 't'), third.to_string());
}

TEST_F(UrmaConnectionTest, later_post_failure_preserves_only_unsent_user_data) {
    using FailSend = void (*)(int);
    auto fail = reinterpret_cast<FailSend>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_fail_send_after"));
    ASSERT_TRUE(fail);
    bd.recv_buffer_size = 1024;
    Bind();
    char* memory = new char[2048];
    memset(memory, 'a', 1024);
    memset(memory + 1024, 'b', 1024);
    const uint64_t segment = urma::RegisterMemoryForUrma(memory, 2048);
    ASSERT_NE(0u, segment);
    butil::IOBuf payload;
    payload.append_user_data_with_meta(memory, 2048, [](void* p) {
        urma::DeregisterMemoryForUrma(p);
        delete[] static_cast<char*>(p);
    }, segment);
    butil::IOBuf* data[] = {&payload};
    fail(1);
    EXPECT_EQ(1024, a->CutFromIOBufList(data, 1));
    EXPECT_EQ(std::string(1024, 'b'), payload.to_string());
    // Permanent error after a partial WR must block subsequent writes while
    // keeping already-submitted prefix buffers alive until completion.
    EXPECT_FALSE(a->IsWritable());
    EXPECT_EQ(-1, a->CutFromIOBufList(data, 1));
    EXPECT_EQ(EIO, errno);
    EXPECT_EQ(std::string(1024, 'b'), payload.to_string());
    const timespec deadline = butil::milliseconds_from_now(50);
    EXPECT_EQ(-1, a->WaitWritable(a_socket->_epollout_butex,
                                  a_socket->_epollout_butex->load(),
                                  &deadline));
    EXPECT_EQ(EIO, errno);
    for (int i = 0; i < 1000; ++i) {
        { std::lock_guard<std::mutex> lock(connection_test_mutex);
          if (connection_received[b_id].size() == 1024) break; }
        usleep(1000);
    }
    usleep(20000);
    std::lock_guard<std::mutex> lock(connection_test_mutex);
    EXPECT_EQ(std::string(1024, 'a'), connection_received[b_id].to_string());
    EXPECT_EQ(1, connection_errors);
}

TEST_F(UrmaConnectionTest, send_eagain_backpressure_restores_suffix_without_failing_connection) {
    using FailSend = void (*)(int);
    auto fail_eagain = reinterpret_cast<FailSend>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_fail_send_eagain_after"));
    ASSERT_NE(nullptr, fail_eagain);
    bd.recv_buffer_size = 1024;
    Bind();

    // Case 1: Immediate URMA_EAGAIN with stale errno must report EAGAIN,
    // preserve input, mark temporary backpressure for WaitWritable(), and not
    // trigger connection error.
    butil::IOBuf single;
    single.append("retry-me");
    butil::IOBuf* single_data[] = {&single};
    fail_eagain(0);
    errno = ECONNRESET;
    EXPECT_EQ(-1, a->CutFromIOBufList(single_data, 1));
    EXPECT_EQ(EAGAIN, errno);
    EXPECT_EQ("retry-me", single.to_string());
    EXPECT_FALSE(a->IsWritable());
    const timespec retry_deadline = butil::milliseconds_from_now(50);
    EXPECT_EQ(0, a->WaitWritable(a_socket->_epollout_butex,
                                 a_socket->_epollout_butex->load(),
                                 &retry_deadline));
    EXPECT_TRUE(a->IsWritable());
    {
        std::lock_guard<std::mutex> lock(connection_test_mutex);
        EXPECT_EQ(0, connection_errors);
    }

    // Case 2: Partial WR succeeds, next WR hits URMA_EAGAIN with stale errno.
    // The unsubmitted suffix stays retryable and succeeds on the next call.
    butil::IOBuf multi;
    multi.append(std::string(1024, 'p'));
    multi.append(std::string(1024, 'q'));
    butil::IOBuf* multi_data[] = {&multi};
    fail_eagain(1);
    errno = ECONNRESET;
    EXPECT_EQ(1024, a->CutFromIOBufList(multi_data, 1));
    EXPECT_EQ(EAGAIN, errno);
    EXPECT_EQ(std::string(1024, 'q'), multi.to_string());
    EXPECT_EQ(1024, a->CutFromIOBufList(multi_data, 1));
    EXPECT_TRUE(multi.empty());
    EXPECT_TRUE(a->IsWritable());
    fail_eagain(-1);

    for (int i = 0; i < 1000; ++i) {
        { std::lock_guard<std::mutex> lock(connection_test_mutex);
          if (connection_received[b_id].size() == 2048) break; }
        usleep(1000);
    }
    std::lock_guard<std::mutex> lock(connection_test_mutex);
    EXPECT_EQ(std::string(1024, 'p') + std::string(1024, 'q'),
              connection_received[b_id].to_string());
    EXPECT_EQ(0, connection_errors);
}

TEST_F(UrmaConnectionTest, close_does_not_wait_for_admitted_provider_send) {
    using Pause = void (*)(bool);
    using Entered = bool (*)();
    auto pause = reinterpret_cast<Pause>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_pause_send"));
    auto entered = reinterpret_cast<Entered>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_send_entered"));
    ASSERT_TRUE(pause && entered);
    Bind();
    butil::IOBuf payload;
    payload.append("in-flight");
    butil::IOBuf* data[] = {&payload};
    ssize_t sent = -1;
    pause(true);
    std::thread sender([&, connection = a] { sent = connection->CutFromIOBufList(data, 1); });
    for (int i = 0; i < 1000 && !entered(); ++i) usleep(1000);
    EXPECT_TRUE(entered());
    butil::atomic<bool> closed{false};
    std::thread closer([&, connection = a] {
        connection->Close();
        closed.store(true);
    });
    for (int i = 0; i < 500 && !closed.load(); ++i) usleep(1000);
    EXPECT_TRUE(closed.load());
    pause(false);
    sender.join();
    closer.join();
    EXPECT_EQ(9, sent);
    EXPECT_TRUE(payload.empty());
    EXPECT_FALSE(a->IsWritable());
    payload.append("after-close");
    EXPECT_EQ(-1, a->CutFromIOBufList(data, 1));
    EXPECT_EQ(EPIPE, errno);
    EXPECT_EQ("after-close", payload.to_string());
}

TEST_F(UrmaConnectionTest, consumed_user_data_is_retained_until_provider_finishes) {
    using Pause = void (*)(bool);
    using Entered = bool (*)();
    auto pause = reinterpret_cast<Pause>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_pause_send_copy"));
    auto entered = reinterpret_cast<Entered>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_send_copy_entered"));
    auto pause_return = reinterpret_cast<Pause>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_pause_send_return"));
    auto return_entered = reinterpret_cast<Entered>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_send_return_entered"));
    ASSERT_TRUE(pause && entered && pause_return && return_entered);
    Bind();
    char* memory = new char[64];
    memset(memory, 'r', 64);
    const uint64_t segment = urma::RegisterMemoryForUrma(memory, 64);
    ASSERT_NE(0u, segment);
    connection_user_buffer_released.store(0);
    butil::IOBuf payload;
    payload.append_user_data_with_meta(memory, 64, [](void* p) {
        connection_user_buffer_released.fetch_add(1);
        // Keep allocation alive until the assertion to make premature release
        // deterministic rather than allowing the mock to read freed memory.
    }, segment);
    butil::IOBuf* data[] = {&payload};
    pause(true);
    pause_return(true);
    ssize_t sent = -1;
    std::thread sender([&, connection = a] { sent = connection->CutFromIOBufList(data, 1); });
    for (int i = 0; i < 1000 && !entered(); ++i) usleep(1000);
    EXPECT_TRUE(entered());
    usleep(20000);  // Allow the CQ consumer to expose a premature completion.
    EXPECT_EQ(0, connection_user_buffer_released.load());
    pause(false);
    for (int i = 0; i < 1000 && !return_entered(); ++i) usleep(1000);
    EXPECT_TRUE(return_entered());
    // CQ may release the staged payload before native post returns. The
    // successful sender must not inspect those references afterwards.
    for (int i = 0; i < 1000 && !connection_user_buffer_released.load(); ++i) {
        usleep(1000);
    }
    EXPECT_EQ(1, connection_user_buffer_released.load());
    pause_return(false);
    sender.join();
    EXPECT_EQ(64, sent);
    EXPECT_TRUE(payload.empty());
    for (int i = 0; i < 1000; ++i) {
        { std::lock_guard<std::mutex> lock(connection_test_mutex);
          if (connection_received[b_id].size() == 64) break; }
        usleep(1000);
    }
    {
        std::lock_guard<std::mutex> lock(connection_test_mutex);
        EXPECT_EQ(std::string(64, 'r'), connection_received[b_id].to_string());
    }
    urma::DeregisterMemoryForUrma(memory);
    delete[] memory;
}

TEST_F(UrmaConnectionTest, writable_wait_rejects_peer_not_imported) {
    auto* wait = bthread::butex_create_checked<butil::atomic<int>>();
    wait->store(0);
    const timespec deadline = butil::milliseconds_from_now(10);
    EXPECT_EQ(-1, a->WaitWritable(wait, 0, &deadline));
    EXPECT_EQ(ENOTCONN, errno);
    bthread::butex_destroy(wait);
}

TEST_F(UrmaConnectionTest, connection_handle_does_not_retain_recycled_socket) {
    struct RecycleObserver : SocketUser {
        bool recycled = false;
        void BeforeRecycle(Socket*) override { recycled = true; }
    } observer;
    SocketOptions options;
    options.user = &observer;
    SocketId id;
    ASSERT_EQ(0, Socket::Create(options, &id));
    SocketUniquePtr socket;
    ASSERT_EQ(0, Socket::Address(id, &socket));
    urma::UrmaConnectionOptions opts;
    opts.socket_id = id;
    urma::UrmaConnectionHandle connection;
    ASSERT_EQ(0, provider->CreateConnection(opts, &connection));
    ASSERT_EQ(0, connection->ImportPeer(bd));
    socket->SetFailed();
    socket.reset();
    EXPECT_TRUE(observer.recycled);
    // The connection remains alive. Neither Close nor late CQ notifications
    // may dereference a Socket/butex pointer from its previous owner.
    connection->Close();
    connection.reset();
}

TEST_F(UrmaConnectionTest, close_is_idempotent_and_wakes_socket_waiter) {
    SocketUniquePtr socket;
    urma::UrmaConnectionHandle connection;
    CreateSocketConnection(&socket, &connection);
    ASSERT_TRUE(socket && connection);
    auto* wait = socket->_epollout_butex;
    const int before_send = wait->load();
    auto peer = bd;
    peer.recv_buffer_count = 3;  // One data credit plus reserved ACK slots.
    ASSERT_EQ(0, connection->ImportPeer(peer));
    ASSERT_EQ(0, connection->EnableReceive());
    butil::IOBuf payload;
    payload.append("x");
    butil::IOBuf* data[] = {&payload};
    ASSERT_EQ(1, connection->CutFromIOBufList(data, 1));
    // b is not bound, so its receive completion cannot return peer credit.
    // Wait for the local TX notification before testing a blocked waiter.
    for (int i = 0; i < 1000 && wait->load() == before_send; ++i) usleep(1000);
    EXPECT_NE(before_send, wait->load());
    EXPECT_FALSE(connection->IsWritable());
    const int expected = wait->load();
    int result = 0;
    int error = 0;
    std::thread waiter([&] {
        const timespec deadline = butil::seconds_from_now(2);
        result = connection->WaitWritable(wait, expected, &deadline);
        error = errno;
    });
    usleep(10000);
    connection->Close(); connection->Close();
    waiter.join();
    EXPECT_NE(expected, wait->load());
    EXPECT_EQ(-1, result);
    EXPECT_EQ(EPIPE, error);
    EXPECT_FALSE(connection->IsWritable());
    payload.append("closed");
    EXPECT_EQ(-1, connection->CutFromIOBufList(data, 1));
    EXPECT_EQ("closed", payload.to_string());
    socket->SetFailed();
}


TEST_F(UrmaConnectionTest, empty_input_is_zero_even_before_bind) {
    butil::IOBuf empty;
    butil::IOBuf* data[] = {&empty};
    EXPECT_EQ(0, a->CutFromIOBufList(data, 1));
}

TEST_F(UrmaConnectionTest, validates_description_before_import) {
    const auto valid = bd;
    bd.recv_buffer_size = 1;
    EXPECT_EQ(-1, a->ImportPeer(bd));
    EXPECT_EQ(EPROTO, errno);
    bd = valid;
    bd.segment.va = std::numeric_limits<uint64_t>::max();
    bd.segment.length = 2;
    EXPECT_EQ(-1, a->ImportPeer(bd));
    EXPECT_EQ(EPROTO, errno);
}

TEST_F(UrmaConnectionTest, tcp_fallback_notifies_the_existing_socket_reader) {
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    butil::fd_guard peer(fds[1]);
    SocketOptions options;
    options.fd = fds[0];
    options.socket_mode = SOCKET_MODE_URMA;
    options.need_on_edge_trigger = true;
    SocketId id;
    ASSERT_EQ(0, Socket::Create(options, &id));
    SocketUniquePtr socket;
    ASSERT_EQ(0, Socket::Address(id, &socket));
    auto* transport = static_cast<UrmaTransport*>(socket->_transport.get());

    // Hold the event on an empty socket. The handshake must queue a recheck
    // for this owner, even when there are no bytes ready to read.
    int progress = Socket::PROGRESS_INIT;
    socket->_nevent.store(progress);
    transport->GetUrmaEp()->FallbackToTcp(transport, true);
    EXPECT_EQ(Socket::PROGRESS_INIT + 1, socket->_nevent.load());
    EXPECT_TRUE(socket->MoreReadEvents(&progress));
    EXPECT_FALSE(socket->MoreReadEvents(&progress));
    socket->SetFailed();
}

TEST_F(UrmaConnectionTest, tcp_fallback_ignores_racing_connection_error) {
    SocketOptions options;
    options.socket_mode = SOCKET_MODE_URMA;
    SocketId id;
    ASSERT_EQ(0, Socket::Create(options, &id));
    SocketUniquePtr socket;
    ASSERT_EQ(0, Socket::Address(id, &socket));
    auto* transport = static_cast<UrmaTransport*>(socket->_transport.get());
    auto* endpoint = transport->GetUrmaEp();

    ASSERT_EQ(0, endpoint->AllocateResources(urma::UrmaConnectionRole::CLIENT));
    auto connection = endpoint->PinConnection();
    ASSERT_TRUE(connection);

    // FallbackToTcp logically closes and detaches _connection so hardware
    // resources and JFCE fds reclaim once the last in-flight handle exits,
    // while a racing on_error still cannot tear down the healthy TCP socket.
    std::weak_ptr<urma::UrmaConnection> weak_connection = connection;
    endpoint->FallbackToTcp(transport, false);
    EXPECT_EQ(nullptr, endpoint->BorrowConnection());
    EXPECT_FALSE(endpoint->PinConnection());
    urma::UrmaEndpoint::OnConnectionError(id, connection, EIO);
    EXPECT_FALSE(socket->Failed());
    connection.reset();
    EXPECT_TRUE(weak_connection.expired());

    // After Reset() clears the closed state, a freshly allocated active
    // connection still reports errors normally.
    endpoint->Reset();
    EXPECT_FALSE(endpoint->PinConnection());
    ASSERT_EQ(0, endpoint->AllocateResources(urma::UrmaConnectionRole::CLIENT));
    auto active = endpoint->PinConnection();
    ASSERT_TRUE(active);
    urma::UrmaEndpoint::OnConnectionError(id, active, EIO);
    EXPECT_TRUE(socket->Failed());
}

TEST_F(UrmaConnectionTest, enable_receive_defers_callbacks_and_ignores_stale_connection) {
    // Part 1: Early packets arriving before EnableReceive() do not trigger
    // callbacks, and are delivered promptly once EnableReceive() attaches CQ
    // processing.
    ASSERT_EQ(0, a->ImportPeer(bd));
    ASSERT_EQ(0, b->ImportPeer(ad));
    butil::IOBuf early;
    early.append("early-before-enable");
    butil::IOBuf* data[] = {&early};
    ASSERT_EQ(19, a->CutFromIOBufList(data, 1));
    usleep(20000);
    {
        std::lock_guard<std::mutex> lock(connection_test_mutex);
        EXPECT_TRUE(connection_received[b_id].empty());
    }
    ASSERT_EQ(0, b->EnableReceive());
    ASSERT_EQ(0, a->EnableReceive());
    for (int i = 0; i < 1000; ++i) {
        {
            std::lock_guard<std::mutex> lock(connection_test_mutex);
            if (connection_received[b_id].size() == 19) break;
        }
        usleep(1000);
    }
    {
        std::lock_guard<std::mutex> lock(connection_test_mutex);
        EXPECT_EQ("early-before-enable", connection_received[b_id].to_string());
    }

    // Part 2: Endpoint rejects delivery before ESTABLISHED and ignores
    // callbacks from a stale or null connection.
    SocketOptions options;
    options.socket_mode = SOCKET_MODE_URMA;
    SocketId id;
    ASSERT_EQ(0, Socket::Create(options, &id));
    SocketUniquePtr socket;
    ASSERT_EQ(0, Socket::Address(id, &socket));
    auto* transport = static_cast<UrmaTransport*>(socket->_transport.get());
    auto* endpoint = transport->GetUrmaEp();
    ASSERT_EQ(0, endpoint->AllocateResources(urma::UrmaConnectionRole::SERVER));
    auto old = endpoint->PinConnection();
    ASSERT_TRUE(old);
    butil::IOBuf pre_est;
    pre_est.append("before-est");
    EXPECT_FALSE(urma::UrmaEndpoint::OnDeliver(
        socket, old.get(), pre_est.movable(), nullptr));
    EXPECT_TRUE(endpoint->_input_processor.read_buf().empty());

    endpoint->Reset();
    butil::IOBuf no_source;
    no_source.append("unowned");
    EXPECT_FALSE(urma::UrmaEndpoint::OnDeliver(
        socket, nullptr, no_source.movable(), nullptr));
    urma::UrmaEndpoint::OnConnectionError(id, {}, EIO);
    EXPECT_FALSE(socket->Failed());

    ASSERT_EQ(0, endpoint->AllocateResources(urma::UrmaConnectionRole::SERVER));
    auto current = endpoint->PinConnection();
    ASSERT_TRUE(current);
    ASSERT_NE(old, current);
    ASSERT_TRUE(endpoint->CompleteHandshake(transport));
    butil::IOBuf late;
    late.append("old data");
    EXPECT_FALSE(urma::UrmaEndpoint::OnDeliver(
        socket, old.get(), late.movable(), nullptr));
    urma::UrmaEndpoint::OnConnectionError(id, old, EIO);
    EXPECT_TRUE(endpoint->_input_processor.read_buf().empty());
    EXPECT_FALSE(socket->Failed());
    socket->SetFailed();
}

class ResourceEchoService : public test::EchoService {
public:
    void Echo(google::protobuf::RpcController* base, const test::EchoRequest* req,
              test::EchoResponse* resp, google::protobuf::Closure* done) override {
        brpc::ClosureGuard guard(done);
        auto* cntl = static_cast<brpc::Controller*>(base);
        resp->set_message(req->message());
        cntl->response_attachment().append(cntl->request_attachment());
    }
};

TEST_F(UrmaConnectionTest, multiconnection_rpc_preserves_v2_v3_and_credit_progress) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    // Fix queue depths so the negotiated initial credit window is deterministic
    // regardless of command-line flags.
    urma::FLAGS_urma_sq_size = 128;
    urma::FLAGS_urma_rq_size = 128;
    ResourceEchoService service;
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions server_options;
    server_options.socket_mode = SOCKET_MODE_URMA;
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &server_options));
    for (int version : {2, 3}) {
        urma::FLAGS_urma_client_handshake_version = version;
        std::vector<std::unique_ptr<brpc::Channel>> channels;
        for (int i = 0; i < 8; ++i) {
            std::unique_ptr<brpc::Channel> channel(new brpc::Channel);
            brpc::ChannelOptions options;
            options.socket_mode = SOCKET_MODE_URMA;
            options.connection_group = "resource-" + std::to_string(version) +
                                       "-" + std::to_string(i);
            options.timeout_ms = 3000;
            options.max_retry = 0;
            ASSERT_EQ(0, channel->Init(server.listen_address(), &options));
            channels.push_back(std::move(channel));
        }
        std::vector<std::thread> writers;
        for (int i = 0; i < 8; ++i) {
            writers.emplace_back([&, i] {
                test::EchoService_Stub stub(channels[i].get());
                // Enough WRs to exhaust both original windows repeatedly.
                for (int round = 0; round < 12; ++round) {
                    brpc::Controller cntl;
                    test::EchoRequest req;
                    test::EchoResponse resp;
                    const std::string payload(round % 2 ? 102400 : 64,
                                              static_cast<char>('a' + i));
                    req.set_message("resource-contract");
                    cntl.request_attachment().append(payload);
                    stub.Echo(&cntl, &req, &resp, nullptr);
                    EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
                    if (cntl.Failed()) return;
                    EXPECT_EQ(req.message(), resp.message());
                    EXPECT_EQ(payload, cntl.response_attachment().to_string());
                }
            });
        }
        for (auto& writer : writers) writer.join();

        auto parse_uint = [](const std::string& info,
                             const char* key) -> uint64_t {
            const size_t pos = info.find(key);
            if (pos == std::string::npos) {
                return 0;
            }
            return std::strtoull(info.c_str() + pos + strlen(key), nullptr, 10);
        };
        for (size_t i = 0; i < channels.size(); ++i) {
            SocketUniquePtr sock;
            ASSERT_EQ(0, Socket::Address(channels[i]->_server_id, &sock));
            auto* tp = static_cast<UrmaTransport*>(sock->_transport.get());
            ASSERT_NE(nullptr, tp);
            EXPECT_EQ(UrmaTransport::URMA_ON,
                      tp->_urma_state.load(butil::memory_order_acquire));
            auto* ep = tp->_urma_ep;
            ASSERT_NE(nullptr, ep);
            EXPECT_EQ(urma::UrmaEndpoint::ESTABLISHED,
                      ep->_state.load(butil::memory_order_acquire));
            EXPECT_EQ(version, ep->_handshake_version);
            auto conn = ep->PinConnection();
            ASSERT_TRUE(conn);
            EXPECT_TRUE(conn->IsWritable());
            std::ostringstream oss;
            ep->DebugInfo(oss);
            const std::string info = oss.str();
            const uint64_t window_capacity =
                parse_uint(info, "window_capacity=");
            const uint64_t remote_blk =
                parse_uint(info, "remote_recv_block_size=");
            const uint64_t sq_wnd = parse_uint(info, "sq_window=");
            const uint64_t remote_rq_wnd =
                parse_uint(info, "remote_rq_window=");
            EXPECT_GT(window_capacity, 0u) << info;
            EXPECT_GE(remote_blk, 1024u) << info;
            EXPECT_GT(sq_wnd, 0u) << info;
            EXPECT_GT(remote_rq_wnd, 0u) << info;
            // Confirm the 6 * 102400B URMA payloads on this connection
            // exceeded the negotiated initial credit window and required
            // receive-credit ACKs to return.
            EXPECT_GT(6u * 102400u, window_capacity * remote_blk) << info;
        }
        std::vector<SocketId> server_sids;
        server._am->ListConnections(&server_sids);
        int server_urma_conns = 0;
        for (SocketId sid : server_sids) {
            SocketUniquePtr sock;
            if (Socket::Address(sid, &sock) != 0 || !sock->_transport ||
                sock->socket_mode() != SOCKET_MODE_URMA) {
                continue;
            }
            auto* tp = static_cast<UrmaTransport*>(sock->_transport.get());
            auto* ep = tp->_urma_ep;
            if (ep &&
                tp->_urma_state.load(butil::memory_order_acquire) ==
                    UrmaTransport::URMA_ON &&
                ep->_state.load(butil::memory_order_acquire) ==
                    urma::UrmaEndpoint::ESTABLISHED &&
                ep->_handshake_version == version) {
                ++server_urma_conns;
            }
        }
        EXPECT_GE(server_urma_conns, static_cast<int>(channels.size()));
    }
    server.Stop(0);
    server.Join();
}


TEST_F(UrmaConnectionTest, failed_hardware_delete_is_retained_until_shutdown_retry) {
    using FailDeleteStatus = void (*)(int, int);
    auto fail_delete_status = reinterpret_cast<FailDeleteStatus>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_fail_jetty_delete_status"));
    ASSERT_NE(nullptr, fail_delete_status);
    // Cover both retryable busy codes (URMA_EAGAIN and EBUSY): handles stay
    // queued while busy, and Shutdown() drains them once deletion succeeds.
    // Release all connections before Shutdown() per provider contract.
    fail_delete_status(100, static_cast<int>(URMA_EAGAIN));
    b.reset();
    fail_delete_status(100, EBUSY);
    a.reset();
    EXPECT_FALSE(provider->Shutdown());
    fail_delete_status(100, static_cast<int>(URMA_EAGAIN));
    EXPECT_FALSE(provider->Shutdown());
    fail_delete_status(0, EBUSY);
    EXPECT_TRUE(provider->Shutdown());
}

TEST_F(UrmaConnectionTest, consumed_jfc_delete_failure_is_not_retried_and_retains_buffers) {
    using FailJfc = void (*)(int);
    using FailDeleteStatus = void (*)(int, int);
    using ResetStats = void (*)();
    using GetStats = int (*)();
    auto fail_jfc = reinterpret_cast<FailJfc>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_fail_jfc_delete_consumed"));
    auto fail_delete_status = reinterpret_cast<FailDeleteStatus>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_fail_jetty_delete_status"));
    auto reset_stats = reinterpret_cast<ResetStats>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_reset_jfc_delete_stats"));
    auto total_calls = reinterpret_cast<GetStats>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_jfc_delete_calls"));
    auto invalid_calls = reinterpret_cast<GetStats>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_jfc_invalid_delete_calls"));
    ASSERT_TRUE(fail_jfc && fail_delete_status && reset_stats &&
                total_calls && invalid_calls);

    // Part 1: Jetty and JFR delete cleanly, then JFC fails with consumed
    // URMA_FAIL. TX/RX buffers must be returned immediately once the data work
    // queues are destroyed, while JFC is never double-deleted and only the
    // completion record stays isolated.
    {
        std::unique_ptr<urma::UrmaConnectionProvider> standalone;
        ASSERT_EQ(0, urma::CreateUrmaConnectionProvider(
            urma::UrmaResourceMode::DEDICATED, &standalone));
        urma::UrmaConnectionCallbacks callbacks;
        callbacks.on_deliver = ConnectionDelivered;
        callbacks.on_error = ConnectionError;
        ASSERT_EQ(0, standalone->Initialize(callbacks));

        SocketUniquePtr sock;
        SocketId sid = INVALID_SOCKET_ID;
        SocketOptions sopt;
        ASSERT_EQ(0, Socket::Create(sopt, &sid));
        ASSERT_EQ(0, Socket::Address(sid, &sock));
        urma::UrmaConnectionOptions opts;
        opts.socket_id = sid;
        urma::UrmaConnectionHandle conn;
        ASSERT_EQ(0, standalone->CreateConnection(opts, &conn));
        ASSERT_EQ(0, conn->ImportPeer(bd));

        // Pause send_copy and close while in flight so CQ is detached before
        // the TX CQE is queued; _sbuf still holds staged_mem when conn destructs.
        char* staged_mem = new char[64];
        memset(staged_mem, 's', 64);
        const uint64_t staged_seg = urma::RegisterMemoryForUrma(staged_mem, 64);
        ASSERT_NE(0u, staged_seg);
        static butil::atomic<int> staged_released{0};
        staged_released.store(0);
        auto* pause_copy = reinterpret_cast<void (*)(bool)>(dlsym(
            RTLD_DEFAULT, "brpc_urma_mock_pause_send_copy"));
        auto* copy_entered = reinterpret_cast<bool (*)()>(dlsym(
            RTLD_DEFAULT, "brpc_urma_mock_send_copy_entered"));
        ASSERT_TRUE(pause_copy && copy_entered);
        butil::IOBuf staged;
        staged.append_user_data_with_meta(staged_mem, 64, [](void* p) {
            staged_released.fetch_add(1);
            urma::DeregisterMemoryForUrma(p);
            delete[] static_cast<char*>(p);
        }, staged_seg);
        butil::IOBuf* staged_data[] = {&staged};
        pause_copy(true);
        std::thread sender([&, c = conn] {
            (void)c->CutFromIOBufList(staged_data, 1);
        });
        for (int i = 0; i < 1000 && !copy_entered(); ++i) usleep(1000);
        const bool entered = copy_entered();
        conn->Close();
        pause_copy(false);
        sender.join();
        ASSERT_TRUE(entered);
        EXPECT_EQ(0, staged_released.load());

        reset_stats();
        fail_jfc(1);
        conn.reset();
        EXPECT_EQ(1, total_calls());
        EXPECT_EQ(0, invalid_calls());
        // Jetty and JFR were deleted cleanly, so TX/RX buffers must be
        // returned immediately despite JFC returning URMA_FAIL.
        EXPECT_EQ(1, staged_released.load());
        // Shutdown still returns false to isolate the failed completion
        // resource, without ever deleting the consumed JFC pointer again.
        EXPECT_FALSE(standalone->Shutdown());
        EXPECT_FALSE(standalone->Shutdown());
        EXPECT_EQ(1, total_calls());
        EXPECT_EQ(0, invalid_calls());
        fail_jfc(0);
        sock->SetFailed();
    }

    // Part 2: When Jetty itself fails permanently (URMA_FAIL), data work
    // queues could not be destroyed, so TX/RX buffers must remain pinned.
    {
        std::unique_ptr<urma::UrmaConnectionProvider> standalone;
        ASSERT_EQ(0, urma::CreateUrmaConnectionProvider(
            urma::UrmaResourceMode::DEDICATED, &standalone));
        urma::UrmaConnectionCallbacks callbacks;
        callbacks.on_deliver = ConnectionDelivered;
        callbacks.on_error = ConnectionError;
        ASSERT_EQ(0, standalone->Initialize(callbacks));

        SocketUniquePtr sock;
        SocketId sid = INVALID_SOCKET_ID;
        SocketOptions sopt;
        ASSERT_EQ(0, Socket::Create(sopt, &sid));
        ASSERT_EQ(0, Socket::Address(sid, &sock));
        urma::UrmaConnectionOptions opts;
        opts.socket_id = sid;
        urma::UrmaConnectionHandle conn;
        ASSERT_EQ(0, standalone->CreateConnection(opts, &conn));
        ASSERT_EQ(0, conn->ImportPeer(bd));

        char* pinned_mem = new char[64];
        memset(pinned_mem, 'p', 64);
        const uint64_t pinned_seg = urma::RegisterMemoryForUrma(pinned_mem, 64);
        ASSERT_NE(0u, pinned_seg);
        static butil::atomic<int> pinned_released{0};
        pinned_released.store(0);
        auto* pause_copy = reinterpret_cast<void (*)(bool)>(dlsym(
            RTLD_DEFAULT, "brpc_urma_mock_pause_send_copy"));
        auto* copy_entered = reinterpret_cast<bool (*)()>(dlsym(
            RTLD_DEFAULT, "brpc_urma_mock_send_copy_entered"));
        butil::IOBuf pinned;
        pinned.append_user_data_with_meta(pinned_mem, 64, [](void* p) {
            pinned_released.fetch_add(1);
            urma::DeregisterMemoryForUrma(p);
            delete[] static_cast<char*>(p);
        }, pinned_seg);
        butil::IOBuf* pinned_data[] = {&pinned};
        pause_copy(true);
        std::thread sender([&, c = conn] {
            (void)c->CutFromIOBufList(pinned_data, 1);
        });
        for (int i = 0; i < 1000 && !copy_entered(); ++i) usleep(1000);
        conn->Close();
        pause_copy(false);
        sender.join();
        EXPECT_EQ(0, pinned_released.load());

        fail_delete_status(1, static_cast<int>(URMA_FAIL));
        conn.reset();
        EXPECT_EQ(0, pinned_released.load());
        EXPECT_FALSE(standalone->Shutdown());
        EXPECT_EQ(0, pinned_released.load());
        fail_delete_status(0, EBUSY);
        sock->SetFailed();
    }
}


TEST_F(UrmaConnectionTest, failed_import_terminates_connection_before_rebind) {
    using FailImport = void (*)();
    auto fail_import = reinterpret_cast<FailImport>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_fail_next_jetty_import"));
    ASSERT_TRUE(fail_import);
    fail_import();
    EXPECT_EQ(-1, a->ImportPeer(bd));
    EXPECT_EQ(-1, a->ImportPeer(bd));
    EXPECT_EQ(EPIPE, errno);
    EXPECT_FALSE(a->IsWritable());
}

TEST_F(UrmaConnectionTest, callbacks_can_close_their_own_connection) {
    using FailSend = void (*)(int);
    auto fail_send = reinterpret_cast<FailSend>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_fail_send_after"));
    ASSERT_NE(nullptr, fail_send);
    Bind();
    {
        std::lock_guard<std::mutex> lock(connection_test_mutex);
        close_connection_on_callback = true;
    }
    butil::IOBuf payload; payload.append("close-from-receive");
    butil::IOBuf* data[] = {&payload};
    ASSERT_EQ(18, a->CutFromIOBufList(data, 1));
    for (int i = 0; i < 1000 && b->IsWritable(); ++i) usleep(1000);
    EXPECT_FALSE(b->IsWritable());
    butil::IOBuf trigger;
    trigger.append("close-from-error");
    data[0] = &trigger;
    fail_send(0);
    EXPECT_EQ(-1, a->CutFromIOBufList(data, 1));
    EXPECT_FALSE(a->IsWritable());
}

TEST_F(UrmaConnectionTest, carrier_honors_explicit_connection_tag) {
    if (FLAGS_task_group_ntags < 2) GTEST_SKIP() << "Run with --task_group_ntags=2";
    ASSERT_EQ(0, bthread_setconcurrency_by_tag(8, 1));
    ASSERT_EQ(0, provider->InitializePollingMode(1, nullptr, nullptr, nullptr));
    urma::UrmaConnectionOptions options;
    SocketOptions socket_options;
    SocketId tagged_id;
    ASSERT_EQ(0, Socket::Create(socket_options, &tagged_id));
    SocketUniquePtr tagged_socket;
    ASSERT_EQ(0, Socket::Address(tagged_id, &tagged_socket));
    options.socket_id = tagged_id;
    options.tag = 1;
    urma::UrmaConnectionHandle tagged;
    ASSERT_EQ(0, provider->CreateConnection(options, &tagged));
    urma::UrmaConnectionDescription local_description;
    ASSERT_EQ(0, tagged->GetLocalDescription(&local_description));
    ASSERT_EQ(0, b->ImportPeer(local_description));
    ASSERT_EQ(0, tagged->ImportPeer(bd));
    ASSERT_EQ(0, b->EnableReceive());
    ASSERT_EQ(0, tagged->EnableReceive());
    butil::IOBuf payload; payload.append("tagged");
    butil::IOBuf* data[] = {&payload};
    ASSERT_EQ(6, b->CutFromIOBufList(data, 1));
    for (int i = 0; i < 1000; ++i) {
        { std::lock_guard<std::mutex> lock(connection_test_mutex);
          if (connection_received[tagged_id].size() == 6) break; }
        usleep(1000);
    }
    {
        std::lock_guard<std::mutex> lock(connection_test_mutex);
        EXPECT_EQ("tagged", connection_received[tagged_id].to_string());
        EXPECT_EQ(1, connection_received_tag[tagged_id]);
    }
    tagged->Close();
    tagged_socket->SetFailed();
}

TEST_F(UrmaConnectionTest, sync_response_send_failure_does_not_deadlock_endpoint) {
    using FailSend = void (*)(int);
    auto fail_send = reinterpret_cast<FailSend>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_fail_send_after"));
    ASSERT_NE(nullptr, fail_send);

    class FailOnSecondEchoService : public test::EchoService {
    public:
        explicit FailOnSecondEchoService(FailSend fn) : _fail_send(fn) {}
        void Echo(google::protobuf::RpcController*,
                  const test::EchoRequest* req,
                  test::EchoResponse* resp,
                  google::protobuf::Closure* done) override {
            brpc::ClosureGuard guard(done);
            resp->set_message(req->message());
            if (req->message() == "fail-response") {
                // Inject send failure right before ClosureGuard writes the
                // response synchronously on the receiving endpoint thread.
                _fail_send(0);
            }
        }
    private:
        FailSend _fail_send;
    };

    for (bool disable_bthread : {false, true}) {
        GFLAGS_NAMESPACE::FlagSaver flag_saver;
        urma::FLAGS_urma_disable_bthread = disable_bthread;
        FailOnSecondEchoService service(fail_send);
        brpc::Server server;
        ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
        brpc::ServerOptions server_options;
        server_options.socket_mode = SOCKET_MODE_URMA;
        ASSERT_EQ(0, server.Start("127.0.0.1:0", &server_options));

        brpc::Channel channel;
        brpc::ChannelOptions ch_options;
        ch_options.socket_mode = SOCKET_MODE_URMA;
        ch_options.connection_group =
            disable_bthread ? "sync-fail-inline" : "sync-fail-default";
        ch_options.timeout_ms = 2000;
        ch_options.max_retry = 0;
        ASSERT_EQ(0, channel.Init(server.listen_address(), &ch_options));

        test::EchoService_Stub stub(&channel);
        {
            brpc::Controller cntl;
            test::EchoRequest req;
            test::EchoResponse resp;
            req.set_message("warmup");
            stub.Echo(&cntl, &req, &resp, nullptr);
            ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
            EXPECT_EQ("warmup", resp.message());
        }
        {
            brpc::Controller cntl;
            test::EchoRequest req;
            test::EchoResponse resp;
            req.set_message("fail-response");
            const int64_t start_us = butil::gettimeofday_us();
            stub.Echo(&cntl, &req, &resp, nullptr);
            const int64_t elapsed_ms =
                (butil::gettimeofday_us() - start_us) / 1000;
            EXPECT_TRUE(cntl.Failed());
            // Connection must fail promptly rather than deadlocking until the
            // 2000ms RPC timeout expires.
            EXPECT_LT(elapsed_ms, 1500);
        }
        fail_send(-1);
        server.Stop(0);
        server.Join();
    }
}

TEST_F(UrmaConnectionTest, create_connection_rejects_out_of_range_bthread_tag) {
    SocketUniquePtr sock;
    SocketId sid = INVALID_SOCKET_ID;
    SocketOptions sopt;
    ASSERT_EQ(0, Socket::Create(sopt, &sid));
    ASSERT_EQ(0, Socket::Address(sid, &sock));

    const int ntags = FLAGS_task_group_ntags > 0 ? FLAGS_task_group_ntags : 1;
    for (bthread_tag_t bad_tag : {-1, ntags, ntags + 3}) {
        urma::UrmaConnectionOptions opts;
        opts.socket_id = sid;
        opts.tag = bad_tag;
        urma::UrmaConnectionHandle handle;
        errno = 0;
        EXPECT_EQ(-1, provider->CreateConnection(opts, &handle))
            << "bad_tag=" << bad_tag;
        EXPECT_EQ(EINVAL, errno) << "bad_tag=" << bad_tag;
        EXPECT_FALSE(handle);
    }
    sock->SetFailed();
}

TEST_F(UrmaConnectionTest, sustained_eagain_backpressure_throttles_socket_writer_and_recovers) {
    using HoldEagain = void (*)(bool);
    using ResetHits = void (*)();
    using GetHits = int (*)();
    auto hold_eagain = reinterpret_cast<HoldEagain>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_hold_send_eagain"));
    auto reset_hits = reinterpret_cast<ResetHits>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_reset_send_eagain_hits"));
    auto get_hits = reinterpret_cast<GetHits>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_send_eagain_hits"));
    ASSERT_TRUE(hold_eagain && reset_hits && get_hits);

    ResourceEchoService service;
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions sopt;
    sopt.socket_mode = SOCKET_MODE_URMA;
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &sopt));

    brpc::Channel channel;
    brpc::ChannelOptions copt;
    copt.socket_mode = SOCKET_MODE_URMA;
    copt.connection_group = "sustained-eagain-test";
    copt.timeout_ms = 3000;
    copt.max_retry = 0;
    ASSERT_EQ(0, channel.Init(server.listen_address(), &copt));
    test::EchoService_Stub stub(&channel);

    // Warm up the connection so URMA is URMA_ON before holding URMA_EAGAIN.
    {
        brpc::Controller cntl;
        test::EchoRequest req;
        test::EchoResponse resp;
        req.set_message("warmup");
        stub.Echo(&cntl, &req, &resp, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    }

    reset_hits();
    hold_eagain(true);
    const std::string payload(16384, 'e');
    brpc::Controller cntl;
    test::EchoRequest req;
    test::EchoResponse resp;
    req.set_message("sustained-backpressure");
    cntl.request_attachment().append(payload);

    std::thread caller([&] {
        stub.Echo(&cntl, &req, &resp, nullptr);
    });
    for (int i = 0; i < 1000 && get_hits() == 0; ++i) {
        usleep(1000);
    }
    const int initial_hits = get_hits();
    if (initial_hits > 0) {
        usleep(30000);
    }
    const int hits_during_hold = get_hits();
    hold_eagain(false);
    caller.join();

    EXPECT_GT(initial_hits, 0);
    EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
    EXPECT_EQ("sustained-backpressure", resp.message());
    EXPECT_EQ(payload, cntl.response_attachment().to_string());
    // Bounded retry delay (~1ms) prevents tight busy-spin retries during 30ms
    // of sustained URMA_EAGAIN while still retrying promptly.
    EXPECT_GE(hits_during_hold, 2);
    EXPECT_LE(hits_during_hold, 100);

    server.Stop(0);
    server.Join();
}

TEST_F(UrmaConnectionTest, retryable_retired_resources_reclaim_at_runtime_while_another_connection_active) {
    using FailDeleteStatus = void (*)(int, int);
    using ResetSuccess = void (*)();
    using GetSuccess = int (*)();
    using Pause = void (*)(bool);
    using Entered = bool (*)();
    auto fail_delete_status = reinterpret_cast<FailDeleteStatus>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_fail_jetty_delete_status"));
    auto reset_success = reinterpret_cast<ResetSuccess>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_reset_jetty_delete_success"));
    auto get_success = reinterpret_cast<GetSuccess>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_jetty_delete_success"));
    auto pause_copy = reinterpret_cast<Pause>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_pause_send_copy"));
    auto copy_entered = reinterpret_cast<Entered>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_send_copy_entered"));
    ASSERT_TRUE(fail_delete_status && reset_success && get_success &&
                pause_copy && copy_entered);

    std::unique_ptr<urma::UrmaConnectionProvider> standalone;
    ASSERT_EQ(0, urma::CreateUrmaConnectionProvider(
        urma::UrmaResourceMode::DEDICATED, &standalone));
    urma::UrmaConnectionCallbacks callbacks;
    callbacks.on_deliver = ConnectionDelivered;
    callbacks.on_error = ConnectionError;
    ASSERT_EQ(0, standalone->Initialize(callbacks));

    SocketUniquePtr active_sock, retiring_sock;
    SocketId active_id = INVALID_SOCKET_ID, retiring_id = INVALID_SOCKET_ID;
    SocketOptions sopt;
    ASSERT_EQ(0, Socket::Create(sopt, &active_id));
    ASSERT_EQ(0, Socket::Address(active_id, &active_sock));
    ASSERT_EQ(0, Socket::Create(sopt, &retiring_id));
    ASSERT_EQ(0, Socket::Address(retiring_id, &retiring_sock));

    urma::UrmaConnectionHandle active, retiring;
    urma::UrmaConnectionOptions opts;
    opts.socket_id = active_id;
    ASSERT_EQ(0, standalone->CreateConnection(opts, &active));
    opts.socket_id = retiring_id;
    ASSERT_EQ(0, standalone->CreateConnection(opts, &retiring));
    urma::UrmaConnectionDescription active_desc;
    ASSERT_EQ(0, active->GetLocalDescription(&active_desc));
    ASSERT_EQ(0, retiring->ImportPeer(active_desc));
    ASSERT_EQ(0, active->ImportPeer(bd));

    // Stage a tracked user-data buffer in retiring's _sbuf across Close().
    char* mem = new char[64];
    memset(mem, 'r', 64);
    const uint64_t seg = urma::RegisterMemoryForUrma(mem, 64);
    ASSERT_NE(0u, seg);
    static butil::atomic<int> runtime_released{0};
    runtime_released.store(0);
    butil::IOBuf payload;
    payload.append_user_data_with_meta(mem, 64, [](void* p) {
        runtime_released.fetch_add(1, butil::memory_order_release);
        urma::DeregisterMemoryForUrma(p);
        delete[] static_cast<char*>(p);
    }, seg);
    butil::IOBuf* data[] = {&payload};
    pause_copy(true);
    std::thread sender([&, c = retiring] {
        (void)c->CutFromIOBufList(data, 1);
    });
    for (int i = 0; i < 1000 && !copy_entered(); ++i) usleep(1000);
    const bool copy_paused = copy_entered();
    retiring->Close();
    pause_copy(false);
    sender.join();
    if (!copy_paused) {
        active->Close();
        active.reset();
        retiring.reset();
        active_sock->SetFailed();
        retiring_sock->SetFailed();
        (void)standalone->Shutdown();
        FAIL() << "Timed out waiting for staged send to enter copy pause";
    }
    EXPECT_EQ(0, runtime_released.load(butil::memory_order_acquire));

    // Inject one recoverable EBUSY on jetty delete; retiring enters
    // retired_resources, and runtime reclamation must free both its hardware
    // queues and retained buffers without Shutdown() while active stays open.
    reset_success();
    fail_delete_status(1, EBUSY);
    retiring.reset();
    EXPECT_EQ(0, get_success());
    EXPECT_EQ(0, runtime_released.load(butil::memory_order_acquire));

    for (int i = 0; i < 1000 &&
         runtime_released.load(butil::memory_order_acquire) == 0; ++i) {
        usleep(1000);
    }
    EXPECT_EQ(1, runtime_released.load(butil::memory_order_acquire));
    EXPECT_GE(get_success(), 1);
    EXPECT_TRUE(active->IsWritable());

    active->Close();
    active.reset();
    active_sock->SetFailed();
    retiring_sock->SetFailed();
    EXPECT_TRUE(standalone->Shutdown());
}

TEST_F(UrmaConnectionTest, pool_deallocate_handles_pool_blocks_when_skip_urma_init_enabled) {
    butil::IOBuf pool_backed;
    // Allocate on a fresh thread so TLS block cache cannot return a pre-pool
    // block created before GlobalUrmaInitializeOrDie().
    std::thread allocator([&] {
        pool_backed.append(std::string(2048, 'z'));
    });
    allocator.join();
    ASSERT_FALSE(pool_backed.empty());
    const void* data_ptr = pool_backed.backing_block(0).data();
    ASSERT_NE(nullptr, urma::GetPoolSegFor(const_cast<void*>(data_ptr)));

    const bool saved_skip = urma::g_skip_urma_init;
    urma::g_skip_urma_init = true;
    // Release the pool-backed block on a dedicated thread so both direct
    // Block::dec_ref() and thread-exit TLS cleanup invoke PoolDeallocate()
    // while g_skip_urma_init is true.
    std::thread releaser([buf = std::move(pool_backed)]() mutable {
        buf.clear();
        butil::IOBuf non_pool;
        non_pool.append(std::string(2048, 'y'));
        non_pool.clear();
    });
    releaser.join();
    urma::g_skip_urma_init = saved_skip;
}

TEST_F(UrmaConnectionTest,
       on_connection_error_keeps_borrowed_connection_alive_until_reset) {
    SocketOptions options;
    options.socket_mode = SOCKET_MODE_URMA;
    SocketId id = INVALID_SOCKET_ID;
    ASSERT_EQ(0, Socket::Create(options, &id));
    SocketUniquePtr socket;
    ASSERT_EQ(0, Socket::Address(id, &socket));
    auto* transport = static_cast<UrmaTransport*>(socket->_transport.get());
    auto* endpoint = transport->GetUrmaEp();

    ASSERT_EQ(0, endpoint->AllocateResources(urma::UrmaConnectionRole::CLIENT));
    // Simulate a Socket-pinned hot-path caller (CutFromIOBufList / WaitWritable
    // / IsWritable) holding a raw pointer from BorrowConnection().
    urma::UrmaConnection* borrowed = endpoint->BorrowConnection();
    ASSERT_NE(nullptr, borrowed);
    std::weak_ptr<urma::UrmaConnection> weak_conn;
    {
        auto pinned = endpoint->PinConnection();
        ASSERT_TRUE(pinned);
        weak_conn = pinned;
        urma::UrmaEndpoint::OnConnectionError(id, pinned, EIO);
    }

    EXPECT_TRUE(socket->Failed());
    EXPECT_EQ(UrmaTransport::URMA_FAILED,
              transport->_urma_state.load(butil::memory_order_acquire));
    EXPECT_EQ(urma::UrmaEndpoint::FAILED,
              endpoint->_state.load(butil::memory_order_acquire));
    // Connection stays owned until quiescent Reset() so Socket-pinned hot paths
    // never dangle, while Close() has already closed it.
    ASSERT_FALSE(weak_conn.expired());
    EXPECT_FALSE(borrowed->IsWritable());
    butil::IOBuf payload;
    payload.append("after-error");
    butil::IOBuf* bufs[] = {&payload};
    errno = 0;
    EXPECT_EQ(-1, borrowed->CutFromIOBufList(bufs, 1));
    EXPECT_EQ(EPIPE, errno);
    EXPECT_EQ("after-error", payload.to_string());

    // Recycling the socket detaches and releases the connection cleanly.
    socket.reset();
    const int64_t deadline = butil::monotonic_time_us() + 2000000;
    while (!weak_conn.expired() && butil::monotonic_time_us() < deadline) {
        bthread_usleep(1000);
    }
    EXPECT_TRUE(weak_conn.expired());
}

TEST_F(UrmaConnectionTest, urma_failed_state_isolates_writers_from_tcp_fallback) {
    // Part 1: Terminal URMA_FAILED rejects writes and WaitEpollOut without
    // falling through to TCP, and blocks subsequent handshake/fallback flips.
    {
        int fds[2];
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        butil::fd_guard peer(fds[1]);
        SocketOptions options;
        options.fd = fds[0];
        options.socket_mode = SOCKET_MODE_URMA;
        options.need_on_edge_trigger = true;
        SocketId id = INVALID_SOCKET_ID;
        ASSERT_EQ(0, Socket::Create(options, &id));
        SocketUniquePtr socket;
        ASSERT_EQ(0, Socket::Address(id, &socket));
        auto* transport = static_cast<UrmaTransport*>(socket->_transport.get());
        auto* endpoint = transport->GetUrmaEp();

        ASSERT_EQ(0, endpoint->AllocateResources(urma::UrmaConnectionRole::CLIENT));
        ASSERT_TRUE(endpoint->CompleteHandshake(transport));
        ASSERT_EQ(UrmaTransport::URMA_ON,
                  transport->_urma_state.load(butil::memory_order_acquire));
        socket->_nevent.store(Socket::PROGRESS_INIT);

        auto pinned = endpoint->PinConnection();
        ASSERT_TRUE(pinned);
        urma::UrmaEndpoint::OnConnectionError(id, pinned, EIO);
        pinned.reset();

        EXPECT_EQ(UrmaTransport::URMA_FAILED,
                  transport->_urma_state.load(butil::memory_order_acquire));
        EXPECT_EQ(urma::UrmaEndpoint::FAILED,
                  endpoint->_state.load(butil::memory_order_acquire));
        EXPECT_TRUE(socket->Failed());

        // Subsequent fallback / handshake transitions must not overwrite FAILED.
        endpoint->FallbackToTcp(transport, true);
        EXPECT_EQ(UrmaTransport::URMA_FAILED,
                  transport->_urma_state.load(butil::memory_order_acquire));
        EXPECT_EQ(urma::UrmaEndpoint::FAILED,
                  endpoint->_state.load(butil::memory_order_acquire));
        EXPECT_EQ(static_cast<int>(Socket::PROGRESS_INIT),
                  socket->_nevent.load());
        EXPECT_FALSE(endpoint->CompleteHandshake(transport));

        butil::IOBuf single;
        single.append("no-tcp-single");
        errno = 0;
        EXPECT_EQ(-1, transport->CutFromIOBuf(&single));
        EXPECT_EQ(EIO, errno);
        EXPECT_EQ(strlen("no-tcp-single"), single.size());

        butil::IOBuf list_buf;
        list_buf.append("no-tcp-list");
        butil::IOBuf* bufs[] = {&list_buf};
        errno = 0;
        EXPECT_EQ(-1, transport->CutFromIOBufList(bufs, 1));
        EXPECT_EQ(EIO, errno);
        EXPECT_EQ(strlen("no-tcp-list"), list_buf.size());

        butil::atomic<int> epollout_butex{0};
        EXPECT_EQ(1, transport->WaitEpollOut(
            &epollout_butex, false, butil::milliseconds_from_now(50)));

        char probe[64];
        errno = 0;
        const ssize_t nr = recv(fds[1], probe, sizeof(probe), MSG_DONTWAIT);
        EXPECT_EQ(-1, nr);
        EXPECT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK) << errno;
    }

    // Part 2: Deliberate TCP fallback (URMA_OFF) still routes writes through
    // _tcp_transport onto the TCP socket.
    {
        int fds[2];
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        butil::fd_guard peer(fds[1]);
        SocketOptions options;
        options.fd = fds[0];
        options.socket_mode = SOCKET_MODE_URMA;
        options.need_on_edge_trigger = true;
        SocketId id = INVALID_SOCKET_ID;
        ASSERT_EQ(0, Socket::Create(options, &id));
        SocketUniquePtr socket;
        ASSERT_EQ(0, Socket::Address(id, &socket));
        auto* transport = static_cast<UrmaTransport*>(socket->_transport.get());
        auto* endpoint = transport->GetUrmaEp();

        ASSERT_EQ(0, endpoint->AllocateResources(urma::UrmaConnectionRole::CLIENT));
        endpoint->FallbackToTcp(transport, false);
        EXPECT_EQ(UrmaTransport::URMA_OFF,
                  transport->_urma_state.load(butil::memory_order_acquire));

        butil::IOBuf tcp_buf;
        tcp_buf.append("tcp-fallback");
        EXPECT_EQ(static_cast<int>(strlen("tcp-fallback")),
                  transport->CutFromIOBuf(&tcp_buf));
        char probe[64]{};
        const ssize_t nr = recv(fds[1], probe, sizeof(probe), MSG_DONTWAIT);
        EXPECT_EQ(static_cast<ssize_t>(strlen("tcp-fallback")), nr);
        EXPECT_EQ(std::string("tcp-fallback"), std::string(probe, nr > 0 ? nr : 0));
        socket->SetFailed();
    }
}

TEST_F(UrmaConnectionTest, asymmetric_sq64_rq256_one_way_transfer_makes_progress) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;

    auto run_one_way = [&](int sender_sq, int sender_rq,
                           int receiver_sq, int receiver_rq,
                           size_t total_wrs) {
        SocketUniquePtr sender_sock, receiver_sock;
        SocketId sender_id = INVALID_SOCKET_ID, receiver_id = INVALID_SOCKET_ID;
        SocketOptions sopt;
        ASSERT_EQ(0, Socket::Create(sopt, &sender_id));
        ASSERT_EQ(0, Socket::Address(sender_id, &sender_sock));
        ASSERT_EQ(0, Socket::Create(sopt, &receiver_id));
        ASSERT_EQ(0, Socket::Address(receiver_id, &receiver_sock));

        urma::UrmaConnectionHandle sender, receiver;
        urma::UrmaConnectionOptions opts;
        urma::FLAGS_urma_sq_size = sender_sq;
        urma::FLAGS_urma_rq_size = sender_rq;
        opts.socket_id = sender_id;
        opts.role = urma::UrmaConnectionRole::CLIENT;
        ASSERT_EQ(0, provider->CreateConnection(opts, &sender));

        urma::FLAGS_urma_sq_size = receiver_sq;
        urma::FLAGS_urma_rq_size = receiver_rq;
        opts.socket_id = receiver_id;
        opts.role = urma::UrmaConnectionRole::SERVER;
        ASSERT_EQ(0, provider->CreateConnection(opts, &receiver));

        urma::UrmaConnectionDescription sender_desc, receiver_desc;
        ASSERT_EQ(0, sender->GetLocalDescription(&sender_desc));
        ASSERT_EQ(0, receiver->GetLocalDescription(&receiver_desc));
        ASSERT_EQ(0, sender->ImportPeer(receiver_desc));
        ASSERT_EQ(0, receiver->ImportPeer(sender_desc));
        ASSERT_EQ(0, sender->EnableReceive());
        ASSERT_EQ(0, receiver->EnableReceive());

        butil::IOBuf seed;
        {
            butil::IOBufAsZeroCopyOutputStream stream(&seed, 4096);
            void* buffer = nullptr;
            int length = 0;
            ASSERT_TRUE(stream.Next(&buffer, &length));
            ASSERT_GE(length, 64);
            memset(buffer, 'w', 64);
            stream.BackUp(length - 64);
        }

        const size_t target_bytes = total_wrs * 64;
        size_t sent_bytes = 0;
        int eagain_retries = 0;
        butil::IOBuf payload;
        butil::IOBuf* data[] = {&payload};
        while (sent_bytes < target_bytes && eagain_retries < 500) {
            if (payload.empty()) {
                payload = seed;
            }
            const ssize_t n = sender->CutFromIOBufList(data, 1);
            if (n > 0) {
                sent_bytes += static_cast<size_t>(n);
                eagain_retries = 0;
                continue;
            }
            ASSERT_EQ(EAGAIN, errno)
                << "sender_sq=" << sender_sq << " receiver_rq=" << receiver_rq
                << " sent_wrs=" << (sent_bytes / 64);
            ++eagain_retries;
            usleep(1000);
        }
        EXPECT_EQ(target_bytes, sent_bytes)
            << "One-way transfer stalled at " << (sent_bytes / 64)
            << " WRs (sender_sq=" << sender_sq
            << ", receiver_rq=" << receiver_rq << ")";

        if (sent_bytes == target_bytes) {
            for (int i = 0; i < 1000; ++i) {
                {
                    std::lock_guard<std::mutex> lock(connection_test_mutex);
                    if (connection_received[receiver_id].size() == target_bytes) {
                        break;
                    }
                }
                usleep(1000);
            }
            std::lock_guard<std::mutex> lock(connection_test_mutex);
            EXPECT_EQ(target_bytes, connection_received[receiver_id].size());
        }

        sender->Close();
        receiver->Close();
        sender.reset();
        receiver.reset();
        sender_sock->SetFailed();
        receiver_sock->SetFailed();
    };

    // Core case: sender SQ=64 (61 data slots), receiver RQ=256 (ACK at 127).
    run_one_way(64, 64, 256, 256, 300);
    // Same-host asymmetric configuration (both sides SQ=64, RQ=256).
    run_one_way(64, 256, 64, 256, 300);
    // Reverse asymmetry: sender SQ=256, receiver RQ=64 (ACK at 31).
    run_one_way(256, 256, 64, 64, 200);
}

TEST_F(UrmaConnectionTest, credit_ack_eagain_on_last_wr_retries_without_more_cqes) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    using HoldImmEagain = void (*)(bool);
    using ResetImmHits = void (*)();
    using GetImmHits = int (*)();
    auto hold_imm_eagain = reinterpret_cast<HoldImmEagain>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_hold_send_imm_eagain"));
    auto reset_imm_hits = reinterpret_cast<ResetImmHits>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_reset_send_imm_eagain_hits"));
    auto get_imm_hits = reinterpret_cast<GetImmHits>(dlsym(
        RTLD_DEFAULT, "brpc_urma_mock_send_imm_eagain_hits"));
    ASSERT_TRUE(hold_imm_eagain && reset_imm_hits && get_imm_hits);

    urma::FLAGS_urma_sq_size = 64;
    urma::FLAGS_urma_rq_size = 64;

    SocketUniquePtr sender_sock, receiver_sock;
    SocketId sender_id = INVALID_SOCKET_ID, receiver_id = INVALID_SOCKET_ID;
    SocketOptions sopt;
    ASSERT_EQ(0, Socket::Create(sopt, &sender_id));
    ASSERT_EQ(0, Socket::Address(sender_id, &sender_sock));
    ASSERT_EQ(0, Socket::Create(sopt, &receiver_id));
    ASSERT_EQ(0, Socket::Address(receiver_id, &receiver_sock));

    urma::UrmaConnectionHandle sender, receiver;
    urma::UrmaConnectionOptions opts;
    opts.socket_id = sender_id;
    opts.role = urma::UrmaConnectionRole::CLIENT;
    ASSERT_EQ(0, provider->CreateConnection(opts, &sender));
    opts.socket_id = receiver_id;
    opts.role = urma::UrmaConnectionRole::SERVER;
    ASSERT_EQ(0, provider->CreateConnection(opts, &receiver));

    urma::UrmaConnectionDescription sender_desc, receiver_desc;
    ASSERT_EQ(0, sender->GetLocalDescription(&sender_desc));
    ASSERT_EQ(0, receiver->GetLocalDescription(&receiver_desc));
    ASSERT_EQ(0, sender->ImportPeer(receiver_desc));
    ASSERT_EQ(0, receiver->ImportPeer(sender_desc));
    ASSERT_EQ(0, sender->EnableReceive());
    ASSERT_EQ(0, receiver->EnableReceive());

    struct HoldGuard {
        HoldImmEagain fn;
        ~HoldGuard() { fn(false); }
    } hold_guard{hold_imm_eagain};

    const size_t window_capacity = 64 - 3;  // 61 credits
    const size_t target_bytes = window_capacity * 64;

    butil::IOBuf seed;
    {
        butil::IOBufAsZeroCopyOutputStream stream(&seed, 4096);
        void* buffer = nullptr;
        int length = 0;
        ASSERT_TRUE(stream.Next(&buffer, &length));
        ASSERT_GE(length, 64);
        memset(buffer, 'c', 64);
        stream.BackUp(length - 64);
    }

    reset_imm_hits();
    hold_imm_eagain(true);

    // Exhaust the sender's entire credit window one-way while every credit ACK
    // (including the final WR's ACK) returns URMA_EAGAIN.
    size_t sent_bytes = 0;
    int eagain_retries = 0;
    butil::IOBuf payload;
    butil::IOBuf* data[] = {&payload};
    while (sent_bytes < target_bytes && eagain_retries < 1000) {
        if (payload.empty()) payload = seed;
        const ssize_t n = sender->CutFromIOBufList(data, 1);
        if (n > 0) {
            sent_bytes += static_cast<size_t>(n);
            continue;
        }
        ASSERT_EQ(EAGAIN, errno);
        ++eagain_retries;
        usleep(1000);
    }
    ASSERT_EQ(target_bytes, sent_bytes);

    // Wait until the receiver has processed all 61 WRs and attempted (and
    // failed with URMA_EAGAIN) its final credit ACK. No more CQEs will arrive.
    for (int i = 0; i < 1000; ++i) {
        {
            std::lock_guard<std::mutex> lock(connection_test_mutex);
            if (connection_received[receiver_id].size() == target_bytes) {
                break;
            }
        }
        usleep(1000);
    }
    {
        std::lock_guard<std::mutex> lock(connection_test_mutex);
        ASSERT_EQ(target_bytes, connection_received[receiver_id].size());
    }
    ASSERT_GT(get_imm_hits(), 0);
    ASSERT_FALSE(sender->IsWritable());

    // Clear provider backpressure. With no further RX or TX CQEs arriving, the
    // receiver must still retry and flush the restored credits.
    hold_imm_eagain(false);

    for (int i = 0; i < 1000 && !sender->IsWritable(); ++i) {
        usleep(1000);
    }
    EXPECT_TRUE(sender->IsWritable())
        << "Sender remained credit-starved after URMA_EAGAIN cleared";

    if (sender->IsWritable()) {
        payload = seed;
        EXPECT_EQ(64, sender->CutFromIOBufList(data, 1));
        for (int i = 0; i < 1000; ++i) {
            {
                std::lock_guard<std::mutex> lock(connection_test_mutex);
                if (connection_received[receiver_id].size() == target_bytes + 64) {
                    break;
                }
            }
            usleep(1000);
        }
        std::lock_guard<std::mutex> lock(connection_test_mutex);
        EXPECT_EQ(target_bytes + 64, connection_received[receiver_id].size());
    }

    sender->Close();
    receiver->Close();
    sender.reset();
    receiver.reset();
    sender_sock->SetFailed();
    receiver_sock->SetFailed();

    // Non-EAGAIN fatal SEND_IMM post failure must surface on_error instead of
    // being silently ignored.
    {
        using FailImmStatus = void (*)(int, int);
        auto fail_imm_status = reinterpret_cast<FailImmStatus>(dlsym(
            RTLD_DEFAULT, "brpc_urma_mock_fail_send_imm_status"));
        ASSERT_NE(nullptr, fail_imm_status);

        SocketUniquePtr s_sock, r_sock;
        SocketId s_id = INVALID_SOCKET_ID, r_id = INVALID_SOCKET_ID;
        ASSERT_EQ(0, Socket::Create(sopt, &s_id));
        ASSERT_EQ(0, Socket::Address(s_id, &s_sock));
        ASSERT_EQ(0, Socket::Create(sopt, &r_id));
        ASSERT_EQ(0, Socket::Address(r_id, &r_sock));

        urma::UrmaConnectionHandle s_conn, r_conn;
        opts.socket_id = s_id;
        opts.role = urma::UrmaConnectionRole::CLIENT;
        ASSERT_EQ(0, provider->CreateConnection(opts, &s_conn));
        opts.socket_id = r_id;
        opts.role = urma::UrmaConnectionRole::SERVER;
        ASSERT_EQ(0, provider->CreateConnection(opts, &r_conn));

        urma::UrmaConnectionDescription s_desc, r_desc;
        ASSERT_EQ(0, s_conn->GetLocalDescription(&s_desc));
        ASSERT_EQ(0, r_conn->GetLocalDescription(&r_desc));
        ASSERT_EQ(0, s_conn->ImportPeer(r_desc));
        ASSERT_EQ(0, r_conn->ImportPeer(s_desc));
        ASSERT_EQ(0, s_conn->EnableReceive());
        ASSERT_EQ(0, r_conn->EnableReceive());

        int errors_before = 0;
        {
            std::lock_guard<std::mutex> lock(connection_test_mutex);
            errors_before = connection_errors;
        }
        fail_imm_status(1, static_cast<int>(URMA_EINVAL));
        for (size_t i = 0; i < 40; ++i) {
            payload = seed;
            if (s_conn->CutFromIOBufList(data, 1) < 0) {
                break;
            }
        }
        int errors_after = errors_before;
        for (int i = 0; i < 1000; ++i) {
            {
                std::lock_guard<std::mutex> lock(connection_test_mutex);
                errors_after = connection_errors;
            }
            if (errors_after > errors_before) {
                break;
            }
            usleep(1000);
        }
        fail_imm_status(0, static_cast<int>(URMA_EINVAL));
        EXPECT_GT(errors_after, errors_before);

        s_conn->Close();
        r_conn->Close();
        s_conn.reset();
        r_conn.reset();
        s_sock->SetFailed();
        r_sock->SetFailed();
    }
}

TEST(UrmaConnectionProviderFactoryTest, selects_dedicated_and_rejects_unimplemented_pooled) {
    std::unique_ptr<urma::UrmaConnectionProvider> dedicated_provider;
    ASSERT_EQ(0, urma::CreateUrmaConnectionProvider(
        urma::UrmaResourceMode::DEDICATED, &dedicated_provider));
    ASSERT_NE(nullptr, dedicated_provider);
    EXPECT_TRUE(dedicated_provider->Shutdown());

    std::unique_ptr<urma::UrmaConnectionProvider> pooled_provider;
    errno = 0;
    EXPECT_EQ(-1, urma::CreateUrmaConnectionProvider(
        urma::UrmaResourceMode::POOLED, &pooled_provider));
    EXPECT_EQ(ENOTSUP, errno);
    EXPECT_EQ(nullptr, pooled_provider);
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
