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

using namespace brpc;
using namespace brpc::rdma_test;

// Simulate an old server rejecting v3, then return the fresh connection on
// which the client retries v2. Leave its v2 hello for the test to inspect.
static void AcceptV2Peer(int listener, butil::fd_guard* peer) {
    butil::fd_guard first(AcceptPeer(listener));
    ASSERT_GE(first, 0);
    ASSERT_NO_FATAL_FAILURE(ReadHello(first, 3));
    first.reset(-1);
    peer->reset(AcceptPeer(listener));
    ASSERT_GE(*peer, 0);
}

// Polls until the fd stream of `s` holds exactly `size` bytes. Tests asserting
// that a state did NOT change need this: waiting for the state itself would
// return before the peer had read anything at all.
static bool WaitForFdReadBuf(Socket* s, size_t size) {
    return WaitUntil([s, size] {
        return s->fd_input_processor().read_buf().size() == size;
    });
}

TEST_F(RdmaTest, client_handshake_cancels_failed_socket) {
    if (!rdma::g_skip_rdma_init) {
        GTEST_SKIP();
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = false;
    for (bool blocked_send : {false, true}) {
        SCOPED_TRACE(blocked_send);
        struct Result {
            butil::atomic<int> calls{0};
            int error{-1};
        } result;
        int fds[2];
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        butil::fd_guard client_fd(fds[0]);
        butil::fd_guard peer(fds[1]);
        SocketOptions options;
        options.socket_mode = SOCKET_MODE_RDMA;
        options.remote_side = TestEndpoint();
        options.on_edge_triggered_events =
            AdapterTransport::OnNewDataFromTcp;
        SocketId sid;
        ASSERT_EQ(0, Socket::Create(options, &sid));
        SocketUniquePtr socket;
        ASSERT_EQ(0, Socket::Address(sid, &socket));
        bool started = false;
        auto cleanup = butil::MakeScopeGuard([&] {
            socket->SetFailed();
            peer.reset(-1);
            if (started) {
                EXPECT_TRUE(WaitUntil([&] {
                    return result.calls.load(butil::memory_order_acquire) == 1;
                }));
            }
        });
        ASSERT_EQ(0, socket->ResetFileDescriptor(client_fd));
        client_fd.release();
        if (blocked_send) {
            int size = 4096;
            ASSERT_EQ(0, setsockopt(socket->fd(), SOL_SOCKET, SO_SNDBUF,
                                   &size, sizeof(size)));
            std::string padding(8192, 'x');
            while (write(socket->fd(), padding.data(), padding.size()) > 0 ||
                   errno == EINTR) {}
            ASSERT_EQ(EAGAIN, errno);
        }
        started = true;
        socket->_app_connect->StartConnect(socket.get(),
            [](int error, void* data) {
                auto* result = static_cast<Result*>(data);
                result->error = error;
                result->calls.fetch_add(1, butil::memory_order_release);
            }, &result);
        ASSERT_HANDSHAKE_PHASE(blocked_send ? handshake::HELLO_SEND :
                                        handshake::HELLO_WAIT, socket.get());
        char hello[rdma::HELLO_V3_MAX_PB_SIZE];
        ssize_t hello_size = 0;
        size_t prefix = rdma::HELLO_MAGIC_LEN + rdma::HELLO_V3_PB_SIZE_LEN;
        if (!blocked_send) {
            hello_size = recv(peer, hello, sizeof(hello), MSG_DONTWAIT);
            ASSERT_GT(hello_size, static_cast<ssize_t>(prefix));
            // Leave the v3 body pending in the IOPortal read.
            ASSERT_TRUE(WriteAll(peer, hello, prefix));
            ASSERT_TRUE(WaitUntil([&] {
                char byte;
                return recv(socket->fd(), &byte, 1,
                            MSG_PEEK | MSG_DONTWAIT) == -1 && errno == EAGAIN;
            }));
        }
        ASSERT_EQ(0, socket->SetFailed(ECANCELED, "Cancel RDMA handshake"));
        // Keep the peer open and silent. No EOF or explicit `StopConnect()`
        // call may be needed to release the handshake task.
        ASSERT_TRUE(WaitUntil([&] {
            return result.calls.load(butil::memory_order_acquire) == 1;
        }));
        EXPECT_EQ(EFAILEDSOCKET, result.error);
        EXPECT_EQ(handshake::FAILED,
                  AdapterTransport::Get(socket.get())->handshake_phase());
        if (!blocked_send) {
            ASSERT_TRUE(WriteAll(peer, hello + prefix, hello_size - prefix));
            uint32_t ack;
            EXPECT_EQ(-1, recv(peer, &ack, sizeof(ack), MSG_DONTWAIT));
            EXPECT_EQ(EAGAIN, errno);
            EXPECT_EQ(1, result.calls.load(butil::memory_order_acquire));
        }
    }
}

TEST_F(RdmaTest, client_close_before_hello_send) {
    StartServer();

    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    sockfd.reset(-1);
    // The helper's reference keeps the `Socket` alive even after the peer's
    // close event marks it failed. Recycling must wait until we release it.
    ASSERT_TRUE(WaitUntil([&s] { return s->Failed(); }));
    EXPECT_GE(s->fd(), 0);
    EXPECT_EQ(1u, _server._am->ConnectionCount());
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());
    ASSERT_TRUE(WaitUntil([this] {
        return _server._am->ConnectionCount() == 0;
    }));

    StopServer();
}

TEST_F(RdmaTest, client_hello_msg_invalid_magic_str) {
    StartServer();

    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());

    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    memcpy(data, "PRPC", 4);  // send as normal baidu_std protocol
    ASSERT_TRUE(WriteAll(sockfd, data, 4));
    // Wait for the bytes to show up in the fd stream (baidu_std wants 12B of
    // header, so they stay buffered). Waiting on the state instead would prove
    // nothing: it is already UNINIT before the server has read anything.
    ASSERT_TRUE(WaitForFdReadBuf(s.get(), 4));
    // A non-RDMA magic makes ParseRdmaHandshake return TRY_OTHERS and hand the
    // bytes to other protocols. It does not touch the endpoint state, so it
    // stays UNINIT (the old blocking handshake used to set FALLBACK_TCP here).
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());

    s.reset();
    StopServer();
}

