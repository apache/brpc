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

#ifndef BRPC_TEST_RDMA_TEST_COMMON_H
#define BRPC_TEST_RDMA_TEST_COMMON_H

#include <gtest/gtest.h>

#if BRPC_WITH_RDMA

#include <netinet/in.h>
#include <sys/socket.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <unistd.h>
#include <algorithm>                            // std::min
#include <atomic>
#include <functional>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>
#include <google/protobuf/descriptor.h>
#include "bthread/bthread.h"
#include "bthread/butex.h"
#include "butil/atomicops.h"
#include "butil/endpoint.h"
#include "butil/fd_guard.h"
#include "butil/iobuf.h"
#include "butil/memory/scope_guard.h"
#include "butil/sys_byteorder.h"
#include "butil/time.h"
#include "bthread/condition_variable.h"
#include "bthread/countdown_event.h"
#include "brpc/acceptor.h"
#include "brpc/channel.h"
#include "brpc/controller.h"
#include "brpc/server.h"
#include "brpc/socket.h"
#include "brpc/errno.pb.h"
#include "brpc/parallel_channel.h"
#include "brpc/selective_channel.h"
#include "brpc/rdma_transport.h"
#include "brpc/rdma/block_pool.h"
#include "brpc/rdma/rdma_connection.h"
#include "brpc/rdma/rdma_endpoint.h"
#include "brpc/rdma/rq_connection.h"
#include "brpc/rdma/rdma_handshake.h"
#include "brpc/rdma/rdma_handshake_constants.h"
#include "brpc/rdma/rdma_handshake.pb.h"
#include "brpc/rdma/rdma_helper.h"
#include "brpc/policy/baidu_rpc_meta.pb.h"
#include "brpc/rdma/srq_worker.h"
#include "brpc_rdma_test_flags.h"
#include "rdma_test_helper.h"