TEST_F(RdmaTest, client_close_during_hello_send) {
    StartServer();

    SocketUniquePtr s;
    uint8_t data[8];

    butil::fd_guard sockfd1;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd1));
    s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    memcpy(data, "RD", 2);
    ASSERT_TRUE(WriteAll(sockfd1, data, 2));  // break in magic str
    // Fewer than 4 magic bytes: ParseRdmaHandshake can't tell yet, returns
    // NOT_ENOUGH_DATA and leaves the endpoint UNINIT (the old blocking
    // handshake used to set S_HELLO_WAIT before reading the magic). Wait for
    // the bytes to be buffered, the state alone would prove nothing.
    ASSERT_TRUE(WaitForFdReadBuf(s.get(), 2));
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    sockfd1.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    butil::fd_guard sockfd2;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd2));
    s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    memcpy(data, "RDMA", 4);
    ASSERT_TRUE(WriteAll(sockfd2, data, 4));  // break after magic str
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());
    sockfd2.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    butil::fd_guard sockfd3;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd3));
    s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    // Send the 4B magic plus a valid `msg_len` (=40) but no body, so the server
    // recognizes an RDMA v2 hello and waits for the remaining bytes. (A zero
    // `msg_len` would now be rejected up-front as a protocol error.)
    memcpy(data, "RDMA", 4);
    uint16_t v2_len = butil::HostToNet16(rdma::HELLO_V2_MSG_LEN_MIN);
    memcpy(data + 4, &v2_len, sizeof(v2_len));
    ASSERT_TRUE(WriteAll(sockfd3, data, 6));  // magic + `msg_len`, body missing
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());
    sockfd3.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

TEST_F(RdmaTest, client_hello_msg_invalid_len) {
    StartServer();

    SocketUniquePtr s;
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];

    butil::fd_guard sockfd1;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd1));
    s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    memcpy(data, "RDMA", 4);
    ASSERT_TRUE(WriteAll(sockfd1, data, 4)); // Write magic string.
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());
    memset(data + 4, 0, 36);
    ASSERT_TRUE(WriteAll(sockfd1, data + 4, 36));  // Write invalid length.
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    butil::fd_guard sockfd2;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd2));
    s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    memcpy(data, "RDMA", 4);
    ASSERT_TRUE(WriteAll(sockfd2, data, 4)); // Write magic string.
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());
    uint16_t len = butil::HostToNet16(35);
    memcpy(data + 4, &len, sizeof(len));
    memset(data + 6, 0, 34);
    ASSERT_TRUE(WriteAll(sockfd2, data + 4, 36));  // write invalid length
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

TEST_F(RdmaTest, client_hello_msg_invalid_version) {
    StartServer();

    SocketUniquePtr s;
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    uint16_t len = butil::HostToNet16(rdma::HELLO_V2_MSG_LEN_MIN);
    uint16_t ver = butil::HostToNet16(1);

    butil::fd_guard sockfd1;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd1));
    s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    memcpy(data, "RDMA", 4);
    ASSERT_TRUE(WriteAll(sockfd1, data, 4)); // Write magic string.
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());
    memcpy(data + 4, &len, 2);
    memset(data + 6, 0, 34);
    memcpy(data + 6, &ver, 2);  // `hello_ver` == 1, `impl_ver` == 0
    // Write the 36B base starting at `data + 4` (NOT `data`). Pre-Step-1 this
    // UT mistakenly wrote `data, 36` which included the leftover "RDMA"
    // magic at `data[0..4)`. The server parsed it as `msg_len` = 0x5244 and
    // happened to fall through to NegotiationValid (which then failed on
    // `hello_ver`). Now that Step 1 enforces a HELLO_V2_MSG_LEN_MAX upper bound,
    // such an oversized `msg_len` would be rejected before reaching the
    // version check, breaking the intent of this UT.
    ASSERT_TRUE(WriteAll(sockfd1, data + 4, 36));
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s.get());
    ASSERT_EQ(RdmaTransport::RDMA_OFF, RdmaTransportOf(s)->_rdma_state);
    uint32_t flags = 0;
    ASSERT_TRUE(WriteAll(sockfd1, &flags, sizeof(flags)));
    ASSERT_HANDSHAKE_PHASE(handshake::FALLBACK_TCP, s.get());
    sockfd1.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    butil::fd_guard sockfd2;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd2));
    s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    memcpy(data, "RDMA", 4);
    ASSERT_TRUE(WriteAll(sockfd2, data, 4)); // Write magic string.
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());
    memcpy(data + 4, &len, 2);
    memset(data + 6, 0, 32);
    memcpy(data + 8, &ver, 2);  // `hello_ver` == 0, `impl_ver` == 1
    // See comment above on `WriteAll(sockfd1, data + 4, 36)` for why we
    // write from `data + 4` instead of `data`.
    ASSERT_TRUE(WriteAll(sockfd2, data + 4, 36));
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s.get());
    ASSERT_EQ(RdmaTransport::RDMA_OFF, RdmaTransportOf(s)->_rdma_state);
    ASSERT_TRUE(WriteAll(sockfd2, &flags, sizeof(flags)));
    ASSERT_HANDSHAKE_PHASE(handshake::FALLBACK_TCP, s.get());
    sockfd2.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

TEST_F(RdmaTest, client_hello_msg_invalid_sq_rq_block_size) {
    StartServer();

    SocketUniquePtr s;
    uint32_t flags = butil::HostToNet32(0);
    rdma::v2_wire::HelloMessage msg{};
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    msg.msg_len = rdma::HELLO_V2_MSG_LEN_MIN;
    msg.hello_ver = rdma::HELLO_V2_VERSION;
    msg.impl_ver = rdma::IMPL_V2_VERSION;

    msg.sq_size = 10;
    msg.rq_size = 16;
    msg.block_size = 8192;
    memcpy(data, "RDMA", 4);
    msg.Serialize(data + 4);
    butil::fd_guard sockfd1;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd1));
    s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    ASSERT_TRUE(WriteAll(sockfd1, data, 4)); // Write magic string.
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());
    ASSERT_TRUE(WriteAll(sockfd1, data + 4, 36));
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s.get());
    ASSERT_EQ(RdmaTransport::RDMA_OFF, RdmaTransportOf(s)->_rdma_state);
    ASSERT_TRUE(WriteAll(sockfd1, &flags, sizeof(flags)));
    ASSERT_HANDSHAKE_PHASE(handshake::FALLBACK_TCP, s.get());
    sockfd1.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    msg.sq_size = 16;
    msg.rq_size = 10;
    msg.block_size = 8192;
    memcpy(data, "RDMA", 4);
    msg.Serialize(data + 4);
    butil::fd_guard sockfd2;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd2));
    s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    ASSERT_TRUE(WriteAll(sockfd2, data, 4)); // Write magic string.
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());
    ASSERT_TRUE(WriteAll(sockfd2, data + 4, 36));
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s.get());
    ASSERT_EQ(RdmaTransport::RDMA_OFF, RdmaTransportOf(s)->_rdma_state);
    ASSERT_TRUE(WriteAll(sockfd2, &flags, sizeof(flags)));
    ASSERT_HANDSHAKE_PHASE(handshake::FALLBACK_TCP, s.get());
    sockfd2.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    msg.sq_size = 16;
    msg.rq_size = 16;
    msg.block_size = 1000;
    memcpy(data, "RDMA", 4);
    msg.Serialize(data + 4);
    butil::fd_guard sockfd3;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd3));
    s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    ASSERT_TRUE(WriteAll(sockfd3, data, 4)); // Write magic string.
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());
    ASSERT_TRUE(WriteAll(sockfd3, data + 4, 36));
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s.get());
    ASSERT_EQ(RdmaTransport::RDMA_OFF, RdmaTransportOf(s)->_rdma_state);
    ASSERT_TRUE(WriteAll(sockfd3, &flags, sizeof(flags)));
    ASSERT_HANDSHAKE_PHASE(handshake::FALLBACK_TCP, s.get());
    sockfd3.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

TEST_F(RdmaTest, client_close_after_qp_build) {
    StartServer();

    SocketUniquePtr s;
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    MakeV2ClientHello(data);

    butil::fd_guard sockfd1;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd1));
    s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    ASSERT_TRUE(WriteAll(sockfd1, data, sizeof(data)));
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s.get());
    sockfd1.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

TEST_F(RdmaTest, client_close_during_ack_send) {
    StartServer();

    SocketUniquePtr s;
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    MakeV2ClientHello(data);

    butil::fd_guard sockfd1;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd1));
    s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    ASSERT_TRUE(WriteAll(sockfd1, data, 4)); // Write magic string.
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());
    ASSERT_TRUE(WriteAll(sockfd1, data + 4, 36));
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s.get());
    uint32_t flags = butil::HostToNet32(1);
    ASSERT_TRUE(WriteAll(sockfd1, &flags, sizeof(flags)));
    ASSERT_HANDSHAKE_PHASE(handshake::ESTABLISHED, s.get());
    sockfd1.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

TEST_F(RdmaTest, client_close_after_ack_send) {
    StartServer();

    SocketUniquePtr s;
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    MakeV2ClientHello(data);

    butil::fd_guard sockfd1;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd1));
    s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    ASSERT_TRUE(WriteAll(sockfd1, data, 4)); // Write magic string.
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());
    ASSERT_TRUE(WriteAll(sockfd1, data + 4, 36));
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s.get());
    uint32_t flags = butil::HostToNet32(0);
    ASSERT_TRUE(WriteAll(sockfd1, &flags, sizeof(flags)));
    ASSERT_HANDSHAKE_PHASE(handshake::FALLBACK_TCP, s.get());
    ASSERT_EQ(RdmaTransport::RDMA_OFF, RdmaTransportOf(s)->_rdma_state);
    sockfd1.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    butil::fd_guard sockfd2;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd2));
    s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    ASSERT_TRUE(WriteAll(sockfd2, data, 4)); // Write magic string.
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());
    ASSERT_TRUE(WriteAll(sockfd2, data + 4, 36));
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s.get());
    flags = butil::HostToNet32(1);
    ASSERT_TRUE(WriteAll(sockfd2, &flags, sizeof(flags)));
    ASSERT_HANDSHAKE_PHASE(handshake::ESTABLISHED, s.get());
    sockfd2.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

TEST_F(RdmaTest, client_send_data_on_tcp_after_ack_send) {
    StartServer();

    SocketUniquePtr s;
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    MakeV2ClientHello(data);

    butil::fd_guard sockfd1;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd1));
    s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    ASSERT_TRUE(WriteAll(sockfd1, data, 4)); // Write magic string.
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());
    ASSERT_TRUE(WriteAll(sockfd1, data + 4, 36));
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s.get());
    uint32_t flags = butil::HostToNet32(0);
    ASSERT_TRUE(WriteAll(sockfd1, &flags, sizeof(flags)));
    ASSERT_HANDSHAKE_PHASE(handshake::FALLBACK_TCP, s.get());
    // 4 more bytes on a fd that fell back to TCP are not a protocol baidu_std
    // knows, so the connection is dropped.
    ASSERT_TRUE(WriteAll(sockfd1, &flags, sizeof(flags)));
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    butil::fd_guard sockfd2;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd2));
    s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    ASSERT_TRUE(WriteAll(sockfd2, data, 4)); // Write magic string.
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());
    ASSERT_TRUE(WriteAll(sockfd2, data + 4, 36));
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s.get());
    flags = butil::HostToNet32(1);
    ASSERT_TRUE(WriteAll(sockfd2, &flags, sizeof(flags)));
    ASSERT_HANDSHAKE_PHASE(handshake::ESTABLISHED, s.get());
    // Once RDMA is on the fd carries no RPC data at all, so this is an error.
    ASSERT_TRUE(WriteAll(sockfd2, &flags, sizeof(flags)));
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

// Connect, push a well-formed v2 hello and read back the server's reply, which
// leaves the server in S_ACK_WAIT waiting for the 4B ACK.
static void HandshakeUntilAckWait(butil::fd_guard* sockfd) {
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(sockfd));

    uint8_t hello[rdma::HELLO_V2_MSG_LEN_MIN];
    MakeV2ClientHello(hello);
    ASSERT_TRUE(WriteAll(*sockfd, hello, sizeof(hello)));
    // The server answers only once it has consumed our hello, so reading the
    // whole reply is a synchronization point: no sleeping needed here.
    uint8_t reply[rdma::HELLO_V2_MSG_LEN_MIN];
    ASSERT_TRUE(ReadAll(*sockfd, reply, sizeof(reply)));
}

// A client is free to pipeline its first request right behind the handshake
// ACK. Only the 4B ACK belongs to the handshake. Whatever follows it must be
// handed over to the real protocol instead of dropping the connection.
static void SendAndVerifyFallbackEcho(int sockfd, bool include_ack, uint64_t id) {
    test::EchoRequest request;
    request.set_message("fallback");
    request.set_code(42);
    Controller cntl;
    butil::IOBuf body;
    policy::SerializeRpcRequest(&body, &cntl, &request);
    butil::IOBuf packet;
    policy::PackRpcRequest(&packet, nullptr, id,
        test::EchoService::descriptor()->FindMethodByName("Echo"),
        &cntl, body, nullptr);
    ASSERT_FALSE(cntl.Failed());

    std::string bytes(include_ack ? sizeof(uint32_t) : 0, '\0');
    bytes += packet.to_string();
    ASSERT_TRUE(WriteAll(sockfd, bytes.data(), bytes.size()));

    uint8_t header[12];
    ASSERT_TRUE(ReadAll(sockfd, header, sizeof(header)));
    ASSERT_EQ(0, memcmp(header, "PRPC", 4));
    uint32_t total_size;
    uint32_t meta_size;
    memcpy(&total_size, header + 4, sizeof(total_size));
    memcpy(&meta_size, header + 8, sizeof(meta_size));
    total_size = butil::NetToHost32(total_size);
    meta_size = butil::NetToHost32(meta_size);
    ASSERT_LE(meta_size, total_size);
    ASSERT_GT(total_size, 0u);
    ASSERT_LT(total_size, 65536u);
    std::string response(total_size, '\0');
    ASSERT_TRUE(ReadAll(sockfd, &response[0], response.size()));
    policy::RpcMeta meta;
    ASSERT_TRUE(meta.ParseFromArray(response.data(), meta_size));
    ASSERT_EQ(id, meta.correlation_id());
    ASSERT_EQ(0, meta.response().error_code());
    test::EchoResponse echo;
    ASSERT_TRUE(echo.ParseFromArray(response.data() + meta_size,
                                   total_size - meta_size));
    ASSERT_EQ("MyEchoService", echo.message());
    ASSERT_EQ(1, echo.code_list_size());
    ASSERT_EQ(42, echo.code_list(0));
}