namespace brpc {
DECLARE_bool(log_idle_connection_close);

namespace rdma {
DECLARE_bool(rdma_connect_srq);
DECLARE_bool(rdma_accept_srq);
DECLARE_bool(rdma_trace_verbose);
DECLARE_int32(rdma_memory_pool_max_regions);
DECLARE_int32(rdma_prepared_qp_cnt);
DECLARE_int32(rdma_srq_workers);
extern ibv_qp* (*IbvCreateQp)(ibv_pd*, ibv_qp_init_attr*);
extern bool g_skip_rdma_init;
extern butil::atomic<bool> g_rdma_available;
extern butil::atomic<bool> g_fail_resource_alloc_for_test;
}  // namespace rdma

namespace rdma_test {

inline void ListenOnLoopback(butil::fd_guard* listener) {
    listener->reset(butil::tcp_listen(TestEndpoint()));
    ASSERT_GE(*listener, 0);
    ASSERT_EQ(0, butil::get_local_side(*listener, &TestEndpoint()));
}

// write(2) may transfer less than asked for, so a test that cares about the
// whole buffer reaching the peer has to loop.
inline bool WriteAll(int fd, const void* buf, size_t len) {
    const uint8_t* p = (const uint8_t*)buf;
    for (size_t done = 0; done < len; ) {
        ssize_t n = write(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        done += n;
    }
    return true;
}

// Same for read(2). Returns false on error, on timeout (see ConnectToServer)
// and on EOF before the whole buffer arrived.
inline bool ReadAll(int fd, void* buf, size_t len) {
    uint8_t* p = (uint8_t*)buf;
    for (size_t done = 0; done < len; ) {
        ssize_t n = read(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        done += n;
    }
    return true;
}

inline int AcceptPeer(int listener) {
    pollfd pfd = {listener, POLLIN, 0};
    if (poll(&pfd, 1, WAIT_TIMEOUT_US / 1000) != 1) {
        return -1;
    }
    butil::fd_guard fd(accept(listener, nullptr, nullptr));
    if (fd < 0) {
        return -1;
    }
    timeval tv = {WAIT_TIMEOUT_US / 1000000, 0};
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
        return -1;
    }
    return fd.release();
}

inline bool ExpectSrqOnFirstHello() {
    return rdma::FLAGS_rdma_connect_srq && rdma::IsSrqAvailable();
}

inline void ReadHello(int fd, int version, bool expect_srq = ExpectSrqOnFirstHello()) {
    char magic[4];
    ASSERT_TRUE(ReadAll(fd, magic, sizeof(magic)));
    ASSERT_EQ(0, memcmp(magic, version == 3 ? "RDM3" : "RDMA", 4));
    if (version == 3) {
        uint32_t size_be;
        ASSERT_TRUE(ReadAll(fd, &size_be, sizeof(size_be)));
        uint32_t size = butil::NetToHost32(size_be);
        ASSERT_GT(size, 0u);
        ASSERT_LE(size, rdma::HELLO_V3_MAX_PB_SIZE);
        std::string body(size, '\0');
        ASSERT_TRUE(ReadAll(fd, &body[0], body.size()));
        rdma::RdmaHello hello;
        ASSERT_TRUE(hello.ParseFromString(body));
        ASSERT_FALSE(hello.has_declined());
        ASSERT_EQ(expect_srq ? 1u : 0u, hello.srq_protocol());
        ASSERT_EQ(expect_srq, hello.has_fc_window());
        if (expect_srq) {
            ASSERT_EQ(0u, hello.rq_size());
        } else {
            ASSERT_GE(hello.rq_size(), rdma::MIN_QP_SIZE);
        }
    } else {
        char body[rdma::HELLO_V2_MSG_LEN_MIN - 4];
        ASSERT_TRUE(ReadAll(fd, body, sizeof(body)));
        rdma::v2_wire::HelloMessage hello{};
        hello.Deserialize(body);
        ASSERT_EQ(rdma::HELLO_V2_MSG_LEN_MIN, hello.msg_len);
        ASSERT_EQ(rdma::HELLO_V2_VERSION, hello.hello_ver);
        ASSERT_EQ(rdma::IMPL_V2_VERSION, hello.impl_ver);
        ASSERT_GE(hello.rq_size, rdma::MIN_QP_SIZE);
    }
}

// Connect a raw socket to the test server. Note that `sin_addr` is taken from
// `TestEndpoint()`: a zeroed one means 0.0.0.0, which only happens to reach the local
// server on some systems. The receive timeout keeps a missing server reply from
// hanging the test forever.
inline void ConnectToServer(butil::fd_guard* sockfd) {
    sockaddr_in addr;
    bzero((char*)&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(TestEndpoint().port);
    addr.sin_addr = TestEndpoint().ip;
    sockfd->reset(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_TRUE(*sockfd >= 0);
    timeval tv;
    tv.tv_sec = WAIT_TIMEOUT_US / 1000000;
    tv.tv_usec = WAIT_TIMEOUT_US % 1000000;
    ASSERT_EQ(0, setsockopt(*sockfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));
    ASSERT_EQ(0, connect(*sockfd, (sockaddr*)&addr, sizeof(addr)));
}

// Polls until the endpoint reaches `expected` and returns the last state seen,
// so that ASSERT_RDMA_STATE() reports what the endpoint actually settled on.
inline rdma::RdmaEndpoint::State WaitForRdmaState(
        RdmaTransport* transport, rdma::RdmaEndpoint::State expected) {
    rdma::RdmaEndpoint::State state = transport->_rdma_ep->_state;
    WaitUntil([transport, expected, &state] {
        state = transport->_rdma_ep->_state;
        return state == expected;
    });
    return state;
}

// Waits for `transport` to reach `expected`, failing the test if it does not.
#define ASSERT_RDMA_STATE(expected, transport) \
    ASSERT_EQ(expected, WaitForRdmaState(transport, expected))

// Build a well-formed v2 client hello: "RDMA" followed by the 36B body.
inline void MakeV2ClientHello(uint8_t (&data)[rdma::HELLO_V2_MSG_LEN_MIN]) {
    rdma::v2_wire::HelloMessage msg{};
    msg.msg_len = rdma::HELLO_V2_MSG_LEN_MIN;
    msg.hello_ver = rdma::HELLO_V2_VERSION;
    msg.impl_ver = rdma::IMPL_V2_VERSION;
    msg.sq_size = 16;
    msg.rq_size = 16;
    msg.block_size = 8192;
    msg.qp_num = 0;
    msg.gid = rdma::GetRdmaGid();
    memcpy(data, "RDMA", 4);
    msg.Serialize(data + 4);
}

// Build a v3 wire packet from an RdmaHello: "RDM3" + `pb_size_be` + body.
inline std::string MakeV3Packet(const rdma::RdmaHello& msg) {
    std::string body;
    EXPECT_TRUE(msg.SerializeToString(&body));
    std::string packet;
    packet.reserve(4 + 4 + body.size());
    packet.append("RDM3", 4);
    uint32_t pb_size_be =
        butil::HostToNet32(static_cast<uint32_t>(body.size()));
    packet.append(reinterpret_cast<const char*>(&pb_size_be), 4);
    packet.append(body);
    return packet;
}

// Build a fully-valid RdmaHello: all 6 required fields are set, with
// values that pass RdmaHelloV3Wire::RdmaHelloValid().
//   - `block_size` = 8192 (>= MIN_BLOCK_SIZE)
//   - `sq_size` / `rq_size` = 16 (>= MIN_QP_SIZE)
//   - `gid` = exactly 16B (sizeof(ibv_gid))
//   - `qp_num` = 0  (allowed because `g_skip_rdma_init` in UT)
inline rdma::RdmaHello MakeValidV3Hello() {
    rdma::RdmaHello msg;
    msg.set_block_size(8192);
    msg.set_sq_size(16);
    msg.set_rq_size(16);
    msg.set_lid(0);
    ibv_gid gid = rdma::GetRdmaGid();
    msg.set_gid(std::string(reinterpret_cast<const char*>(gid.raw),
                            sizeof(gid.raw)));
    msg.set_qp_num(0);
    return msg;
}

inline rdma::RdmaHello MakeV3Refusal() {
    rdma::RdmaHello refusal;
    refusal.set_block_size(0);
    refusal.set_sq_size(0);
    refusal.set_rq_size(0);
    refusal.set_lid(0);
    refusal.set_gid(std::string(sizeof(ibv_gid), '\0'));
    refusal.set_qp_num(0);
    refusal.set_declined(true);
    return refusal;
}

}  // namespace rdma_test
}  // namespace brpc

#endif  // BRPC_WITH_RDMA

namespace brpc {
namespace rdma_test {

inline int RunRdmaTests(int argc, char** argv) {
#if BRPC_WITH_RDMA
    ParseRdmaTestFlags(argc, argv);
#endif
    testing::InitGoogleTest(&argc, argv);
#if BRPC_WITH_RDMA
    rdma::FLAGS_rdma_trace_verbose = true;
    rdma::FLAGS_rdma_memory_pool_max_regions = 2;
    FLAGS_log_idle_connection_close = true;
    if (!FLAGS_rdma_test_enable) {
        // Initialize the advertised block size and per-tag poller groups.
        // Precreating QPs would require a real RDMA device.
        GFLAGS_NAMESPACE::FlagSaver flags;
        rdma::FLAGS_rdma_prepared_qp_cnt = 0;
        if (rdma::RdmaEndpoint::GlobalInitialize() != 0) {
            return 1;
        }
        rdma::g_rdma_available.store(true, butil::memory_order_relaxed);
        rdma::g_skip_rdma_init = true;
    }
    BUTIL_SCOPE_EXIT {
        if (rdma::g_skip_rdma_init) {
            rdma::RdmaEndpoint::GlobalRelease();
        }
    };
#endif  // BRPC_WITH_RDMA
    return RUN_ALL_TESTS();
}

}  // namespace rdma_test
}  // namespace brpc

#endif  // BRPC_TEST_RDMA_TEST_COMMON_H