class ResourceAllocFailGuard {
public:
    explicit ResourceAllocFailGuard(bool v)
        : _saved(rdma::g_fail_resource_alloc_for_test) {
        rdma::g_fail_resource_alloc_for_test = v;
    }
    ~ResourceAllocFailGuard() { rdma::g_fail_resource_alloc_for_test = _saved; }

private:
    bool _saved;
};

TEST_F(RdmaTest, complete_rpc_after_negative_ack_or_allocation_failure) {
    for (bool fail : {false, true}) {
        ResourceAllocFailGuard guard(fail);
        StartServer();
        butil::fd_guard sockfd;
        ASSERT_NO_FATAL_FAILURE(HandshakeUntilAckWait(&sockfd));
        auto held = WaitForServerSocket();
        Socket* s = held.get();
        ASSERT_NE(nullptr, s);
        ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s);

        ASSERT_NO_FATAL_FAILURE(SendAndVerifyFallbackEcho(sockfd, true, 123));
        ASSERT_HANDSHAKE_PHASE(handshake::FALLBACK_TCP, s);
        auto* transport = RdmaTransportOf(s);
        EXPECT_EQ(RdmaTransport::RDMA_OFF, transport->_rdma_state);
        EXPECT_EQ(nullptr, transport->_rdma_ep->_connection);
        ASSERT_FALSE(s->Failed());
        sockfd.reset(-1);
        held.reset();
        ASSERT_TRUE(WaitForServerSocketGone());
        StopServer();
    }
}

TEST_F(RdmaTest, provisional_rq_errors_preserve_tcp_fallback) {
    StartServer();
    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(HandshakeUntilAckWait(&sockfd));
    auto held = WaitForServerSocket();
    Socket* socket = held.get();
    ASSERT_NE(nullptr, socket);
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, socket);
    const uint64_t fd_version = socket->fd_version();
    auto* endpoint = RdmaTransportOf(socket)->GetRdmaEp();
    auto pending = std::make_shared<rdma::RqConnection>(socket);
    endpoint->_connection = pending;

    pending->FailFromAsyncEvent();
    ASSERT_FALSE(socket->Failed());
    ASSERT_NO_FATAL_FAILURE(SendAndVerifyFallbackEcho(sockfd, true, 124));
    ASSERT_HANDSHAKE_PHASE(handshake::FALLBACK_TCP, socket);
    pending->FailFromAsyncEvent();
    EXPECT_FALSE(socket->Failed());
    EXPECT_TRUE(socket->HasFileDescriptorVersion(fd_version));
    ASSERT_NO_FATAL_FAILURE(SendAndVerifyFallbackEcho(sockfd, false, 125));

    sockfd.reset(-1);
    held.reset();
    ASSERT_TRUE(WaitForServerSocketGone());
    StopServer();
}

TEST_F(RdmaTest, positive_ack_cannot_commit_a_failed_qp) {
    StartServer();
    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(HandshakeUntilAckWait(&sockfd));
    auto held = WaitForServerSocket();
    Socket* socket = held.get();
    ASSERT_NE(nullptr, socket);
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, socket);
    auto* transport = RdmaTransportOf(socket);
    auto pending = std::make_shared<rdma::RqConnection>(socket);
    transport->GetRdmaEp()->_connection = pending;

    pending->FailFromAsyncEvent();
    ASSERT_FALSE(socket->Failed());
    const uint32_t accepted_ack = butil::HostToNet32(1);
    ASSERT_TRUE(WriteAll(sockfd, &accepted_ack, sizeof(accepted_ack)));
    ASSERT_HANDSHAKE_PHASE(handshake::FAILED, socket);
    EXPECT_FALSE(transport->UpgradeActive());

    sockfd.reset(-1);
    held.reset();
    ASSERT_TRUE(WaitForServerSocketGone());
    StopServer();
}

TEST_F(RdmaTest, v2_server_preserves_coalesced_ack_after_extension) {
    StartServer();

    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd));
    auto held = WaitForServerSocket();
    Socket* s = held.get();
    ASSERT_NE(nullptr, s);
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s);

    // Build a v2 hello with msg_len = 48 (40 base + 8B zero tail).
    rdma::v2_wire::HelloMessage msg{};
    msg.msg_len = 48;
    msg.hello_ver = rdma::HELLO_V2_VERSION;
    msg.impl_ver = rdma::IMPL_V2_VERSION;
    msg.sq_size = 16;
    msg.rq_size = 16;
    msg.block_size = 8192;
    msg.qp_num = 0;
    msg.gid = rdma::GetRdmaGid();

    uint8_t buf[52];
    memcpy(buf, "RDMA", 4);
    msg.Serialize(buf + 4);
    memset(buf + 40, 0x00, 8);  // 8B zero tail
    // Coalesce the real ACK with the hello. The v2 parser must consume only
    // msg_len bytes and preserve the ACK for the next handshake step.
    uint32_t flags = butil::HostToNet32(1);
    memcpy(buf + 48, &flags, sizeof(flags));
    ASSERT_TRUE(WriteAll(sockfd, buf, sizeof(buf)));

    ASSERT_HANDSHAKE_PHASE(handshake::ESTABLISHED, s);

    sockfd.reset(-1);
    held.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

TEST_F(RdmaTest, client_rechecks_tcp_eof_after_handshake) {
    if (!rdma::g_skip_rdma_init) {
        GTEST_SKIP() << "Uses a simulated QP";
    }
    GFLAGS_NAMESPACE::FlagSaver flags;
    rdma::FLAGS_rdma_connect_srq = false;
    for (bool enabled : {false, true}) {
        SCOPED_TRACE(enabled);
        int fds[2];
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        butil::fd_guard peer(fds[1]);
        SocketOptions options;
        options.socket_mode = SOCKET_MODE_RDMA;
        options.user = get_client_side_messenger();
        options.fd = fds[0];
        SocketId sid;
        ASSERT_EQ(0, Socket::Create(options, &sid));
        SocketUniquePtr socket;
        ASSERT_EQ(0, Socket::Address(sid, &socket));
        BUTIL_SCOPE_EXIT { socket->SetFailed(); };

        const auto reply = enabled ? MakeValidV3Hello() : MakeV3Refusal();
        const std::string packet = MakeV3Packet(reply);
        ASSERT_TRUE(WriteAll(peer, packet.data(), packet.size()));
        ASSERT_EQ(0, shutdown(peer, SHUT_WR));

        // Deliver the sole read notification while the handshake owns the fd.
        // The final hello is already queued with EOF behind it.
        auto* adapter = AdapterTransport::Get(socket.get());
        adapter->handshake_session()->set_phase(handshake::HELLO_WAIT);
        socket->_nevent.store(1, butil::memory_order_relaxed);
        AdapterTransport::OnNewDataFromTcp(socket.get());
        ASSERT_EQ(0, socket->_nevent.load(butil::memory_order_relaxed));

        int completion = -1;
        ASSERT_EQ(0, AdapterTransport::StartClientUpgradeImpl(socket.get(),
            [](int error, void* arg) { *static_cast<int*>(arg) = error; },
            &completion,
            [](bthread_t*, const bthread_attr_t*, void* (*run)(void*), void* arg) {
                run(arg);
                return 0;
            }));
        EXPECT_EQ(EFAILEDSOCKET, completion);
        EXPECT_TRUE(socket->Failed());
        EXPECT_EQ(EEOF, socket->non_zero_error_code());
    }
}

TEST_F(RdmaTest, server_accepts_data_pipelined_behind_fallback_ack) {
    StartServer();

    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(HandshakeUntilAckWait(&sockfd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    auto* transport = RdmaTransportOf(s);
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s.get());

    // An ACK asking for TCP, plus the first 4 bytes of a baidu_std request. One
    // write, so that both end up in the same read on the server.
    uint8_t ack_and_data[rdma::HELLO_ACK_LEN + 4];
    const uint32_t flags = butil::HostToNet32(0);
    memcpy(ack_and_data, &flags, rdma::HELLO_ACK_LEN);
    memcpy(ack_and_data + rdma::HELLO_ACK_LEN, "PRPC", 4);
    ASSERT_TRUE(WriteAll(sockfd, ack_and_data, sizeof(ack_and_data)));

    // The handshake took the ACK only and left "PRPC" to baidu_std, which is
    // now waiting for the rest of its 12B header. So the connection lives on
    // with those 4 bytes still buffered. Note that baidu_std gets them a moment
    // after the handshake gave up the stream, hence the wait.
    ASSERT_HANDSHAKE_PHASE(handshake::FALLBACK_TCP, s.get());
    ASSERT_EQ(RdmaTransport::RDMA_OFF, transport->_rdma_state);
    ASSERT_TRUE(GetSocketFromServer(0) != nullptr);
    ASSERT_TRUE(WaitForFdReadBuf(s.get(), 4));

    sockfd.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

// Once RDMA is on, the TCP fd is no longer an RPC channel, so bytes trailing
// the ACK can only be a protocol error.
TEST_F(RdmaTest, server_rejects_data_pipelined_behind_rdma_ack) {
    StartServer();

    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(HandshakeUntilAckWait(&sockfd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s.get());

    uint8_t ack_and_data[rdma::HELLO_ACK_LEN + 4];
    const uint32_t flags = butil::HostToNet32(rdma::HELLO_ACK_RDMA_OK);
    memcpy(ack_and_data, &flags, rdma::HELLO_ACK_LEN);
    memcpy(ack_and_data + rdma::HELLO_ACK_LEN, "PRPC", 4);
    ASSERT_TRUE(WriteAll(sockfd, ack_and_data, sizeof(ack_and_data)));

    // Release the test's reference so recycling can destroy the endpoint.
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

// Once RDMA is on, the server must stop parsing its TCP fd altogether.
TEST_F(RdmaTest, server_stops_parsing_tcp_fd_once_rdma_is_on) {
    StartServer();

    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(HandshakeUntilAckWait(&sockfd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    auto* transport = RdmaTransportOf(s);
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s.get());

    // A bare ACK asking for RDMA. Nothing trails it, so the handshake ends in
    // ESTABLISHED instead of being rejected (see the test above).
    const uint32_t flags = butil::HostToNet32(rdma::HELLO_ACK_RDMA_OK);
    ASSERT_TRUE(WriteAll(sockfd, &flags, sizeof(flags)));
    ASSERT_HANDSHAKE_PHASE(handshake::ESTABLISHED, s.get());
    ASSERT_EQ(RdmaTransport::RDMA_ON, transport->_rdma_state);
    ASSERT_TRUE(GetSocketFromServer(0) != nullptr);

    ASSERT_TRUE(WriteAll(sockfd, "PRPC", 4));
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

// The same bytes on the stream carried by the QP are a real RPC, and the handler
// must decline so that CutInputMessage() moves on to the protocol handlers.
TEST_F(RdmaTest, server_parses_qp_stream_after_rdma_is_on) {
    StartServer();

    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(HandshakeUntilAckWait(&sockfd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    auto* transport = RdmaTransportOf(s);
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s.get());

    const uint32_t flags = butil::HostToNet32(rdma::HELLO_ACK_RDMA_OK);
    ASSERT_TRUE(WriteAll(sockfd, &flags, sizeof(flags)));
    ASSERT_HANDSHAKE_PHASE(handshake::ESTABLISHED, s.get());

    InputMessengerProcessor& qp_stream = transport->_rdma_ep->_input_processor;
    ASSERT_TRUE(qp_stream.read_buf().empty());
    qp_stream.read_buf().append("PRPC");
    InputMessageClosure last_msg;
    // The real caller stamps messages with cpuwide_time_us() and derives
    // `base_realtime` from it, so feed ProcessNewMessage() the same time
    // domain: `received_us` also ends up in `Socket::_last_readtime_us`.
    const uint64_t received_us = butil::cpuwide_time_us();
    const uint64_t base_realtime = butil::gettimeofday_us() - received_us;
    ASSERT_EQ(0, qp_stream.ProcessNewMessage(
                     4, false, received_us, base_realtime, &last_msg));
    // baidu_std claimed the stream and is waiting for the rest of its header.
    ASSERT_EQ((int)PROTOCOL_BAIDU_STD, s->preferred_index());
    ASSERT_EQ(4u, qp_stream.read_buf().size());
    ASSERT_TRUE(s->fd_input_processor().read_buf().empty());
    ASSERT_EQ(handshake::ESTABLISHED, AdapterTransport::Get(s.get())->handshake_phase());
    ASSERT_FALSE(s->Failed());

    s.reset();
    StopServer();
}

// After the handshake is over, CutInputMessage() still offers the data to every
// registered handler, this one included. It must decline instead of reading the
// data as a fresh client hello.
TEST_F(RdmaTest, server_declines_handshake_bytes_after_fallback) {
    StartServer();

    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(HandshakeUntilAckWait(&sockfd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);

    const uint32_t flags = butil::HostToNet32(0);
    ASSERT_TRUE(WriteAll(sockfd, &flags, sizeof(flags)));
    ASSERT_HANDSHAKE_PHASE(handshake::FALLBACK_TCP, s.get());

    // Replay a valid hello. baidu_std rejects it and no other protocol claims
    // it, so the connection is dropped. What must NOT happen is a second
    // handshake: that would answer with another server hello.
    uint8_t hello[rdma::HELLO_V2_MSG_LEN_MIN];
    MakeV2ClientHello(hello);
    ASSERT_TRUE(WriteAll(sockfd, hello, sizeof(hello)));

    // Release the test's reference so recycling can destroy the endpoint.
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());
    uint8_t reply[rdma::HELLO_V2_MSG_LEN_MIN];
    ASSERT_LE(recv(sockfd, reply, sizeof(reply), MSG_DONTWAIT), 0);

    StopServer();
}

TEST_F(RdmaTest, fd_and_qp_input_streams_are_separate) {
    StartServer();

    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    auto* transport = RdmaTransportOf(s);

    // The fd stream belongs to the Socket, the QP stream to the endpoint.
    InputMessengerProcessor& fd_stream = s->fd_input_processor();
    InputMessengerProcessor& qp_stream = transport->_rdma_ep->_input_processor;
    ASSERT_NE(&fd_stream, &qp_stream);
    ASSERT_NE(&fd_stream.read_buf(), &qp_stream.read_buf());

    // Two magic bytes are too few to dispatch on, so they stay buffered. In the
    // fd stream, and only there.
    ASSERT_TRUE(WriteAll(sockfd, "RD", 2));
    ASSERT_TRUE(WaitForFdReadBuf(s.get(), 2));
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());
    ASSERT_EQ(2u, fd_stream.read_buf().size());
    ASSERT_TRUE(qp_stream.read_buf().empty());

    sockfd.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

TEST_F(RdmaTest, server_miss_before_hello_send) {
    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(ListenOnLoopback(&sockfd));

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 5000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(TestEndpoint(), &chan_options));

    Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(__FUNCTION__);
    google::protobuf::Closure* done = DoNothing();
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);

    SocketUniquePtr s;
    ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &s));
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());

    butil::fd_guard acc_fd(accept(sockfd, nullptr, nullptr));
    ASSERT_TRUE(acc_fd >= 0);
    bthread_id_join(cntl.call_id());

    ASSERT_EQ(ETIMEDOUT, cntl.ErrorCode());
}

TEST_F(RdmaTest, server_close_before_hello_send) {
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
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);

    SocketUniquePtr s;
    ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &s));
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());

    butil::fd_guard acc_fd;
    ASSERT_NO_FATAL_FAILURE(AcceptV2Peer(sockfd, &acc_fd));
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    ASSERT_TRUE(ReadAll(acc_fd, data, sizeof(data)));
    acc_fd.reset(-1);
    ASSERT_HANDSHAKE_PHASE(handshake::FAILED, s.get());
    bthread_id_join(cntl.call_id());

    ASSERT_EQ(EEOF, cntl.ErrorCode());
}

TEST_F(RdmaTest, server_miss_during_magic_str) {
    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(ListenOnLoopback(&sockfd));

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 5000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(TestEndpoint(), &chan_options));

    Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(__FUNCTION__);
    google::protobuf::Closure* done = DoNothing();
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);

    SocketUniquePtr s;
    ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &s));
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());

    butil::fd_guard acc_fd;
    ASSERT_NO_FATAL_FAILURE(AcceptV2Peer(sockfd, &acc_fd));
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    ASSERT_TRUE(ReadAll(acc_fd, data, sizeof(data)));
    ASSERT_TRUE(WriteAll(acc_fd, "RD", 2));
    // Half a magic is not enough to decide anything. The handshake must stop
    // at the connection deadline, before the longer RPC timeout.
    bthread_id_join(cntl.call_id());

    ASSERT_EQ(ETIMEDOUT, cntl.ErrorCode());
}

TEST_F(RdmaTest, server_close_during_magic_str) {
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
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);

    SocketUniquePtr s;
    ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &s));
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());

    butil::fd_guard acc_fd;
    ASSERT_NO_FATAL_FAILURE(AcceptV2Peer(sockfd, &acc_fd));
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    ASSERT_TRUE(ReadAll(acc_fd, data, sizeof(data)));
    // Half a magic and then EOF. TCP keeps the order, so the client always sees
    // the two bytes first and then the close, which is what this test is about.
    ASSERT_TRUE(WriteAll(acc_fd, "RD", 2));
    acc_fd.reset(-1);
    ASSERT_HANDSHAKE_PHASE(handshake::FAILED, s.get());
    bthread_id_join(cntl.call_id());

    ASSERT_EQ(EEOF, cntl.ErrorCode());
}

TEST_F(RdmaTest, server_hello_invalid_magic_str) {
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
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);

    SocketUniquePtr s;
    ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &s));
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());

    butil::fd_guard acc_fd;
    ASSERT_NO_FATAL_FAILURE(AcceptV2Peer(sockfd, &acc_fd));
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    ASSERT_TRUE(ReadAll(acc_fd, data, sizeof(data)));
    ASSERT_EQ(4, write(acc_fd, "ABCD", 4));
    ASSERT_HANDSHAKE_PHASE(handshake::FAILED, s.get());
    bthread_id_join(cntl.call_id());

    ASSERT_EQ(EPROTO, cntl.ErrorCode());
}

TEST_F(RdmaTest, server_miss_during_hello_msg) {
    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(ListenOnLoopback(&sockfd));

    Channel channel;
    ChannelOptions chan_options;
    chan_options.socket_mode = SOCKET_MODE_RDMA;
    chan_options.connect_timeout_ms = 500;
    chan_options.timeout_ms = 5000;
    chan_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(TestEndpoint(), &chan_options));

    Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(__FUNCTION__);
    google::protobuf::Closure* done = DoNothing();
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);

    SocketUniquePtr s;
    ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &s));
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());

    butil::fd_guard acc_fd;
    ASSERT_NO_FATAL_FAILURE(AcceptV2Peer(sockfd, &acc_fd));
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    ASSERT_TRUE(ReadAll(acc_fd, data, sizeof(data)));
    ASSERT_EQ(4, write(acc_fd, "RDMA", 4));
    const uint16_t msg_len = butil::HostToNet16(
        static_cast<uint16_t>(rdma::HELLO_V2_MSG_LEN_MIN));
    ASSERT_TRUE(WriteAll(acc_fd, &msg_len, sizeof(msg_len)));
    bthread_id_join(cntl.call_id());

    ASSERT_EQ(ETIMEDOUT, cntl.ErrorCode());
}

TEST_F(RdmaTest, server_close_during_hello_msg) {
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
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);

    SocketUniquePtr s;
    ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &s));
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());

    butil::fd_guard acc_fd;
    ASSERT_NO_FATAL_FAILURE(AcceptV2Peer(sockfd, &acc_fd));
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    ASSERT_TRUE(ReadAll(acc_fd, data, sizeof(data)));
    ASSERT_EQ(4, write(acc_fd, "RDMA", 4));
    const uint16_t msg_len = butil::HostToNet16(
        static_cast<uint16_t>(rdma::HELLO_V2_MSG_LEN_MIN));
    ASSERT_TRUE(WriteAll(acc_fd, &msg_len, sizeof(msg_len)));
    acc_fd.reset(-1);
    ASSERT_HANDSHAKE_PHASE(handshake::FAILED, s.get());
    bthread_id_join(cntl.call_id());

    ASSERT_EQ(EEOF, cntl.ErrorCode());
}

TEST_F(RdmaTest, server_hello_invalid_msg_len) {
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
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);

    SocketUniquePtr s;
    ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &s));
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());

    butil::fd_guard acc_fd;
    ASSERT_NO_FATAL_FAILURE(AcceptV2Peer(sockfd, &acc_fd));
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    ASSERT_TRUE(ReadAll(acc_fd, data, sizeof(data)));
    memcpy(data, "RDMA", 4);
    uint16_t len = butil::HostToNet16(35);
    memcpy(data + 4, &len, 2);
    memset(data + 6, 0, 32);
    ASSERT_EQ(rdma::HELLO_V2_MSG_LEN_MIN, write(acc_fd, data, rdma::HELLO_V2_MSG_LEN_MIN));
    ASSERT_HANDSHAKE_PHASE(handshake::FAILED, s.get());
    bthread_id_join(cntl.call_id());

    ASSERT_EQ(EPROTO, cntl.ErrorCode());
}

TEST_F(RdmaTest, server_hello_invalid_version) {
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
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);

    SocketUniquePtr s;
    ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &s));
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());

    butil::fd_guard acc_fd;
    ASSERT_NO_FATAL_FAILURE(AcceptV2Peer(sockfd, &acc_fd));
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    ASSERT_TRUE(ReadAll(acc_fd, data, sizeof(data)));
    memcpy(data, "RDMA", 4);
    uint16_t len = butil::HostToNet16(rdma::HELLO_V2_MSG_LEN_MIN);
    memcpy(data + 4, &len, 2);
    memset(data + 6, 0, 32);
    ASSERT_EQ(rdma::HELLO_V2_MSG_LEN_MIN, write(acc_fd, data, rdma::HELLO_V2_MSG_LEN_MIN));
    ASSERT_HANDSHAKE_PHASE(handshake::FALLBACK_TCP, s.get());
    ASSERT_EQ(4, read(acc_fd, data, 4));
    uint32_t* tmp = (uint32_t*)data;
    ASSERT_EQ(0, butil::NetToHost32(*tmp));
    bthread_id_join(cntl.call_id());

    ASSERT_EQ(ERPCTIMEDOUT, cntl.ErrorCode());
}

TEST_F(RdmaTest, server_hello_invalid_sq_rq_size) {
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
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);

    SocketUniquePtr s;
    ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &s));
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());

    butil::fd_guard acc_fd;
    ASSERT_NO_FATAL_FAILURE(AcceptV2Peer(sockfd, &acc_fd));
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    ASSERT_TRUE(ReadAll(acc_fd, data, sizeof(data)));

    rdma::v2_wire::HelloMessage msg{};
    msg.msg_len = rdma::HELLO_V2_MSG_LEN_MIN;
    msg.hello_ver = 1;
    msg.impl_ver = 1;
    msg.sq_size = 0;
    msg.rq_size = 0;
    msg.block_size = 8192;
    msg.qp_num = 0;
    msg.gid = rdma::GetRdmaGid();
    memcpy(data, "RDMA", 4);
    msg.Serialize(data + 4);
    ASSERT_EQ(rdma::HELLO_V2_MSG_LEN_MIN, write(acc_fd, data, rdma::HELLO_V2_MSG_LEN_MIN));

    ASSERT_HANDSHAKE_PHASE(handshake::FALLBACK_TCP, s.get());
    ASSERT_EQ(4, read(acc_fd, data, 4));
    uint32_t* tmp = (uint32_t*)data;
    ASSERT_EQ(0, butil::NetToHost32(*tmp));
    bthread_id_join(cntl.call_id());

    ASSERT_EQ(ERPCTIMEDOUT, cntl.ErrorCode());
}

TEST_F(RdmaTest, server_miss_after_ack) {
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
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);

    SocketUniquePtr s;
    ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &s));
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());

    butil::fd_guard acc_fd;
    ASSERT_NO_FATAL_FAILURE(AcceptV2Peer(sockfd, &acc_fd));
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    ASSERT_TRUE(ReadAll(acc_fd, data, sizeof(data)));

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
    ASSERT_EQ(rdma::HELLO_V2_MSG_LEN_MIN, write(acc_fd, data, rdma::HELLO_V2_MSG_LEN_MIN));

    ASSERT_HANDSHAKE_PHASE(handshake::ESTABLISHED, s.get());
    ASSERT_EQ(4, read(acc_fd, data, 4));
    uint32_t* tmp = (uint32_t*)data;
    ASSERT_EQ(1, butil::NetToHost32(*tmp));
    bthread_id_join(cntl.call_id());

    ASSERT_EQ(ERPCTIMEDOUT, cntl.ErrorCode());
}

TEST_F(RdmaTest, server_close_after_ack) {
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
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);

    SocketUniquePtr s;
    ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &s));
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());

    butil::fd_guard acc_fd;
    ASSERT_NO_FATAL_FAILURE(AcceptV2Peer(sockfd, &acc_fd));
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    ASSERT_TRUE(ReadAll(acc_fd, data, sizeof(data)));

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
    ASSERT_EQ(rdma::HELLO_V2_MSG_LEN_MIN, write(acc_fd, data, rdma::HELLO_V2_MSG_LEN_MIN));

    ASSERT_HANDSHAKE_PHASE(handshake::ESTABLISHED, s.get());
    ASSERT_EQ(4, read(acc_fd, data, 4));
    uint32_t* tmp = (uint32_t*)data;
    ASSERT_EQ(1, butil::NetToHost32(*tmp));
    acc_fd.reset(-1);
    bthread_id_join(cntl.call_id());

    ASSERT_EQ(EEOF, cntl.ErrorCode());
}

TEST_F(RdmaTest, server_send_data_on_tcp_after_ack) {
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
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);

    SocketUniquePtr s;
    ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &s));
    ASSERT_HANDSHAKE_PHASE(handshake::HELLO_WAIT, s.get());

    butil::fd_guard acc_fd;
    ASSERT_NO_FATAL_FAILURE(AcceptV2Peer(sockfd, &acc_fd));
    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    ASSERT_TRUE(ReadAll(acc_fd, data, sizeof(data)));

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
    ASSERT_EQ(rdma::HELLO_V2_MSG_LEN_MIN, write(acc_fd, data, rdma::HELLO_V2_MSG_LEN_MIN));

    ASSERT_HANDSHAKE_PHASE(handshake::ESTABLISHED, s.get());
    ASSERT_EQ(rdma::HELLO_V2_MSG_LEN_MIN, write(acc_fd, data, rdma::HELLO_V2_MSG_LEN_MIN));
    bthread_id_join(cntl.call_id());

    ASSERT_EQ(EPROTO, cntl.ErrorCode());
}

TEST_F(RdmaTest, v2_client_hello_bytes_baseline) {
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
    ::test::EchoService::Stub(&channel).Echo(&cntl, &req, &res, done);

    SocketUniquePtr s;
    ASSERT_EQ(0, Socket::Address(cntl._single_server_id, &s));

    butil::fd_guard acc_fd;
    ASSERT_NO_FATAL_FAILURE(AcceptV2Peer(sockfd, &acc_fd));

    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    ASSERT_TRUE(ReadAll(acc_fd, data, sizeof(data)));

    // [0..4) magic
    ASSERT_EQ(0, memcmp(data, "RDMA", 4));
    // [4..6) `msg_len`, big-endian uint16 == 40
    ASSERT_EQ(rdma::HELLO_V2_MSG_LEN_MIN,
              (size_t)(((uint16_t)data[4] << 8) | (uint16_t)data[5]));
    // [6..8) `hello_ver`, big-endian uint16 == rdma::HELLO_V2_VERSION
    ASSERT_EQ(rdma::HELLO_V2_VERSION,
              (uint16_t)(((uint16_t)data[6] << 8) | (uint16_t)data[7]));
    // [8..10) `impl_ver`, big-endian uint16 == rdma::IMPL_V2_VERSION
    ASSERT_EQ(rdma::IMPL_V2_VERSION,
              (uint16_t)(((uint16_t)data[8] << 8) | (uint16_t)data[9]));

    rdma::v2_wire::HelloMessage msg{};
    msg.Deserialize(data + 4);
    ASSERT_EQ(rdma::HELLO_V2_MSG_LEN_MIN, msg.msg_len);
    ASSERT_EQ(rdma::HELLO_V2_VERSION, msg.hello_ver);
    ASSERT_EQ(rdma::IMPL_V2_VERSION,  msg.impl_ver);

    bthread_id_join(cntl.call_id());
}

TEST_F(RdmaTest, v2_server_hello_bytes_baseline) {
    StartServer();

    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());

    // Send a well-formed v2 hello so the server enters S_ACK_WAIT.
    rdma::v2_wire::HelloMessage msg{};
    msg.msg_len = rdma::HELLO_V2_MSG_LEN_MIN;
    msg.hello_ver = rdma::HELLO_V2_VERSION;
    msg.impl_ver = rdma::IMPL_V2_VERSION;
    msg.sq_size = 16;
    msg.rq_size = 16;
    msg.block_size = 8192;
    msg.qp_num = 0;
    msg.gid = rdma::GetRdmaGid();

    uint8_t data[rdma::HELLO_V2_MSG_LEN_MIN];
    memcpy(data, "RDMA", 4);
    msg.Serialize(data + 4);
    ASSERT_EQ(rdma::HELLO_V2_MSG_LEN_MIN, write(sockfd, data, rdma::HELLO_V2_MSG_LEN_MIN));
    ASSERT_HANDSHAKE_PHASE(handshake::ACK_WAIT, s.get());

    // Read server's reply hello and assert its byte-level layout.
    uint8_t reply[rdma::HELLO_V2_MSG_LEN_MIN];
    ASSERT_EQ(rdma::HELLO_V2_MSG_LEN_MIN, read(sockfd, reply, rdma::HELLO_V2_MSG_LEN_MIN));

    ASSERT_EQ(0, memcmp(reply, "RDMA", 4));
    ASSERT_EQ(rdma::HELLO_V2_MSG_LEN_MIN,
              (size_t)(((uint16_t)reply[4] << 8) | (uint16_t)reply[5]));
    ASSERT_EQ(rdma::HELLO_V2_VERSION,
              (uint16_t)(((uint16_t)reply[6] << 8) | (uint16_t)reply[7]));
    ASSERT_EQ(rdma::IMPL_V2_VERSION,
              (uint16_t)(((uint16_t)reply[8] << 8) | (uint16_t)reply[9]));

    rdma::v2_wire::HelloMessage reply_msg{};
    reply_msg.Deserialize(reply + 4);
    ASSERT_EQ(rdma::HELLO_V2_MSG_LEN_MIN, reply_msg.msg_len);
    ASSERT_EQ(rdma::HELLO_V2_VERSION, reply_msg.hello_ver);
    ASSERT_EQ(rdma::IMPL_V2_VERSION,  reply_msg.impl_ver);

    // Drive the server into FALLBACK_TCP via ACK `flags`=0 so the test ends
    // cleanly without requiring real RDMA hardware.
    uint32_t flags = butil::HostToNet32(0);
    ASSERT_EQ(sizeof(flags), write(sockfd, &flags, sizeof(flags)));
    ASSERT_HANDSHAKE_PHASE(handshake::FALLBACK_TCP, s.get());

    sockfd.reset(-1);
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    StopServer();
}

TEST_F(RdmaTest, v2_server_rejects_oversized_msg_len) {
    StartServer();

    butil::fd_guard sockfd;
    ASSERT_NO_FATAL_FAILURE(ConnectToServer(&sockfd));
    SocketUniquePtr s = WaitForServerSocket();
    ASSERT_TRUE(s != nullptr);
    ASSERT_HANDSHAKE_PHASE(handshake::UNINITIALIZED, s.get());

    // Build a v2 hello with `msg_len` = 4097 (HELLO_V2_MSG_LEN_MAX + 1).
    // We only send the 40B base. The server must reject before reading
    // (and definitely before attempting to drain) any "tail".
    rdma::v2_wire::HelloMessage msg{};
    msg.msg_len = 4097;
    msg.hello_ver = rdma::HELLO_V2_VERSION;
    msg.impl_ver = rdma::IMPL_V2_VERSION;
    msg.sq_size = 16;
    msg.rq_size = 16;
    msg.block_size = 8192;
    msg.qp_num = 0;
    msg.gid = rdma::GetRdmaGid();

    uint8_t buf[rdma::HELLO_V2_MSG_LEN_MIN];
    memcpy(buf, "RDMA", 4);
    msg.Serialize(buf + 4);
    ASSERT_EQ(rdma::HELLO_V2_MSG_LEN_MIN, write(sockfd, buf, rdma::HELLO_V2_MSG_LEN_MIN));
    s.reset();
    ASSERT_TRUE(WaitForServerSocketGone());

    sockfd.reset(-1);

    StopServer();
}

#endif  // BRPC_WITH_RDMA

int main(int argc, char* argv[]) {
    return brpc::rdma_test::RunRdmaTests(argc, argv);
}
