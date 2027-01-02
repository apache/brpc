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

// Date: 2015/10/22 16:28:44

#include <errno.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include "bthread/unstable.h"
#include "butil/fd_guard.h"
#include "butil/files/scoped_file.h"
#include "butil/raw_pack.h"
#include "butil/string_printf.h"
#include "brpc/protocol.h"
#include "brpc/server.h"

#include "brpc/controller.h"
#include "brpc/channel.h"
#include "brpc/callback.h"
#include "brpc/details/controller_private_accessor.h"
#include "brpc/details/method_status.h"
#include "brpc/socket.h"
#include "brpc/stream_impl.h"
#include "brpc/policy/baidu_rpc_meta.pb.h"
#include "brpc/policy/baidu_rpc_protocol.h"
#include "brpc/policy/streaming_rpc_protocol.h"
#include "echo.pb.h"

namespace brpc {
namespace policy {
void SendRpcResponse(int64_t correlation_id, Controller* cntl,
                     RpcPBMessages* messages, const Server* server,
                     MethodStatus* method_status, int64_t received_us,
                     std::shared_ptr<Span> span);
}  // namespace policy
}  // namespace brpc

class AfterAcceptStream {
public:
    virtual void action(brpc::StreamId) = 0;
};

class MyServiceWithStream : public test::EchoService {
public:
    MyServiceWithStream(const brpc::StreamOptions& options) 
        : _options(options)
        , _after_accept_stream(nullptr)
    {}
    MyServiceWithStream(const brpc::StreamOptions& options,
                        AfterAcceptStream* after_accept_stream) 
        : _options(options)
        , _after_accept_stream(after_accept_stream)
    {}
    MyServiceWithStream()
        : _options()
        , _after_accept_stream(nullptr)
    {}

    void Echo(::google::protobuf::RpcController* controller,
                       const ::test::EchoRequest* request,
                       ::test::EchoResponse* response,
                       ::google::protobuf::Closure* done) {
        brpc::ClosureGuard done_guard(done);
        response->set_message(request->message());
        brpc::Controller* cntl = (brpc::Controller*)controller;
        brpc::StreamId response_stream;
        ASSERT_EQ(0, StreamAccept(&response_stream, *cntl, &_options));
        LOG(INFO) << "Created response_stream=" << response_stream;
        if (_after_accept_stream) {
            _after_accept_stream->action(response_stream);
        }
    }
private:
    brpc::StreamOptions _options;
    AfterAcceptStream* _after_accept_stream;
};

class StreamingRpcTest : public testing::Test {
protected:
    void SetUp() { request.set_message("hello world"); }
    void TearDown() {}

    test::EchoRequest request;
    test::EchoResponse response;
};

class StreamingRpcAuthenticator : public brpc::Authenticator {
public:
    int GenerateCredential(std::string* auth_str) const override {
        *auth_str = "credential";
        return 0;
    }

    int VerifyCredential(const std::string& auth_str,
                         const butil::EndPoint&,
                         brpc::AuthContext*) const override {
        return auth_str == "credential" ? 0 : brpc::ERPCAUTH;
    }
};

class AuthenticatedStreamHandler : public brpc::StreamInputHandler {
public:
    int on_received_messages(brpc::StreamId,
                             butil::IOBuf* const messages[],
                             size_t size) override {
        for (size_t i = 0; i < size; ++i) {
            if (messages[i]->to_string() == "authenticated stream frame") {
                _received.store(true, std::memory_order_release);
            }
        }
        return 0;
    }

    void on_idle_timeout(brpc::StreamId) override {}
    void on_closed(brpc::StreamId) override {}
    void on_failed(brpc::StreamId, int, const std::string&) override {}

    bool received() const {
        return _received.load(std::memory_order_acquire);
    }

private:
    std::atomic<bool> _received{false};
};

TEST_F(StreamingRpcTest, reject_stream_frame_from_unauthenticated_socket) {
    StreamingRpcAuthenticator auth;
    brpc::Server server;
    brpc::ServerOptions server_options;
    server_options.auth = &auth;
    ASSERT_EQ(0, server.Start(0, &server_options));

    brpc::SocketId socket_id;
    brpc::SocketOptions socket_options;
    ASSERT_EQ(0, brpc::Socket::Create(socket_options, &socket_id));
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(socket_id, &socket));

    brpc::StreamFrameMeta frame_meta;
    frame_meta.set_stream_id(brpc::INVALID_STREAM_ID);
    frame_meta.set_frame_type(brpc::FRAME_TYPE_CLOSE);
    butil::IOBuf frame;
    brpc::policy::PackStreamMessage(&frame, frame_meta, nullptr);
    const size_t frame_size = frame.size();

    brpc::ParseResult result = brpc::policy::ParseStreamingMessage(
        &frame, socket.get(), false, &server);
    ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, result.error());
    ASSERT_EQ(frame_size, frame.size());
}

TEST_F(StreamingRpcTest, authenticate_before_exchanging_stream_frames) {
    StreamingRpcAuthenticator auth;
    AuthenticatedStreamHandler handler;
    brpc::StreamOptions server_stream_options;
    server_stream_options.handler = &handler;

    brpc::Server server;
    MyServiceWithStream service(server_stream_options);
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions server_options;
    server_options.auth = &auth;
    ASSERT_EQ(0, server.Start(0, &server_options));

    // A client without credentials is rejected before the service accepts its
    // stream, and the server-side stream handler does not observe any frame.
    brpc::Channel unauthenticated_channel;
    brpc::ChannelOptions unauthenticated_options;
    unauthenticated_options.max_retry = 0;
    ASSERT_EQ(0, unauthenticated_channel.Init(
        server.listen_address(), &unauthenticated_options));
    brpc::Controller unauthenticated_cntl;
    brpc::StreamId unauthenticated_stream;
    ASSERT_EQ(0, StreamCreate(
        &unauthenticated_stream, unauthenticated_cntl, nullptr));
    brpc::ScopedStream unauthenticated_stream_guard(unauthenticated_stream);
    test::EchoResponse unauthenticated_response;
    test::EchoService_Stub unauthenticated_stub(&unauthenticated_channel);
    unauthenticated_stub.Echo(&unauthenticated_cntl, &request,
                              &unauthenticated_response, nullptr);
    ASSERT_TRUE(unauthenticated_cntl.Failed());
    ASSERT_EQ(brpc::ERPCAUTH, unauthenticated_cntl.ErrorCode());
    ASSERT_FALSE(handler.received());

    // A normal client authenticates in the RPC service path before either
    // endpoint exchanges stream frames.
    brpc::ChannelOptions channel_options;
    channel_options.auth = &auth;
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init(server.listen_address(), &channel_options));
    brpc::Controller cntl;
    brpc::StreamId request_stream;
    ASSERT_EQ(0, StreamCreate(&request_stream, cntl, nullptr));
    brpc::ScopedStream stream_guard(request_stream);
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    butil::IOBuf message;
    message.append("authenticated stream frame");
    ASSERT_EQ(0, brpc::StreamWrite(request_stream, message));
    const int64_t deadline = butil::gettimeofday_us() + 3000000L;
    while (!handler.received() && butil::gettimeofday_us() < deadline) {
        usleep(1000);
    }
    ASSERT_TRUE(handler.received());
}

struct BatchStreamFeedbackRaceState {
    brpc::StreamId server_first_stream_id{brpc::INVALID_STREAM_ID};
    brpc::StreamId server_extra_stream_id{brpc::INVALID_STREAM_ID};
    brpc::StreamId client_extra_stream_id{brpc::INVALID_STREAM_ID};

    std::atomic<int> server_first_write_rc{-1};
    std::atomic<int> server_second_write_rc{-1};
    std::atomic<bool> client_got_first_msg{false};
    std::atomic<bool> client_got_second_msg{false};
    std::atomic<bool> server_write_done{false};
    std::atomic<bool> rpc_done{false};
    std::atomic<int> client_closed_count{0};

    bthread_t server_send_tid{0};
    std::atomic<bool> server_send_started{false};
};

class BatchStreamClientHandler : public brpc::StreamInputHandler {
public:
    explicit BatchStreamClientHandler(BatchStreamFeedbackRaceState* state)
        : _state(state) {}

    int on_received_messages(brpc::StreamId id,
                             butil::IOBuf* const messages[],
                             size_t size) override {
        if (id != _state->client_extra_stream_id) {
            // This test only cares about extra stream in batch creation.
            return 0;
        }
        for (size_t i = 0; i < size; ++i) {
            const size_t len = messages[i]->length();
            messages[i]->clear();
            // First payload: 64 bytes. Second payload: 1 byte.
            if (len == 64) {
                _state->client_got_first_msg.store(true, std::memory_order_release);
            } else if (len == 1) {
                _state->client_got_second_msg.store(true, std::memory_order_release);
            }
        }
        return 0;
    }

    void on_idle_timeout(brpc::StreamId /*id*/) override {}

    void on_closed(brpc::StreamId /*id*/) override {
        _state->client_closed_count.fetch_add(1, std::memory_order_release);
    }

    void on_failed(brpc::StreamId /*id*/, int /*error_code*/, const std::string& /*error_text*/) override {}

private:
    BatchStreamFeedbackRaceState* _state;
};

static void* SendTwoMessagesOnServerExtraStream(void* arg) {
    auto* state = static_cast<BatchStreamFeedbackRaceState*>(arg);
    const brpc::StreamId sid = state->server_extra_stream_id;

    // Wait until server-side stream is connected.
    const int64_t connect_deadline_us = butil::gettimeofday_us() + 2 * 1000 * 1000L;
    bool connected = false;
    while (butil::gettimeofday_us() < connect_deadline_us) {
        brpc::StreamUniquePtr ptr;
        if (brpc::Stream::Address(sid, &ptr) == 0) {
            brpc::Stream* s = ptr.get();
            // SetConnected() publishes _connected only after _host_socket and
            // the remote settings are ready. Check the acquire flag first
            // before reading the non-atomic host pointer.
            if (s->_connected.load(butil::memory_order_acquire) &&
                s->_host_socket != nullptr) {
                connected = true;
                break;
            }
        }
        usleep(1000);
    }

    if (!connected) {
        state->server_first_write_rc.store(ETIMEDOUT, std::memory_order_relaxed);
        state->server_second_write_rc.store(ETIMEDOUT, std::memory_order_relaxed);
        state->server_write_done.store(true, std::memory_order_release);
        return nullptr;
    }

    // 1) Send a payload exactly equal to max_buf_size(64).
    {
        std::string payload(64, 'a');
        butil::IOBuf out;
        out.append(payload);
        state->server_first_write_rc.store(brpc::StreamWrite(sid, out), std::memory_order_relaxed);
    }

    // 2) Then send another byte. This write should become writable only after
    // client sends FEEDBACK with consumed_size >= 64.
    const int64_t write_deadline_us = butil::gettimeofday_us() + 2 * 1000 * 1000L;
    int rc = -1;
    while (butil::gettimeofday_us() < write_deadline_us) {
        butil::IOBuf out;
        out.append("b", 1);
        rc = brpc::StreamWrite(sid, out);
        if (rc == 0) {
            break;
        }
        if (rc != EAGAIN) {
            break;
        }
        const timespec duetime = butil::milliseconds_from_now(100);
        (void)brpc::StreamWait(sid, &duetime);
    }
    state->server_second_write_rc.store(rc, std::memory_order_relaxed);
    state->server_write_done.store(true, std::memory_order_release);
    return nullptr;
}

class MyServiceWithBatchStream : public test::EchoService {
public:
    MyServiceWithBatchStream(const brpc::StreamOptions& options,
                             BatchStreamFeedbackRaceState* state)
        : _options(options), _state(state) {}

    void Echo(::google::protobuf::RpcController* controller,
              const ::test::EchoRequest* request,
              ::test::EchoResponse* response,
              ::google::protobuf::Closure* done) override {
        brpc::ClosureGuard done_guard(done);
        response->set_message(request->message());
        brpc::Controller* cntl = static_cast<brpc::Controller*>(controller);

        brpc::StreamIds response_streams;
        ASSERT_EQ(0, brpc::StreamAccept(response_streams, *cntl, &_options));
        ASSERT_EQ(2u, response_streams.size());
        _state->server_first_stream_id = response_streams[0];
        _state->server_extra_stream_id = response_streams[1];

        bthread_t tid;
        ASSERT_EQ(0, bthread_start_background(
                         &tid, &BTHREAD_ATTR_NORMAL,
                         SendTwoMessagesOnServerExtraStream, _state));
        _state->server_send_tid = tid;
        _state->server_send_started.store(true, std::memory_order_release);
    }

private:
    brpc::StreamOptions _options;
    BatchStreamFeedbackRaceState* _state;
};

static void SetAtomicTrue(std::atomic<bool>* f) {
    f->store(true, std::memory_order_release);
}

template <typename Pred>
static bool WaitForTrue(Pred pred, int timeout_ms) {
    const int64_t deadline_us = butil::gettimeofday_us() + (int64_t)timeout_ms * 1000L;
    while (!pred() && butil::gettimeofday_us() < deadline_us) {
        usleep(1000);
    }
    return pred();
}

static bool WaitForTrue(const std::atomic<bool>& f, int timeout_ms) {
    return WaitForTrue([&f]() { return f.load(std::memory_order_acquire); }, timeout_ms);
}

static void WriteAll(int fd, const butil::IOBuf& buf) {
    const std::string data = buf.to_string();
    size_t written = 0;
    while (written < data.size()) {
        ssize_t r = write(fd, data.data() + written, data.size() - written);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            return;
        }
        written += r;
    }
}

static void SendStreamFrame(int fd, int64_t stream_id, brpc::FrameType type,
                            const butil::IOBuf* payload = nullptr) {
    brpc::StreamFrameMeta fm;
    fm.set_stream_id(stream_id);
    fm.set_frame_type(type);
    fm.set_has_continuation(false);
    butil::IOBuf frame;
    brpc::policy::PackStreamMessage(&frame, fm, payload);
    WriteAll(fd, frame);
}

static butil::IOBuf PackRpcResponse(const brpc::policy::RpcMeta& meta,
                                    const butil::IOBuf& body) {
    std::string meta_str;
    CHECK(meta.SerializeToString(&meta_str));
    char header[12];
    memcpy(header, "PRPC", 4);
    butil::RawPacker(header + 4)
        .pack32(meta_str.size() + body.size())
        .pack32(meta_str.size());
    butil::IOBuf out;
    out.append(header, sizeof(header));
    out.append(meta_str);
    out.append(body);
    return out;
}

// A fake baidu_std peer which reads one request and calls
// `respond(conn_fd, request_meta)' to write arbitrary bytes back. The
// connection is kept open until Stop() so that the client observes the bytes
// written by the test instead of a socket error.
class FakeRpcPeer {
public:
    ~FakeRpcPeer() { Stop(); }

    bool Start() {
        _listen_fd = socket(AF_INET, SOCK_STREAM, 0);
        if (_listen_fd < 0) {
            return false;
        }
        const int on = 1;
        setsockopt(_listen_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
        sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(_listen_fd, reinterpret_cast<sockaddr*>(&addr),
                 sizeof(addr)) != 0 ||
            listen(_listen_fd, 1) != 0) {
            return false;
        }
        socklen_t addr_size = sizeof(addr);
        if (getsockname(_listen_fd, reinterpret_cast<sockaddr*>(&addr),
                        &addr_size) != 0) {
            return false;
        }
        _address = butil::string_printf("127.0.0.1:%d", ntohs(addr.sin_port));
        return true;
    }

    const std::string& address() const { return _address; }

    void Serve(
        std::function<void(int, const brpc::policy::RpcMeta&)> respond) {
        _thread = std::thread([this, respond]() {
            while (!_stop.load(std::memory_order_acquire)) {
                pollfd pfd = {_listen_fd, POLLIN, 0};
                if (poll(&pfd, 1, 100) <= 0) {
                    continue;
                }
                int conn_fd = accept(_listen_fd, nullptr, nullptr);
                if (conn_fd < 0) {
                    return;
                }
                butil::fd_guard conn_guard(conn_fd);
                char header[12];
                size_t n = 0;
                while (n < sizeof(header)) {
                    ssize_t r = read(conn_fd, header + n, sizeof(header) - n);
                    if (r < 0 && errno == EINTR) {
                        continue;
                    }
                    if (r <= 0) {
                        return;
                    }
                    n += r;
                }
                uint32_t body_size = 0;
                uint32_t meta_size = 0;
                butil::RawUnpacker(header + 4)
                    .unpack32(body_size).unpack32(meta_size);
                if (meta_size > body_size) {
                    return;
                }
                std::string body(body_size, '\0');
                n = 0;
                while (n < body.size()) {
                    ssize_t r = read(conn_fd, &body[n], body.size() - n);
                    if (r < 0 && errno == EINTR) {
                        continue;
                    }
                    if (r <= 0) {
                        return;
                    }
                    n += r;
                }
                brpc::policy::RpcMeta meta;
                butil::IOBuf meta_buf;
                meta_buf.append(body.data(), meta_size);
                if (!brpc::ParsePbFromIOBuf(&meta, meta_buf)) {
                    return;
                }
                respond(conn_fd, meta);
                while (!_stop.load(std::memory_order_acquire)) {
                    usleep(1000);
                }
                return;
            }
        });
    }

    void Stop() {
        _stop.store(true, std::memory_order_release);
        if (_thread.joinable()) {
            _thread.join();
        }
        if (_listen_fd >= 0) {
            close(_listen_fd);
            _listen_fd = -1;
        }
    }

private:
    int _listen_fd = -1;
    std::string _address;
    std::atomic<bool> _stop{false};
    std::thread _thread;
};

class ReassemblyLimitHandler : public brpc::StreamInputHandler {
public:
    int on_received_messages(brpc::StreamId,
                             butil::IOBuf* const messages[],
                             size_t size) override {
        for (size_t i = 0; i < size; ++i) {
            received_bytes.fetch_add(messages[i]->length(),
                                     std::memory_order_relaxed);
        }
        received_messages.fetch_add(size, std::memory_order_release);
        return 0;
    }

    void on_idle_timeout(brpc::StreamId) override {}
    void on_closed(brpc::StreamId) override {}
    void on_failed(brpc::StreamId, int error_code,
                   const std::string&) override {
        failure_code.store(error_code, std::memory_order_release);
    }

    std::atomic<size_t> received_bytes{0};
    std::atomic<size_t> received_messages{0};
    std::atomic<int> failure_code{0};
};

class StreamFailureRecorder : public brpc::StreamInputHandler {
public:
    int on_received_messages(brpc::StreamId,
                             butil::IOBuf* const[],
                             size_t size) override {
        received_messages.fetch_add(size, std::memory_order_release);
        return 0;
    }

    void on_idle_timeout(brpc::StreamId) override {}
    void on_closed(brpc::StreamId) override {
        closed_count.fetch_add(1, std::memory_order_release);
        closed.store(true, std::memory_order_release);
    }
    void on_failed(brpc::StreamId, int error_code,
                   const std::string&) override {
        failure_code.store(error_code, std::memory_order_release);
    }

    std::atomic<int> failure_code{0};
    std::atomic<bool> closed{false};
    std::atomic<int> closed_count{0};
    std::atomic<size_t> received_messages{0};
};

TEST_F(StreamingRpcTest, reject_malformed_feedback_frames) {
    brpc::Server server;
    MyServiceWithStream service;
    ASSERT_EQ(0, server.AddService(
        &service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));

    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init(server.listen_address(), nullptr));
    test::EchoService_Stub stub(&channel);

    auto check_feedback = [&](int max_buf_size, bool add_payload,
                              StreamFailureRecorder* handler) {
        brpc::Controller cntl;
        brpc::StreamOptions options;
        options.handler = handler;
        options.min_buf_size = max_buf_size;
        options.max_buf_size = max_buf_size;
        brpc::StreamId request_stream;
        ASSERT_EQ(0, brpc::StreamCreate(&request_stream, cntl, &options));
        brpc::ScopedStream stream_guard(request_stream);
        test::EchoResponse rpc_response;
        stub.Echo(&cntl, &request, &rpc_response, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

        brpc::StreamUniquePtr stream;
        ASSERT_EQ(0, brpc::Stream::Address(request_stream, &stream));
        ASSERT_TRUE(stream->_connected.load(butil::memory_order_acquire));
        ASSERT_NE(nullptr, stream->_host_socket);

        brpc::StreamFrameMeta feedback;
        feedback.set_stream_id(request_stream);
        feedback.set_frame_type(brpc::FRAME_TYPE_FEEDBACK);
        feedback.mutable_feedback()->set_consumed_size(1);
        butil::IOBuf payload;
        if (add_payload) {
            payload.append("unexpected payload");
        }
        ASSERT_EQ(-1, stream->OnReceived(
            feedback, &payload, stream->_host_socket));
        ASSERT_TRUE(WaitForTrue([handler]() {
            return handler->failure_code.load(std::memory_order_acquire) != 0;
        }, 2000));
        ASSERT_EQ(EPROTO,
                  handler->failure_code.load(std::memory_order_relaxed));
    };

    StreamFailureRecorder payload_handler;
    check_feedback(1024, true, &payload_handler);

    StreamFailureRecorder disabled_handler;
    check_feedback(0, false, &disabled_handler);

    std::string old_socket_limit;
    ASSERT_TRUE(GFLAGS_NAMESPACE::GetCommandLineOption(
        "socket_max_streams_unconsumed_bytes", &old_socket_limit));
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "socket_max_streams_unconsumed_bytes", "1").empty());
    BRPC_SCOPE_EXIT {
        GFLAGS_NAMESPACE::SetCommandLineOption(
            "socket_max_streams_unconsumed_bytes",
            old_socket_limit.c_str());
    };

    StreamFailureRecorder valid_handler;
    brpc::Controller cntl;
    brpc::StreamOptions options;
    options.handler = &valid_handler;
    options.min_buf_size = 0;
    options.max_buf_size = 1;
    brpc::StreamId request_stream;
    ASSERT_EQ(0, brpc::StreamCreate(&request_stream, cntl, &options));
    brpc::ScopedStream stream_guard(request_stream);
    test::EchoResponse rpc_response;
    stub.Echo(&cntl, &request, &rpc_response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    brpc::StreamUniquePtr stream;
    ASSERT_EQ(0, brpc::Stream::Address(request_stream, &stream));
    ASSERT_TRUE(stream->_connected.load(butil::memory_order_acquire));
    ASSERT_NE(nullptr, stream->_host_socket);
    brpc::SocketUniquePtr host_socket;
    stream->_host_socket->ReAddress(&host_socket);
    const int64_t old_unconsumed =
        host_socket->_total_streams_unconsumed_size.exchange(
            2, butil::memory_order_relaxed);
    BRPC_SCOPE_EXIT {
        host_socket->_total_streams_unconsumed_size.store(
            old_unconsumed, butil::memory_order_relaxed);
    };

    // Account for one produced byte so feedback(1) is within the sent range.
    stream->_produced = 1;
    brpc::StreamFrameMeta feedback;
    feedback.set_stream_id(request_stream);
    feedback.set_frame_type(brpc::FRAME_TYPE_FEEDBACK);
    feedback.mutable_feedback()->set_consumed_size(1);
    butil::IOBuf payload;
    ASSERT_EQ(0, stream->OnReceived(
        feedback, &payload, host_socket.get()));
    ASSERT_EQ(1u, stream->_cur_buf_size);
    ASSERT_EQ(0, valid_handler.failure_code.load(
                     std::memory_order_acquire));
    stream.reset();
    ASSERT_EQ(0, brpc::StreamClose(request_stream));
    ASSERT_EQ(request_stream, stream_guard.release());
    ASSERT_TRUE(WaitForTrue(valid_handler.closed, 2000));
}

TEST_F(StreamingRpcTest, reject_malformed_rpc_response) {
#if !BRPC_WITH_GLOG
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "crash_on_fatal_log", "true").empty());
#endif
    auto check_malformed_response = [&](const butil::IOBuf& payload) {
        StreamFailureRecorder handler;
        brpc::StreamOptions options;
        options.handler = &handler;

        brpc::Controller cntl;
        brpc::StreamId request_stream;
        ASSERT_EQ(0, brpc::StreamCreate(&request_stream, cntl, &options));
        // The close is asynchronous: wait for the consumer queue to stop
        // before `handler' is destroyed, including on early return from a
        // failed assertion.
        BRPC_SCOPE_EXIT {
            brpc::StreamClose(request_stream);
            EXPECT_TRUE(WaitForTrue(handler.closed, 2000));
        };

        brpc::StreamUniquePtr stream;
        ASSERT_EQ(0, brpc::Stream::Address(request_stream, &stream));

        int fds[2];
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        butil::fd_guard response_fd(fds[0]);
        butil::fd_guard peer_fd(fds[1]);
        brpc::SocketOptions socket_options;
        socket_options.fd = response_fd;
        brpc::SocketId socket_id;
        ASSERT_EQ(0, brpc::Socket::Create(socket_options, &socket_id));
        response_fd.release();
        // Release the additional reference added by Socket::Create() so that
        // the socket and its fd are recycled in every exit path.
        BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(socket_id); };
        brpc::SocketUniquePtr host_socket;
        ASSERT_EQ(0, brpc::Socket::Address(socket_id, &host_socket));

        // The first DATA frame of the first client stream carries the RPC
        // response, which is parsed by Stream::HandleRpcResponse().
        brpc::StreamFrameMeta fm;
        fm.set_stream_id(request_stream);
        fm.set_frame_type(brpc::FRAME_TYPE_DATA);
        fm.set_has_continuation(false);
        butil::IOBuf buf(payload);
        ASSERT_EQ(0, stream->OnReceived(fm, &buf, host_socket.get()));

        ASSERT_TRUE(WaitForTrue([&handler]() {
            return handler.failure_code.load(std::memory_order_acquire) != 0;
        }, 2000));
        ASSERT_EQ(EPROTO,
                  handler.failure_code.load(std::memory_order_relaxed));
        ASSERT_TRUE(WaitForTrue(handler.closed, 2000));
    };

    butil::IOBuf non_rpc;
    non_rpc.append("malformed rpc response");
    check_malformed_response(non_rpc);

    // An oversized body_size must not dereference a NULL socket in the parser.
    const uint32_t oversized_body = htonl(0xFFFFFFFFu);
    const uint32_t meta_size = 0;
    butil::IOBuf oversized_rpc;
    oversized_rpc.append("PRPC", 4);
    oversized_rpc.append(&oversized_body, sizeof(oversized_body));
    oversized_rpc.append(&meta_size, sizeof(meta_size));
    check_malformed_response(oversized_rpc);

    // A valid PRPC envelope with malformed RpcMeta bytes must be rejected.
    const char malformed_meta[] = {'\x0a', '\x05', 'a'};
    const uint32_t malformed_meta_size = htonl(sizeof(malformed_meta));
    butil::IOBuf malformed_meta_rpc;
    malformed_meta_rpc.append("PRPC", 4);
    malformed_meta_rpc.append(&malformed_meta_size, sizeof(malformed_meta_size));
    malformed_meta_rpc.append(&malformed_meta_size, sizeof(malformed_meta_size));
    malformed_meta_rpc.append(malformed_meta, sizeof(malformed_meta));
    check_malformed_response(malformed_meta_rpc);

    // A valid PRPC envelope received by a stream without a bound RPC must be
    // rejected instead of being handed to ProcessRpcResponse().
    const uint32_t zero = 0;
    butil::IOBuf unbound_meta_rpc;
    unbound_meta_rpc.append("PRPC", 4);
    unbound_meta_rpc.append(&zero, sizeof(zero));
    unbound_meta_rpc.append(&zero, sizeof(zero));
    check_malformed_response(unbound_meta_rpc);
}

TEST_F(StreamingRpcTest, bind_request_streams_to_sending_socket) {
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    butil::fd_guard local_fd(fds[0]);
    butil::fd_guard peer_fd(fds[1]);
    brpc::SocketOptions socket_options;
    socket_options.fd = local_fd;
    brpc::SocketId sending_id;
    ASSERT_EQ(0, brpc::Socket::Create(socket_options, &sending_id));
    local_fd.release();
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(sending_id); };

    int foreign_fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, foreign_fds));
    butil::fd_guard foreign_local_fd(foreign_fds[0]);
    butil::fd_guard foreign_peer_fd(foreign_fds[1]);
    brpc::SocketOptions foreign_options;
    foreign_options.fd = foreign_local_fd;
    brpc::SocketId foreign_id;
    ASSERT_EQ(0, brpc::Socket::Create(foreign_options, &foreign_id));
    foreign_local_fd.release();
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(foreign_id); };

    brpc::SocketUniquePtr sending_sock;
    ASSERT_EQ(0, brpc::Socket::Address(sending_id, &sending_sock));
    brpc::SocketUniquePtr foreign_sock;
    ASSERT_EQ(0, brpc::Socket::Address(foreign_id, &foreign_sock));

    StreamFailureRecorder handler;
    brpc::StreamOptions stream_options;
    stream_options.handler = &handler;
    brpc::Controller cntl;
    const uint64_t call_id = cntl.call_id().value;
    brpc::StreamId request_stream;
    ASSERT_EQ(0, brpc::StreamCreate(&request_stream, cntl, &stream_options));
    BRPC_SCOPE_EXIT {
        brpc::StreamClose(request_stream);
        EXPECT_TRUE(WaitForTrue(handler.closed, 2000));
    };
    brpc::StreamUniquePtr stream;
    ASSERT_EQ(0, brpc::Stream::Address(request_stream, &stream));

    cntl._current_call.sending_sock.reset(sending_sock.release());
    butil::IOBuf req_buf;
    const google::protobuf::MethodDescriptor* method =
        test::EchoService::descriptor()->FindMethodByName("Echo");
    ASSERT_NE(nullptr, method);
    brpc::policy::PackRpcRequest(&req_buf, nullptr, call_id, method, &cntl,
                                 butil::IOBuf(), nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_NE(nullptr, stream->_host_socket);
    ASSERT_EQ(sending_id, stream->_host_socket->id());
    ASSERT_EQ(call_id, stream->_rpc_call_id.load(butil::memory_order_acquire));

    // A frame from another connection must be dropped instead of being taken
    // as the RPC response of this stream.
    brpc::StreamFrameMeta fm;
    fm.set_stream_id(request_stream);
    fm.set_frame_type(brpc::FRAME_TYPE_DATA);
    fm.set_has_continuation(false);
    butil::IOBuf payload;
    payload.append("data");
    ASSERT_EQ(-1, stream->OnReceived(fm, &payload, foreign_sock.get()));
    ASSERT_FALSE(stream->Failed());
}

TEST_F(StreamingRpcTest, fail_rpc_on_malformed_stream_response) {
#if !BRPC_WITH_GLOG
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "crash_on_fatal_log", "true").empty());
#endif
    auto check_malformed_response = [&](const butil::IOBuf& response_payload) {
        FakeRpcPeer peer;
        ASSERT_TRUE(peer.Start());
        peer.Serve([&](int conn_fd, const brpc::policy::RpcMeta& request_meta) {
            const int64_t stream_id =
                request_meta.stream_settings().stream_id();
            SendStreamFrame(conn_fd, stream_id, brpc::FRAME_TYPE_DATA,
                            &response_payload);
            // A DATA frame right after the malformed response must be
            // discarded instead of reaching the user handler.
            butil::IOBuf late_data;
            late_data.append("late data");
            SendStreamFrame(conn_fd, stream_id, brpc::FRAME_TYPE_DATA,
                            &late_data);
        });

        brpc::ChannelOptions channel_options;
        channel_options.max_retry = 0;
        brpc::Channel channel;
        ASSERT_EQ(0, channel.Init(peer.address().c_str(), &channel_options));

        StreamFailureRecorder handler;
        brpc::StreamOptions stream_options;
        stream_options.handler = &handler;
        brpc::Controller cntl;
        cntl.set_timeout_ms(5000);
        brpc::StreamIds request_streams;
        ASSERT_EQ(0, brpc::StreamCreate(request_streams, 2, cntl, &stream_options));
        BRPC_SCOPE_EXIT {
            for (auto id : request_streams) {
                brpc::StreamClose(id);
            }
            EXPECT_TRUE(WaitForTrue([&handler, &request_streams]() {
                return handler.closed_count.load(std::memory_order_acquire) ==
                       static_cast<int>(request_streams.size());
            }, 2000));
        };

        test::EchoService_Stub stub(&channel);
        stub.Echo(&cntl, &request, &response, nullptr);
        // The RPC must fail promptly with EPROTO instead of waiting for the
        // timeout, and all request streams of the batch must be closed.
        ASSERT_TRUE(cntl.Failed());
        ASSERT_EQ(EPROTO, cntl.ErrorCode()) << cntl.ErrorText();
        for (auto id : request_streams) {
            brpc::StreamUniquePtr stream;
            ASSERT_NE(0, brpc::Stream::Address(id, &stream));
        }
        ASSERT_TRUE(WaitForTrue([&handler, &request_streams]() {
            return handler.closed_count.load(std::memory_order_acquire) ==
                   static_cast<int>(request_streams.size());
        }, 2000));
        ASSERT_EQ(EPROTO, handler.failure_code.load(std::memory_order_relaxed));
        ASSERT_EQ(0u, handler.received_messages.load(std::memory_order_relaxed));
    };

    butil::IOBuf non_rpc;
    non_rpc.append("malformed rpc response");
    check_malformed_response(non_rpc);
    if (HasFatalFailure()) {
        return;
    }

    // A valid PRPC envelope carrying malformed RpcMeta bytes must fail the
    // RPC and the stream as well.
    const char malformed_meta[] = {'\x0a', '\x05', 'a'};
    const uint32_t meta_size = htonl(sizeof(malformed_meta));
    butil::IOBuf malformed_meta_response;
    malformed_meta_response.append("PRPC", 4);
    malformed_meta_response.append(&meta_size, sizeof(meta_size));
    malformed_meta_response.append(&meta_size, sizeof(meta_size));
    malformed_meta_response.append(malformed_meta, sizeof(malformed_meta));
    check_malformed_response(malformed_meta_response);
    if (HasFatalFailure()) {
        return;
    }

    // A valid PRPC envelope with an empty RpcMeta does not carry the bound
    // correlation_id and must fail the RPC as well.
    const uint32_t zero = 0;
    butil::IOBuf empty_meta_response;
    empty_meta_response.append("PRPC", 4);
    empty_meta_response.append(&zero, sizeof(zero));
    empty_meta_response.append(&zero, sizeof(zero));
    check_malformed_response(empty_meta_response);
}

TEST_F(StreamingRpcTest, reject_raw_rpc_response_for_streaming_rpc) {
#if !BRPC_WITH_GLOG
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "crash_on_fatal_log", "true").empty());
#endif
    FakeRpcPeer peer;
    ASSERT_TRUE(peer.Start());
    peer.Serve([](int conn_fd, const brpc::policy::RpcMeta& request_meta) {
        const int64_t client_stream_id =
            request_meta.stream_settings().stream_id();
        brpc::policy::RpcMeta response_meta;
        response_meta.set_correlation_id(request_meta.correlation_id());
        response_meta.mutable_response()->set_error_code(0);
        response_meta.mutable_stream_settings()->set_stream_id(1001);
        WriteAll(conn_fd, PackRpcResponse(response_meta, butil::IOBuf()));
        // A trailing DATA frame on the request stream must not be processed as
        // the RPC response.
        butil::IOBuf data;
        data.append("late data");
        SendStreamFrame(conn_fd, client_stream_id, brpc::FRAME_TYPE_DATA, &data);
    });

    brpc::ChannelOptions channel_options;
    channel_options.max_retry = 0;
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init(peer.address().c_str(), &channel_options));

    StreamFailureRecorder handler;
    brpc::StreamOptions stream_options;
    stream_options.handler = &handler;
    brpc::Controller cntl;
    cntl.set_timeout_ms(5000);
    brpc::StreamId request_stream;
    ASSERT_EQ(0, brpc::StreamCreate(&request_stream, cntl, &stream_options));
    BRPC_SCOPE_EXIT {
        brpc::StreamClose(request_stream);
        EXPECT_TRUE(WaitForTrue(handler.closed, 2000));
    };
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(EPROTO, cntl.ErrorCode()) << cntl.ErrorText();
    ASSERT_TRUE(WaitForTrue(handler.closed, 2000));
    ASSERT_EQ(0u, handler.received_messages.load(std::memory_order_relaxed));
}

TEST_F(StreamingRpcTest, fail_rpc_on_backup_request_error_code) {
    FakeRpcPeer peer;
    ASSERT_TRUE(peer.Start());
    peer.Serve([](int conn_fd, const brpc::policy::RpcMeta& request_meta) {
        brpc::policy::RpcMeta response_meta;
        response_meta.set_correlation_id(request_meta.correlation_id());
        response_meta.mutable_response()->set_error_code(brpc::EBACKUPREQUEST);
        response_meta.mutable_response()->set_error_text("fake backup");
        butil::IOBuf payload =
            PackRpcResponse(response_meta, butil::IOBuf());
        SendStreamFrame(conn_fd, request_meta.stream_settings().stream_id(),
                        brpc::FRAME_TYPE_DATA, &payload);
    });

    brpc::ChannelOptions channel_options;
    channel_options.max_retry = 0;
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init(peer.address().c_str(), &channel_options));

    StreamFailureRecorder handler;
    brpc::StreamOptions stream_options;
    stream_options.handler = &handler;
    brpc::Controller cntl;
    cntl.set_timeout_ms(5000);
    brpc::StreamIds request_streams;
    ASSERT_EQ(0, brpc::StreamCreate(request_streams, 2, cntl, &stream_options));
    BRPC_SCOPE_EXIT {
        for (auto id : request_streams) {
            brpc::StreamClose(id);
        }
        EXPECT_TRUE(WaitForTrue([&handler, &request_streams]() {
            return handler.closed_count.load(std::memory_order_acquire) ==
                   static_cast<int>(request_streams.size());
        }, 2000));
    };
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(brpc::EBACKUPREQUEST, cntl.ErrorCode()) << cntl.ErrorText();
    ASSERT_TRUE(WaitForTrue([&handler, &request_streams]() {
        return handler.closed_count.load(std::memory_order_acquire) ==
               static_cast<int>(request_streams.size());
    }, 2000));
    ASSERT_EQ(0u, handler.received_messages.load(std::memory_order_relaxed));
}

TEST_F(StreamingRpcTest, drop_queued_frames_after_failed_rpc_response) {
    FakeRpcPeer peer;
    ASSERT_TRUE(peer.Start());
    peer.Serve([](int conn_fd, const brpc::policy::RpcMeta& request_meta) {
        brpc::policy::RpcMeta response_meta;
        response_meta.set_correlation_id(request_meta.correlation_id());
        response_meta.mutable_response()->set_error_code(EIO);
        response_meta.mutable_response()->set_error_text("server error");
        butil::IOBuf payload =
            PackRpcResponse(response_meta, butil::IOBuf());
        const int64_t stream_id = request_meta.stream_settings().stream_id();
        brpc::StreamFrameMeta fm;
        fm.set_stream_id(stream_id);
        fm.set_frame_type(brpc::FRAME_TYPE_DATA);
        fm.set_has_continuation(false);
        // Send the failed response and a trailing DATA frame in one buffer so
        // that they are parsed in the same read batch.
        butil::IOBuf out;
        brpc::policy::PackStreamMessage(&out, fm, &payload);
        butil::IOBuf late_data;
        late_data.append("late data");
        brpc::policy::PackStreamMessage(&out, fm, &late_data);
        WriteAll(conn_fd, out);
    });

    brpc::ChannelOptions channel_options;
    channel_options.max_retry = 0;
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init(peer.address().c_str(), &channel_options));

    StreamFailureRecorder handler;
    brpc::StreamOptions stream_options;
    stream_options.handler = &handler;
    brpc::Controller cntl;
    cntl.set_timeout_ms(5000);
    brpc::StreamId request_stream;
    ASSERT_EQ(0, brpc::StreamCreate(&request_stream, cntl, &stream_options));
    BRPC_SCOPE_EXIT {
        brpc::StreamClose(request_stream);
        EXPECT_TRUE(WaitForTrue(handler.closed, 2000));
    };
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(EIO, cntl.ErrorCode()) << cntl.ErrorText();
    ASSERT_TRUE(WaitForTrue(handler.closed, 2000));
    ASSERT_EQ(EIO, handler.failure_code.load(std::memory_order_relaxed));
    ASSERT_EQ(0u, handler.received_messages.load(std::memory_order_relaxed));
}

TEST_F(StreamingRpcTest, fail_rpc_on_stream_rst_before_response) {
    FakeRpcPeer peer;
    ASSERT_TRUE(peer.Start());
    peer.Serve([](int conn_fd, const brpc::policy::RpcMeta& request_meta) {
        SendStreamFrame(conn_fd, request_meta.stream_settings().stream_id(),
                        brpc::FRAME_TYPE_RST);
    });

    brpc::ChannelOptions channel_options;
    channel_options.max_retry = 0;
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init(peer.address().c_str(), &channel_options));

    StreamFailureRecorder handler;
    brpc::StreamOptions stream_options;
    stream_options.handler = &handler;
    brpc::Controller cntl;
    cntl.set_timeout_ms(5000);
    brpc::StreamIds request_streams;
    ASSERT_EQ(0, brpc::StreamCreate(request_streams, 2, cntl, &stream_options));
    BRPC_SCOPE_EXIT {
        for (auto id : request_streams) {
            brpc::StreamClose(id);
        }
        EXPECT_TRUE(WaitForTrue([&handler, &request_streams]() {
            return handler.closed_count.load(std::memory_order_acquire) ==
                   static_cast<int>(request_streams.size());
        }, 2000));
    };
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(ECONNRESET, cntl.ErrorCode()) << cntl.ErrorText();
    for (auto id : request_streams) {
        brpc::StreamUniquePtr stream;
        ASSERT_NE(0, brpc::Stream::Address(id, &stream));
    }
    ASSERT_TRUE(WaitForTrue([&handler, &request_streams]() {
        return handler.closed_count.load(std::memory_order_acquire) ==
               static_cast<int>(request_streams.size());
    }, 2000));
    ASSERT_EQ(0u, handler.received_messages.load(std::memory_order_relaxed));
}

TEST_F(StreamingRpcTest, ignore_data_frame_after_stream_closed) {
#if !BRPC_WITH_GLOG
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "crash_on_fatal_log", "true").empty());
#endif
    StreamFailureRecorder handler;
    brpc::StreamOptions options;
    options.handler = &handler;

    brpc::Server server;
    MyServiceWithStream service;
    ASSERT_EQ(0, server.AddService(
        &service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));

    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init(server.listen_address(), nullptr));
    brpc::Controller cntl;
    brpc::StreamId request_stream;
    ASSERT_EQ(0, brpc::StreamCreate(&request_stream, cntl, &options));
    // The close is asynchronous: wait for the consumer queue to stop before
    // `handler' is destroyed, including on early return from a failed
    // assertion.
    BRPC_SCOPE_EXIT {
        brpc::StreamClose(request_stream);
        EXPECT_TRUE(WaitForTrue(handler.closed, 2000));
    };
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    brpc::StreamUniquePtr stream;
    ASSERT_EQ(0, brpc::Stream::Address(request_stream, &stream));
    ASSERT_TRUE(stream->_connected.load(butil::memory_order_acquire));
    brpc::SocketUniquePtr host_socket;
    stream->_host_socket->ReAddress(&host_socket);

    ASSERT_EQ(0, brpc::StreamClose(request_stream));
    ASSERT_TRUE(WaitForTrue(handler.closed, 2000));

    // Closing the stream stops its consumer queue. A DATA frame racing with
    // the close must close the stream instead of aborting the process.
    brpc::StreamFrameMeta fm;
    fm.set_stream_id(request_stream);
    fm.set_frame_type(brpc::FRAME_TYPE_DATA);
    fm.set_has_continuation(false);
    butil::IOBuf payload;
    payload.append("late data");
    ASSERT_EQ(0, stream->OnReceived(fm, &payload, host_socket.get()));
    ASSERT_EQ(0, handler.failure_code.load(std::memory_order_relaxed));

    server.Stop(0);
    server.Join();
}

TEST_F(StreamingRpcTest, limit_reassembled_message_size) {
    std::string old_max_body_size;
    std::string old_segment_size;
    ASSERT_TRUE(GFLAGS_NAMESPACE::GetCommandLineOption(
        "max_body_size", &old_max_body_size));
    ASSERT_TRUE(GFLAGS_NAMESPACE::GetCommandLineOption(
        "stream_write_max_segment_size", &old_segment_size));

    ReassemblyLimitHandler handler;
    brpc::StreamOptions server_stream_options;
    server_stream_options.handler = &handler;
    brpc::Server server;
    MyServiceWithStream service(server_stream_options);
    ASSERT_EQ(0, server.AddService(
        &service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));

    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init(server.listen_address(), nullptr));
    brpc::Controller cntl;
    brpc::StreamId request_stream;
    ASSERT_EQ(0, brpc::StreamCreate(&request_stream, cntl, nullptr));
    brpc::ScopedStream stream_guard(request_stream);
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "max_body_size", "64").empty());
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "stream_write_max_segment_size", "16").empty());
    BRPC_SCOPE_EXIT {
        GFLAGS_NAMESPACE::SetCommandLineOption(
            "max_body_size", old_max_body_size.c_str());
        GFLAGS_NAMESPACE::SetCommandLineOption(
            "stream_write_max_segment_size", old_segment_size.c_str());
    };

    butil::IOBuf at_limit;
    at_limit.append(std::string(64, 'a'));
    ASSERT_EQ(0, brpc::StreamWrite(request_stream, at_limit));
    ASSERT_TRUE(WaitForTrue([&handler]() {
        return handler.received_messages.load(std::memory_order_acquire) == 1;
    }, 2000));
    ASSERT_EQ(64u, handler.received_bytes.load(std::memory_order_relaxed));

    butil::IOBuf over_limit;
    over_limit.append(std::string(65, 'b'));
    ASSERT_EQ(0, brpc::StreamWrite(request_stream, over_limit));
    ASSERT_TRUE(WaitForTrue([&handler]() {
        return handler.failure_code.load(std::memory_order_acquire) != 0;
    }, 2000));
    ASSERT_EQ(EMSGSIZE,
              handler.failure_code.load(std::memory_order_relaxed));
    ASSERT_EQ(1u,
              handler.received_messages.load(std::memory_order_relaxed));

    server.Stop(0);
    server.Join();
}

TEST_F(StreamingRpcTest, sanity) {
    brpc::Server server;
    MyServiceWithStream service;
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(9007, nullptr));
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init("127.0.0.1:9007", nullptr));
    brpc::Controller cntl;
    brpc::StreamId request_stream;
    ASSERT_EQ(0, StreamCreate(&request_stream, cntl, nullptr));
    brpc::ScopedStream stream_guard(request_stream);
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText() << " request_stream=" << request_stream;
    usleep(10);
    brpc::StreamClose(request_stream);
    server.Stop(0);
    server.Join();
}

TEST_F(StreamingRpcTest, batch_create_stream_feedback_race) {
    BatchStreamFeedbackRaceState state;
    BatchStreamClientHandler client_handler(&state);

    brpc::StreamOptions server_stream_opt;
    // Make server-side sender sensitive to FEEDBACK quickly.
    server_stream_opt.max_buf_size = 16;

    brpc::Server server;
    MyServiceWithBatchStream service(server_stream_opt, &state);
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(9007, nullptr));

    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init("127.0.0.1:9007", nullptr));

    brpc::Controller cntl;
    brpc::StreamIds request_streams;
    brpc::StreamOptions client_stream_opt;
    client_stream_opt.handler = &client_handler;
    client_stream_opt.max_buf_size = 0;
    ASSERT_EQ(0, brpc::StreamCreate(request_streams, 2, cntl, &client_stream_opt));
    ASSERT_EQ(2u, request_streams.size());
    state.client_extra_stream_id = request_streams[1];

    BRPC_SCOPE_EXIT {
        if (state.server_extra_stream_id != brpc::INVALID_STREAM_ID) {
            brpc::StreamClose(state.server_extra_stream_id);
        }
        if (state.server_first_stream_id != brpc::INVALID_STREAM_ID) {
            brpc::StreamClose(state.server_first_stream_id);
        }
        for (auto sid : request_streams) {
            brpc::StreamClose(sid);
        }

        if (state.server_send_tid) {
            bthread_join(state.server_send_tid, nullptr);
        }
        server.Stop(0);
        server.Join();

        // on_closed() runs asynchronously on each client stream's consumer
        // bthread. Wait for both before letting handler/state go out of
        // scope, otherwise Stream::Consume will dereference freed memory.
        int expected_closed = request_streams.size();
        WaitForTrue([&state, expected_closed]() {
            return state.client_closed_count.load(std::memory_order_acquire)
                   >= expected_closed;
        }, 2000);
    };

    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, brpc::NewCallback(SetAtomicTrue, &state.rpc_done));

    // Wait until client consumes the first 64B payload on extra stream.
    // This increases the chance that Consume() runs before SetConnected()
    // finishes on the extra stream, exercising the SetConnected()/Consume()
    // ordering relevant to FEEDBACK sending via the atomic _local_consumed.
    ASSERT_TRUE(WaitForTrue(state.client_got_first_msg, 2000));

    ASSERT_TRUE(WaitForTrue(state.rpc_done, 2000));
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    // Wait for server-side send thread to be started.
    ASSERT_TRUE(WaitForTrue(state.server_send_started, 2000));

    ASSERT_TRUE(WaitForTrue(state.server_write_done, 2000));
    ASSERT_EQ(0, state.server_first_write_rc.load(std::memory_order_relaxed));
    ASSERT_EQ(0, state.server_second_write_rc.load(std::memory_order_relaxed));
    ASSERT_TRUE(WaitForTrue(state.client_got_second_msg, 2000));
}

struct HandlerControl {
    HandlerControl()
        : block(false)
    {}
    bool block;
};

class OrderedInputHandler : public brpc::StreamInputHandler {
public:
    explicit OrderedInputHandler(HandlerControl *cntl = nullptr)
        : _expected_next_value(0)
        , _failed(false)
        , _stopped(false)
        , _idle_times(0)
        , _cntl(cntl)
    {}

    int on_received_messages(brpc::StreamId /*id*/,
                             butil::IOBuf *const messages[],
                             size_t size) override {
        if (_cntl && _cntl->block) {
            while (_cntl->block) {
                usleep(100);
            }
        }
        for (size_t i = 0; i < size; ++i) {
            CHECK(messages[i]->length() == sizeof(int));
            int network = 0;
            messages[i]->cutn(&network, sizeof(int));
            EXPECT_EQ((int)ntohl(network), _expected_next_value++);
        }
        return 0;
    }

    void on_idle_timeout(brpc::StreamId /*id*/) override {
        ++_idle_times;
    }

    void on_closed(brpc::StreamId /*id*/) override {
        ASSERT_FALSE(_stopped);
        _stopped = true;
    }

    void on_failed(brpc::StreamId id, int error_code,
                   const std::string& /*error_text*/) override {
        ASSERT_FALSE(_failed);
        ASSERT_NE(0, error_code);
        _failed = true;
    }

    bool failed() const { return _failed; }
    bool stopped() const { return _stopped; }
    int idle_times() const { return _idle_times; }
private:
    int _expected_next_value;
    bool _failed;
    bool _stopped;
    int _idle_times;
    HandlerControl* _cntl;
};

TEST_F(StreamingRpcTest, received_in_order) {
    OrderedInputHandler handler;
    brpc::StreamOptions opt;
    opt.handler = &handler;
    opt.messages_in_batch = 100;
    brpc::Server server;
    MyServiceWithStream service(opt);
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(9007, nullptr));
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init("127.0.0.1:9007", nullptr));
    brpc::Controller cntl;
    brpc::StreamId request_stream;
    brpc::StreamOptions request_stream_options;
    request_stream_options.max_buf_size = 0;
    ASSERT_EQ(0, StreamCreate(&request_stream, cntl, &request_stream_options));
    brpc::ScopedStream stream_guard(request_stream);
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText() << " request_stream=" << request_stream;
    const int N = 10000;
    for (int i = 0; i < N; ++i) {
        int network = htonl(i);
        butil::IOBuf out;
        out.append(&network, sizeof(network));
        ASSERT_EQ(0, brpc::StreamWrite(request_stream, out)) << "i=" << i;
    }
    ASSERT_EQ(0, brpc::StreamClose(request_stream));
    server.Stop(0);
    server.Join();
    while (!handler.stopped()) {
        usleep(100);
    }
    ASSERT_FALSE(handler.failed());
    ASSERT_EQ(0, handler.idle_times());
    ASSERT_EQ(N, handler._expected_next_value);
}

void on_writable(brpc::StreamId, void* arg, int error_code) {
    std::pair<bool, int>* p = (std::pair<bool, int>*)arg;
    p->first = true;
    p->second = error_code;
    LOG(INFO) << "error_code=" << error_code;
}

TEST_F(StreamingRpcTest, block) {
    HandlerControl hc;
    hc.block = true;
    OrderedInputHandler handler(&hc);
    brpc::StreamOptions opt;
    opt.handler = &handler;
    const int N = 10000;
    opt.max_buf_size = sizeof(uint32_t) *  N;
    brpc::Server server;
    MyServiceWithStream service(opt);
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(9007, nullptr));
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init("127.0.0.1:9007", nullptr));
    brpc::Controller cntl;
    brpc::StreamId request_stream;
    brpc::ScopedStream stream_guard(request_stream);
    brpc::StreamOptions request_stream_options;
    request_stream_options.max_buf_size = sizeof(uint32_t) * N;
    ASSERT_EQ(0, StreamCreate(&request_stream, cntl, &request_stream_options));
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText() << " request_stream="
                                << request_stream;
    for (int i = 0; i < N; ++i) {
        int network = htonl(i);
        butil::IOBuf out;
        out.append(&network, sizeof(network));
        ASSERT_EQ(0, brpc::StreamWrite(request_stream, out)) << "i=" << i;
    }
    // sync wait
    int dummy = 102030123;
    butil::IOBuf out;
    out.append(&dummy, sizeof(dummy));
    ASSERT_EQ(EAGAIN, brpc::StreamWrite(request_stream, out));
    hc.block = false;
    // wait flushing all the pending messages
    while (handler._expected_next_value != N) {
        usleep(100);
    }
    // block hanlder again to test async wait
    hc.block = true;
    // async wait
    for (int i = N; i < N + N; ++i) {
        ASSERT_EQ(0, brpc::StreamWait(request_stream, nullptr));
        int network = htonl(i);
        butil::IOBuf out;
        out.append(&network, sizeof(network));
        ASSERT_EQ(0, brpc::StreamWrite(request_stream, out)) << "i=" << i;
    }
    out.clear();
    out.append(&dummy, sizeof(dummy));
    ASSERT_EQ(EAGAIN, brpc::StreamWrite(request_stream, out));
    hc.block = false;
    std::pair<bool, int> p = std::make_pair(false, 0);
    usleep(10);
    brpc::StreamWait(request_stream, nullptr, on_writable, &p);
    while (!p.first) {
        usleep(100);
    }
    ASSERT_EQ(0, p.second);

    // wait flushing all the pending messages
    while (handler._expected_next_value != N + N) {
        usleep(100);
    }
    usleep(1000);

    LOG(INFO) << "Starting block";
    hc.block = true;
    for (int i = N + N; i < N + N + N; ++i) {
        int network = htonl(i);
        butil::IOBuf out;
        out.append(&network, sizeof(network));
        ASSERT_EQ(0, brpc::StreamWrite(request_stream, out)) << "i=" << i - N - N;
    }
    out.clear();
    out.append(&dummy, sizeof(dummy));
    ASSERT_EQ(EAGAIN, brpc::StreamWrite(request_stream, out));
    timespec duetime = butil::microseconds_from_now(1);
    p.first = false;
    LOG(INFO) << "Start wait";
    brpc::StreamWait(request_stream, &duetime, on_writable, &p);
    while (!p.first) {
        usleep(100);
    }
    ASSERT_TRUE(p.first);
    EXPECT_EQ(ETIMEDOUT, p.second);
    hc.block = false;
    ASSERT_EQ(0, brpc::StreamClose(request_stream));
    while (!handler.stopped()) {
        usleep(100);
    }

    ASSERT_FALSE(handler.failed());
    ASSERT_EQ(0, handler.idle_times());
    ASSERT_EQ(N + N + N, handler._expected_next_value);
}

TEST_F(StreamingRpcTest, oversized_rpc_response_closes_only_the_stream) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_max_body_size = 64;
#if !BRPC_WITH_GLOG
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "crash_on_fatal_log", "true").empty());
#endif
    brpc::SocketId socket_id;
    ASSERT_EQ(0, brpc::Socket::Create(brpc::SocketOptions(), &socket_id));
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(socket_id, &socket));
    BRPC_SCOPE_EXIT { socket->SetFailed(); };

    brpc::StreamId stream_id;
    ASSERT_EQ(0, brpc::Stream::Create(brpc::StreamOptions(), nullptr, &stream_id));
    brpc::ScopedStream stream_guard(stream_id);
    brpc::StreamUniquePtr stream;
    ASSERT_EQ(0, brpc::Stream::Address(stream_id, &stream));
    ASSERT_EQ(0, stream->SetHostSocket(socket.get()));

    // The parser logs the peer address for a body larger than max_body_size.
    auto* response_buffer = new butil::IOBuf;
    response_buffer->append("PRPC\0\0\0\x41\0\0\0\0", 12);
    stream->HandleRpcResponse(response_buffer);
    EXPECT_TRUE(stream->Failed());
    EXPECT_EQ(EPROTO, stream->_error_code);
    EXPECT_FALSE(socket->Failed());
}

TEST_F(StreamingRpcTest, host_socket_fails_before_response_stream_binding) {
#if !BRPC_WITH_GLOG
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "crash_on_fatal_log", "true").empty());
#endif
    brpc::Server server;
    auto cntl = std::make_unique<brpc::Controller>();
    brpc::ControllerPrivateAccessor accessor(cntl.get());
    accessor.set_server(&server);

    brpc::SocketId socket_id;
    ASSERT_EQ(0, brpc::Socket::Create(brpc::SocketOptions(), &socket_id));
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(socket_id, &socket));
    accessor.move_in_server_receiving_sock(socket);

    auto* settings = new brpc::StreamSettings;
    settings->set_stream_id(1);
    settings->add_extra_stream_ids(2);
    accessor.set_remote_stream_settings(settings);
    brpc::StreamIds accepted;
    ASSERT_EQ(0, brpc::StreamAccept(accepted, *cntl, nullptr));
    ASSERT_EQ(2u, accepted.size());

    brpc::MethodStatus status;
    ASSERT_TRUE(status.OnRequested());
    ASSERT_EQ(0, accessor.get_sending_socket()->SetFailed());
    brpc::policy::SendRpcResponse(1, cntl.release(), nullptr, &server, &status,
                                  butil::cpuwide_time_us(), nullptr);

    EXPECT_EQ(1, status._nerror_bvar.get_value());
    for (brpc::StreamId id : accepted) {
        brpc::StreamUniquePtr stream;
        EXPECT_NE(0, brpc::Stream::Address(id, &stream));
    }
}

namespace {

constexpr int64_t CLIENT_FIRST = 201;
constexpr int64_t CLIENT_EXTRA = 202;

// A socketpair with a synchronous writer lets each test deliver peer frames
// inside SendStreamData, after the RPC is visible but before SetConnected.
class EarlyStreamPeer : public brpc::SocketConnection,
                        public brpc::StreamInputHandler {
public:
    ~EarlyStreamPeer() override {
        CloseAndJoin();
        if (host) {
            host->set_conn(nullptr);
            host->SetFailed();
        }
        if (foreign) {
            foreign->SetFailed();
        }
    }

    void Init(long idle_timeout_ms = -1, bool need_feedback = true) {
        int fds[2];
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        butil::ScopedFD fd(fds[0]);
        _peer_fd.reset(fds[1]);
        brpc::SocketOptions options;
        options.fd = fd.get();
        brpc::SocketId socket_id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &socket_id));
        EXPECT_EQ(options.fd, fd.release());
        ASSERT_EQ(0, brpc::Socket::Address(socket_id, &host));
        host->set_conn(this);
        ASSERT_EQ(0, brpc::Socket::Create(brpc::SocketOptions(), &socket_id));
        ASSERT_EQ(0, brpc::Socket::Address(socket_id, &foreign));

        brpc::ControllerPrivateAccessor accessor(_cntl.get());
        accessor.set_server(&_server);
        brpc::SocketUniquePtr receiving_socket;
        host->ReAddress(&receiving_socket);
        accessor.move_in_server_receiving_sock(receiving_socket);

        auto* settings = new brpc::StreamSettings;
        settings->set_stream_id(CLIENT_FIRST);
        settings->add_extra_stream_ids(CLIENT_EXTRA);
        settings->set_need_feedback(need_feedback);
        settings->set_writable(true);
        accessor.set_remote_stream_settings(settings);
        brpc::StreamOptions stream_options;
        stream_options.handler = this;
        stream_options.idle_timeout_ms = idle_timeout_ms;
        // "first", "second" and "third" fill the window exactly.
        stream_options.min_buf_size = stream_options.max_buf_size = 16;
        brpc::StreamIds ids;
        ASSERT_EQ(0, brpc::StreamAccept(ids, *_cntl, &stream_options));
        ASSERT_EQ(2u, ids.size());
        ASSERT_EQ(0, brpc::Stream::Address(ids[0], &_first));
        ASSERT_EQ(0, brpc::Stream::Address(ids[1], &extra));
    }

    void CloseAndJoin() {
        if (_joined) {
            return;
        }
        for (auto* stream : {_first.get(), extra.get()}) {
            if (stream) {
                brpc::StreamClose(stream->id());
                EXPECT_EQ(0, bthread::execution_queue_join(stream->_consumer_queue));
            }
        }
        _joined = true;
    }

    // ParseStreamingMessage enqueues DATA synchronously. The queue publishes
    // a null head with release ordering only after Consume has returned.
    bool ConsumerIdle() const {
        auto queue = bthread::execution_queue_address(extra->_consumer_queue);
        return queue && WaitForTrue([&] {
            return queue->_head.load(butil::memory_order_acquire) == nullptr;
        }, 2000);
    }

    void SendResponse(std::function<void()> during_response) {
        _during_response = std::move(during_response);
        brpc::MethodStatus status;
        ASSERT_TRUE(status.OnRequested());
        brpc::policy::SendRpcResponse(1, _cntl.release(), nullptr, &_server,
                                     &status, butil::cpuwide_time_us(), nullptr);
        EXPECT_EQ(0, status._nerror_bvar.get_value());
        EXPECT_TRUE(_response_seen);
    }

    void Receive(brpc::FrameType type, const std::string& data = "",
                 brpc::Socket* socket = nullptr, int64_t consumed = 0) {
        brpc::StreamFrameMeta meta;
        meta.set_stream_id(extra->id());
        meta.set_source_stream_id(CLIENT_EXTRA);
        meta.set_frame_type(type);
        if (type == brpc::FRAME_TYPE_FEEDBACK) {
            meta.mutable_feedback()->set_consumed_size(consumed);
        }
        butil::IOBuf payload;
        payload.append(data);
        butil::IOBuf frame;
        brpc::policy::PackStreamMessage(&frame, meta, &payload);
        ASSERT_TRUE(brpc::policy::ParseStreamingMessage(
            &frame, socket ? socket : host.get(), false, &_server).is_ok());
    }

    void Write(const std::string& message) {
        butil::IOBuf payload;
        payload.append(message);
        EXPECT_EQ(0, brpc::StreamWrite(extra->id(), payload));
    }

    int on_received_messages(brpc::StreamId id, butil::IOBuf* const messages[],
                             size_t size) override {
        EXPECT_EQ(extra->id(), id);
        for (size_t i = 0; i < size; ++i) {
            received.push_back(messages[i]->to_string());
            if (on_message) {
                on_message();
            }
        }
        return 0;
    }

    void on_idle_timeout(brpc::StreamId) override {
        ADD_FAILURE() << "Unexpected idle timeout";
    }
    void on_closed(brpc::StreamId) override { ++closed; }
    void on_failed(brpc::StreamId id, int error_code, const std::string&) override {
        if (id == extra->id()) {
            extra_error = error_code;
        }
    }

    void BeforeRecycle(brpc::Socket*) override {}
    int Connect(brpc::Socket*, const timespec*,
                int (*)(int, int, void*), void*) override {
        return -1;
    }
    ssize_t CutMessageIntoSSLChannel(SSL*, butil::IOBuf**, size_t) override {
        return -1;
    }

    ssize_t CutMessageIntoFileDescriptor(int, butil::IOBuf** data_list,
                                         size_t size) override {
        butil::IOBuf captured;
        for (size_t i = 0; i < size; ++i) {
            captured.append(*data_list[i]);
        }
        const ssize_t total = captured.size();
        while (!captured.empty()) {
            char header[12];
            if (captured.cutn(header, sizeof(header)) != sizeof(header) ||
                memcmp(header, "STRM", 4) != 0) {
                ADD_FAILURE() << "Invalid stream header";
                errno = EPROTO;
                return -1;
            }
            uint32_t body_size = 0;
            uint32_t meta_size = 0;
            butil::RawUnpacker(header + 4).unpack32(body_size).unpack32(meta_size);
            std::string meta_bytes;
            brpc::StreamFrameMeta fm;
            if (captured.size() < body_size || meta_size > body_size ||
                captured.cutn(&meta_bytes, meta_size) != meta_size ||
                !fm.ParseFromString(meta_bytes)) {
                ADD_FAILURE() << "Invalid stream frame";
                errno = EPROTO;
                return -1;
            }
            std::string payload;
            captured.cutn(&payload, body_size - meta_size);
            if (fm.stream_id() == CLIENT_FIRST) {
                if (fm.frame_type() == brpc::FRAME_TYPE_DATA) {
                    EXPECT_FALSE(_response_seen);
                    _response_seen = true;
                    EXPECT_EQ(host.get(), extra->_host_socket);
                    EXPECT_FALSE(extra->_connected.load(butil::memory_order_acquire));
                    _during_response();
                }
                continue;
            }

            EXPECT_TRUE(_response_seen);
            EXPECT_EQ(CLIENT_EXTRA, fm.stream_id());
            EXPECT_TRUE(fm.has_source_stream_id());
            EXPECT_EQ(extra->id(),
                      static_cast<brpc::StreamId>(fm.source_stream_id()));
            if (fm.frame_type() == brpc::FRAME_TYPE_FEEDBACK) {
                feedback = fm.feedback().consumed_size();
            } else if (fm.frame_type() == brpc::FRAME_TYPE_CLOSE) {
                ++close_frames;
            } else if (fm.frame_type() == brpc::FRAME_TYPE_DATA) {
                replies.push_back(payload);
                if (on_reply) {
                    const int error = on_reply();
                    if (error != 0) {
                        errno = error;
                        return -1;
                    }
                }
            } else {
                ADD_FAILURE() << "Unexpected frame type " << fm.frame_type();
            }
        }
        for (size_t i = 0; i < size; ++i) {
            data_list[i]->clear();
        }
        return total;
    }

    brpc::SocketUniquePtr host;
    brpc::SocketUniquePtr foreign;
    brpc::StreamUniquePtr extra;
    std::function<void()> on_message;
    std::function<int()> on_reply;
    std::vector<std::string> received;
    std::vector<std::string> replies;
    std::atomic<int64_t> feedback{-1};
    std::atomic<int> close_frames{0};
    std::atomic<int> closed{0};
    int extra_error = 0;

private:
    brpc::Server _server;
    std::unique_ptr<brpc::Controller> _cntl = std::make_unique<brpc::Controller>();
    brpc::StreamUniquePtr _first;
    butil::ScopedFD _peer_fd;
    std::function<void()> _during_response;
    bool _response_seen = false;
    bool _joined = false;
};

}  // namespace

TEST_F(StreamingRpcTest, bind_all_response_streams_before_sending_response) {
    const std::string payload(64, 'x');
    EarlyStreamPeer peer;
    ASSERT_NO_FATAL_FAILURE(peer.Init());
    peer.Receive(brpc::FRAME_TYPE_DATA, "foreign-before-bind", peer.foreign.get());
    peer.Receive(brpc::FRAME_TYPE_DATA, "premature-before-bind");
    peer.SendResponse([&] {
        peer.Receive(brpc::FRAME_TYPE_DATA, "foreign-during-response",
                     peer.foreign.get());
        peer.Receive(brpc::FRAME_TYPE_DATA, payload);
        ASSERT_TRUE(peer.ConsumerIdle());
        EXPECT_FALSE(peer.extra->_connected.load(butil::memory_order_acquire));
        EXPECT_EQ(64, peer.extra->_atomic_local_consumed.load(
                          butil::memory_order_acquire));
        EXPECT_EQ(-1, peer.feedback.load());
    });

    ASSERT_TRUE(WaitForTrue([&] { return peer.feedback.load() == 64; }, 2000));
    peer.Receive(brpc::FRAME_TYPE_DATA, "foreign-after-connect", peer.foreign.get());
    // The parser returns success even for a dropped frame. Check the exact
    // delivery sequence after all accepted tasks and callbacks have finished.
    peer.CloseAndJoin();
    EXPECT_EQ(2, peer.closed.load());
    EXPECT_EQ(std::vector<std::string>{payload}, peer.received);
    EXPECT_EQ(64, peer.feedback.load());
}

TEST_F(StreamingRpcTest, early_message_handler_closes_extra_stream) {
    EarlyStreamPeer peer;
    ASSERT_NO_FATAL_FAILURE(peer.Init());
    peer.on_message = [&] { EXPECT_EQ(0, brpc::StreamClose(peer.extra->id())); };
    peer.SendResponse([&] {
        peer.Receive(brpc::FRAME_TYPE_DATA, "close");
        ASSERT_TRUE(WaitForTrue([&] { return peer.closed.load() == 1; }, 2000));
        EXPECT_TRUE(peer.extra->Failed());
        EXPECT_FALSE(peer.extra->_close_sent);
    });
    EXPECT_EQ(1, peer.close_frames.load());
    peer.extra->SetConnected();
    peer.CloseAndJoin();
    EXPECT_EQ(1, peer.close_frames.load());
    EXPECT_EQ(0, peer.extra_error);
    EXPECT_EQ(std::vector<std::string>{"close"}, peer.received);
}

TEST_F(StreamingRpcTest, early_client_close_waits_for_remote_settings) {
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    butil::ScopedFD fd(fds[0]);
    butil::ScopedFD peer(fds[1]);
    brpc::SocketOptions options;
    options.fd = fd.get();
    brpc::SocketId socket_id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &socket_id));
    EXPECT_EQ(options.fd, fd.release());
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(socket_id); };
    brpc::SocketUniquePtr host;
    ASSERT_EQ(0, brpc::Socket::Address(socket_id, &host));

    brpc::StreamId id;
    ASSERT_EQ(0, brpc::Stream::Create(brpc::StreamOptions(), nullptr, &id, false));
    brpc::ScopedStream guard(id);
    brpc::StreamUniquePtr stream;
    ASSERT_EQ(0, brpc::Stream::Address(id, &stream));
    ASSERT_EQ(0, stream->SetHostSocket(host.get()));
    ASSERT_EQ(0, brpc::StreamClose(id));
    ASSERT_EQ(0, bthread::execution_queue_join(stream->_consumer_queue));
    char data[128];
    ASSERT_EQ(-1, recv(peer.get(), data, sizeof(data), MSG_DONTWAIT));
    ASSERT_EQ(EAGAIN, errno);

    brpc::StreamSettings settings;
    settings.set_stream_id(321);
    stream->SetConnected(&settings);
    stream->SetConnected(&settings);
    brpc::StreamFrameMeta close;
    close.set_frame_type(brpc::FRAME_TYPE_CLOSE);
    close.set_stream_id(settings.stream_id());
    close.set_source_stream_id(id);
    butil::IOBuf expected;
    brpc::policy::PackStreamMessage(&expected, close, nullptr);
    const ssize_t n = recv(peer.get(), data, sizeof(data), MSG_DONTWAIT);
    ASSERT_EQ(static_cast<ssize_t>(expected.size()), n);
    EXPECT_EQ(expected.to_string(), std::string(data, n));
}

TEST_F(StreamingRpcTest, early_close_and_rst_on_extra_stream) {
    for (auto type : {brpc::FRAME_TYPE_CLOSE, brpc::FRAME_TYPE_RST}) {
        SCOPED_TRACE(type);
        EarlyStreamPeer peer;
        ASSERT_NO_FATAL_FAILURE(peer.Init());
        peer.SendResponse([&] {
            peer.Receive(type, "", peer.foreign.get());
            EXPECT_FALSE(peer.extra->Failed());
            peer.Receive(type);
            EXPECT_TRUE(peer.extra->Failed());
            EXPECT_FALSE(peer.extra->_close_sent);
        });
        EXPECT_EQ(1, peer.close_frames.load());
        peer.CloseAndJoin();
        EXPECT_EQ(type == brpc::FRAME_TYPE_RST ? ECONNRESET : 0, peer.extra_error);
        EXPECT_EQ(2, peer.closed.load());
        EXPECT_TRUE(peer.received.empty());
    }
}

TEST_F(StreamingRpcTest, early_reply_write_failure_during_connection) {
    int writable_error = -1;
    bthread_id_t waiter = INVALID_BTHREAD_ID;
    EarlyStreamPeer peer;
    ASSERT_NO_FATAL_FAILURE(peer.Init());
    peer.on_message = [&] {
        peer.Write("first");
        peer.Write("second");
    };
    peer.on_reply = [&] {
        // Queue another write while the first batch is outside _connect_mutex.
        peer.Write("third");
        const timespec deadline = butil::milliseconds_from_now(2000);
        peer.extra->Wait([](brpc::StreamId, void* arg, int rc) {
            *static_cast<int*>(arg) = rc;
        }, &writable_error, &deadline, false, &waiter);
        return EPIPE;
    };
    peer.SendResponse([&] {
        peer.Receive(brpc::FRAME_TYPE_DATA, "request");
        ASSERT_TRUE(peer.ConsumerIdle());
        EXPECT_EQ(2u, peer.extra->_pending_writes.size());
    });
    EXPECT_TRUE(peer.host->Failed());
    EXPECT_TRUE(peer.extra->Failed());
    ASSERT_NE(INVALID_BTHREAD_ID, waiter);
    ASSERT_EQ(0, bthread_id_join(waiter));
    EXPECT_EQ(ECONNRESET, writable_error);
    peer.CloseAndJoin();
    EXPECT_EQ(EPIPE, peer.extra_error);
    EXPECT_EQ(std::vector<std::string>{"first"}, peer.replies);
    EXPECT_TRUE(peer.extra->_pending_writes.empty());
    EXPECT_EQ(0u, peer.extra->_produced);
    EXPECT_EQ(0u, peer.extra->_socket_unconsumed_size);
}

TEST_F(StreamingRpcTest, early_close_during_pending_write_flush) {
    EarlyStreamPeer peer;
    ASSERT_NO_FATAL_FAILURE(peer.Init());
    peer.on_message = [&] {
        peer.Write("first");
        peer.Write("second");
    };
    peer.on_reply = [&] {
        peer.Write("third");
        EXPECT_EQ(0, brpc::StreamClose(peer.extra->id()));
        EXPECT_FALSE(peer.extra->_close_sent);
        return 0;
    };
    peer.SendResponse([&] {
        peer.Receive(brpc::FRAME_TYPE_DATA, "request");
        ASSERT_TRUE(peer.ConsumerIdle());
    });
    peer.CloseAndJoin();
    EXPECT_EQ(1, peer.close_frames.load());
    EXPECT_EQ(std::vector<std::string>{"first"}, peer.replies);
    EXPECT_EQ(5u, peer.extra->_produced);
    EXPECT_TRUE(peer.extra->_pending_writes.empty());
}

TEST_F(StreamingRpcTest, early_replies_preserve_fifo_and_feedback_during_flush) {
    EarlyStreamPeer peer;
    ASSERT_NO_FATAL_FAILURE(peer.Init());
    peer.on_message = [&] {
        peer.Write("first");
        peer.Write("second");
    };
    peer.on_reply = [&] {
        if (peer.replies.size() == 1) {
            peer.extra->SetConnected();
            EXPECT_FALSE(peer.extra->_connected.load(butil::memory_order_acquire));
            peer.Write("third");
            peer.Receive(brpc::FRAME_TYPE_FEEDBACK, "", nullptr, 5);
            peer.Receive(brpc::FRAME_TYPE_FEEDBACK, "", nullptr, 3);
        }
        return 0;
    };
    peer.SendResponse([&] {
        peer.Receive(brpc::FRAME_TYPE_DATA, "request");
        ASSERT_TRUE(peer.ConsumerIdle());
    });
    ASSERT_TRUE(peer.extra->_connected.load(butil::memory_order_acquire));
    EXPECT_EQ(5u, peer.extra->_remote_consumed);
    peer.Write("fourth");
    peer.CloseAndJoin();
    EXPECT_EQ((std::vector<std::string>{"first", "second", "third", "fourth"}),
              peer.replies);
    EXPECT_EQ(0, peer.extra_error);
}

TEST_F(StreamingRpcTest, connected_feedback_before_write_accounting) {
    std::string old_socket_limit;
    ASSERT_TRUE(GFLAGS_NAMESPACE::GetCommandLineOption(
        "socket_max_streams_unconsumed_bytes", &old_socket_limit));
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "socket_max_streams_unconsumed_bytes", "1048576").empty());
    BRPC_SCOPE_EXIT {
        GFLAGS_NAMESPACE::SetCommandLineOption(
            "socket_max_streams_unconsumed_bytes",
            old_socket_limit.c_str());
    };

    EarlyStreamPeer peer;
    ASSERT_NO_FATAL_FAILURE(peer.Init());
    peer.SendResponse([&] {
        peer.Receive(brpc::FRAME_TYPE_DATA, "request");
        ASSERT_TRUE(peer.ConsumerIdle());
    });
    ASSERT_TRUE(peer.extra->_connected.load(butil::memory_order_acquire));
    ASSERT_EQ(0u, peer.extra->_socket_unconsumed_size);
    ASSERT_EQ(0, peer.extra->_host_socket->_total_streams_unconsumed_size.load());

    // Case 1: Peer acknowledges all 5 bytes before WritePacked() returns.
    peer.on_reply = [&] {
        if (peer.replies.size() == 1) {
            peer.Receive(brpc::FRAME_TYPE_FEEDBACK, "", nullptr, 5);
            // Duplicate / stale feedback must be ignored.
            peer.Receive(brpc::FRAME_TYPE_FEEDBACK, "", nullptr, 3);
            peer.Receive(brpc::FRAME_TYPE_FEEDBACK, "", nullptr, 5);
        } else if (peer.replies.size() == 2) {
            // Case 2: Partial early feedback (5 + 3 = 8 consumed out of 5 + 8 = 13 written).
            peer.Receive(brpc::FRAME_TYPE_FEEDBACK, "", nullptr, 8);
        }
        return 0;
    };

    peer.Write("first");
    EXPECT_EQ(5u, peer.extra->_remote_consumed);
    EXPECT_EQ(0u, peer.extra->_socket_unconsumed_size);
    EXPECT_EQ(0, peer.extra->_host_socket->_total_streams_unconsumed_size.load());

    peer.Write("12345678");
    EXPECT_EQ(8u, peer.extra->_remote_consumed);
    EXPECT_EQ(5u, peer.extra->_socket_unconsumed_size);
    EXPECT_EQ(5, peer.extra->_host_socket->_total_streams_unconsumed_size.load());

    // Final feedback drains the remaining 5 unconsumed bytes.
    peer.Receive(brpc::FRAME_TYPE_FEEDBACK, "", nullptr, 13);
    EXPECT_EQ(13u, peer.extra->_remote_consumed);
    EXPECT_EQ(0u, peer.extra->_socket_unconsumed_size);
    EXPECT_EQ(0, peer.extra->_host_socket->_total_streams_unconsumed_size.load());

    peer.CloseAndJoin();
    EXPECT_EQ(0, peer.extra_error);
}

TEST_F(StreamingRpcTest, late_feedback_after_failure_does_not_resurrect_unconsumed) {
    std::string old_socket_limit;
    ASSERT_TRUE(GFLAGS_NAMESPACE::GetCommandLineOption(
        "socket_max_streams_unconsumed_bytes", &old_socket_limit));
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "socket_max_streams_unconsumed_bytes", "1048576").empty());
    BRPC_SCOPE_EXIT {
        GFLAGS_NAMESPACE::SetCommandLineOption(
            "socket_max_streams_unconsumed_bytes",
            old_socket_limit.c_str());
    };

    EarlyStreamPeer peer;
    ASSERT_NO_FATAL_FAILURE(peer.Init());
    peer.SendResponse([&] {
        peer.Receive(brpc::FRAME_TYPE_DATA, "request");
        ASSERT_TRUE(peer.ConsumerIdle());
    });
    ASSERT_TRUE(peer.extra->_connected.load(butil::memory_order_acquire));

    // Write 10 bytes with no feedback yet so they are charged to the host socket.
    peer.Write("0123456789");
    ASSERT_EQ(10u, peer.extra->_written_to_socket);
    ASSERT_EQ(10u, peer.extra->_socket_unconsumed_size);
    ASSERT_EQ(10, peer.host->_total_streams_unconsumed_size.load());

    // Fail/close the stream so OnFailed() releases all 10 unconsumed bytes.
    ASSERT_EQ(0, brpc::StreamClose(peer.extra->id()));
    ASSERT_TRUE(peer.extra->Failed());
    EXPECT_EQ(0u, peer.extra->_socket_unconsumed_size);
    EXPECT_EQ(0, peer.host->_total_streams_unconsumed_size.load());

    // Late partial feedback (4 < 10) and late write accounting must not
    // resurrect unconsumed bytes on the shared host socket.
    EXPECT_EQ(0, peer.extra->SetRemoteConsumed(4));
    peer.extra->RecordSocketWrite(6);
    EXPECT_EQ(0u, peer.extra->_socket_unconsumed_size);
    EXPECT_EQ(0, peer.host->_total_streams_unconsumed_size.load());

    peer.CloseAndJoin();
}

TEST_F(StreamingRpcTest, reject_feedback_exceeding_produced) {
    std::string old_socket_limit;
    ASSERT_TRUE(GFLAGS_NAMESPACE::GetCommandLineOption(
        "socket_max_streams_unconsumed_bytes", &old_socket_limit));
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "socket_max_streams_unconsumed_bytes", "1048576").empty());
    BRPC_SCOPE_EXIT {
        GFLAGS_NAMESPACE::SetCommandLineOption(
            "socket_max_streams_unconsumed_bytes",
            old_socket_limit.c_str());
    };

    for (bool during_flush : {true, false}) {
        SCOPED_TRACE(during_flush);
        EarlyStreamPeer peer;
        ASSERT_NO_FATAL_FAILURE(peer.Init());
        if (during_flush) {
            peer.on_message = [&] {
                peer.Write("first");
            };
            peer.on_reply = [&] {
                // Report 6 consumed bytes when only 5 were produced.
                peer.Receive(brpc::FRAME_TYPE_FEEDBACK, "", nullptr, 6);
                return 0;
            };
            peer.SendResponse([&] {
                peer.Receive(brpc::FRAME_TYPE_DATA, "request");
                ASSERT_TRUE(peer.ConsumerIdle());
            });
        } else {
            peer.SendResponse([] {});
            peer.Write("first");
            ASSERT_EQ(5u, peer.extra->_socket_unconsumed_size);
            ASSERT_EQ(5, peer.host->_total_streams_unconsumed_size.load());
            peer.Receive(brpc::FRAME_TYPE_FEEDBACK, "", nullptr, 6);
        }
        peer.CloseAndJoin();
        EXPECT_EQ(EPROTO, peer.extra_error);
        EXPECT_EQ(0u, peer.extra->_remote_consumed);
        EXPECT_EQ(0u, peer.extra->_socket_unconsumed_size);
        EXPECT_EQ(0, peer.host->_total_streams_unconsumed_size.load());
    }
}

TEST_F(StreamingRpcTest, socket_unconsumed_accounting_mode_stable_across_flag_toggle) {
    std::string old_socket_limit;
    ASSERT_TRUE(GFLAGS_NAMESPACE::GetCommandLineOption(
        "socket_max_streams_unconsumed_bytes", &old_socket_limit));
    BRPC_SCOPE_EXIT {
        GFLAGS_NAMESPACE::SetCommandLineOption(
            "socket_max_streams_unconsumed_bytes",
            old_socket_limit.c_str());
    };

    // Case 1: Stream created with socket unconsumed tracking disabled stays
    // untracked even if the flag is later enabled.
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "socket_max_streams_unconsumed_bytes", "0").empty());
    {
        EarlyStreamPeer peer;
        ASSERT_NO_FATAL_FAILURE(peer.Init());
        peer.SendResponse([] {});
        peer.Write("0123456789");
        peer.Receive(brpc::FRAME_TYPE_FEEDBACK, "", nullptr, 10);
        ASSERT_EQ(10u, peer.extra->_remote_consumed);
        ASSERT_EQ(0u, peer.extra->_socket_unconsumed_size);

        ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
            "socket_max_streams_unconsumed_bytes", "1048576").empty());
        peer.Write("12345678");
        EXPECT_EQ(0u, peer.extra->_socket_unconsumed_size);
        EXPECT_EQ(0, peer.host->_total_streams_unconsumed_size.load());
        peer.Receive(brpc::FRAME_TYPE_FEEDBACK, "", nullptr, 18);
        EXPECT_EQ(18u, peer.extra->_remote_consumed);
        EXPECT_EQ(0u, peer.extra->_socket_unconsumed_size);
        EXPECT_EQ(0, peer.host->_total_streams_unconsumed_size.load());
        peer.CloseAndJoin();
        EXPECT_EQ(0, peer.extra_error);
    }

    // Case 2: Stream created with socket unconsumed tracking enabled keeps
    // reconciling and drains host socket accounting even if the flag is later disabled.
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "socket_max_streams_unconsumed_bytes", "1048576").empty());
    {
        EarlyStreamPeer peer;
        ASSERT_NO_FATAL_FAILURE(peer.Init());
        peer.SendResponse([] {});
        peer.Write("0123456789");
        ASSERT_EQ(10u, peer.extra->_socket_unconsumed_size);
        ASSERT_EQ(10, peer.host->_total_streams_unconsumed_size.load());

        ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
            "socket_max_streams_unconsumed_bytes", "0").empty());
        // With the limit disabled, reconciliation still drains unconsumed bytes
        // while adaptive buffer growth remains disabled.
        {
            BAIDU_SCOPED_LOCK(peer.extra->_congestion_control_mutex);
            peer.extra->_cur_buf_size = 4;
            peer.extra->_options.min_buf_size = 4;
            peer.extra->_options.max_buf_size = 16;
        }
        peer.Receive(brpc::FRAME_TYPE_FEEDBACK, "", nullptr, 4);
        EXPECT_EQ(4u, peer.extra->_cur_buf_size);
        EXPECT_EQ(6u, peer.extra->_socket_unconsumed_size);
        EXPECT_EQ(6, peer.host->_total_streams_unconsumed_size.load());

        peer.Receive(brpc::FRAME_TYPE_FEEDBACK, "", nullptr, 10);
        EXPECT_EQ(4u, peer.extra->_cur_buf_size);
        EXPECT_EQ(0u, peer.extra->_socket_unconsumed_size);
        EXPECT_EQ(0, peer.host->_total_streams_unconsumed_size.load());
        peer.CloseAndJoin();
        EXPECT_EQ(0, peer.extra_error);
    }
}

TEST_F(StreamingRpcTest, rollback_after_early_feedback_closes_stream_and_preserves_errno) {
    std::string old_socket_limit;
    ASSERT_TRUE(GFLAGS_NAMESPACE::GetCommandLineOption(
        "socket_max_streams_unconsumed_bytes", &old_socket_limit));
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "socket_max_streams_unconsumed_bytes", "1048576").empty());
    BRPC_SCOPE_EXIT {
        GFLAGS_NAMESPACE::SetCommandLineOption(
            "socket_max_streams_unconsumed_bytes",
            old_socket_limit.c_str());
    };

    EarlyStreamPeer peer;
    ASSERT_NO_FATAL_FAILURE(peer.Init());
    peer.SendResponse([] {});
    ASSERT_TRUE(peer.extra->_connected.load(butil::memory_order_acquire));

    // Simulate a provisional write reservation of 8 bytes whose WritePacked()
    // later fails with a non-terminal error (e.g. ENOMEM) after the peer
    // sent early feedback for those 8 bytes.
    {
        BAIDU_SCOPED_LOCK(peer.extra->_congestion_control_mutex);
        peer.extra->_produced = 8;
    }
    peer.Receive(brpc::FRAME_TYPE_FEEDBACK, "", nullptr, 8);
    ASSERT_FALSE(peer.extra->Failed());
    ASSERT_EQ(8u, peer.extra->_remote_consumed);

    errno = ENOMEM;
    peer.extra->RollbackProduced(8);
    EXPECT_EQ(ENOMEM, errno);
    EXPECT_TRUE(peer.extra->Failed());

    peer.CloseAndJoin();
    EXPECT_EQ(EPROTO, peer.extra_error);
    EXPECT_EQ(0u, peer.extra->_socket_unconsumed_size);
    EXPECT_EQ(0, peer.host->_total_streams_unconsumed_size.load());
}

TEST_F(StreamingRpcTest, reject_negative_feedback_consumed_size) {
    for (bool during_flush : {true, false}) {
        SCOPED_TRACE(during_flush);
        EarlyStreamPeer peer;
        ASSERT_NO_FATAL_FAILURE(peer.Init());
        if (during_flush) {
            peer.on_message = [&] {
                peer.Write("first");
                peer.Write("second");
            };
            peer.on_reply = [&] {
                peer.Receive(brpc::FRAME_TYPE_FEEDBACK, "", nullptr, -1);
                return 0;
            };
            peer.SendResponse([&] {
                peer.Receive(brpc::FRAME_TYPE_DATA, "request");
                ASSERT_TRUE(peer.ConsumerIdle());
            });
        } else {
            peer.SendResponse([] {});
            peer.Receive(brpc::FRAME_TYPE_FEEDBACK, "", nullptr, -1);
        }
        peer.CloseAndJoin();
        EXPECT_TRUE(peer.extra->Failed());
        EXPECT_EQ(EPROTO, peer.extra_error);
        EXPECT_EQ(0u, peer.extra->_remote_consumed);
        EXPECT_EQ(0u, peer.extra->_pending_remote_consumed);
    }
}

TEST_F(StreamingRpcTest, early_consumption_arms_only_one_idle_timer) {
    EarlyStreamPeer peer;
    ASSERT_NO_FATAL_FAILURE(peer.Init(60000, false));
    peer.SendResponse([&] {
        peer.Receive(brpc::FRAME_TYPE_DATA, "first");
        ASSERT_TRUE(peer.ConsumerIdle());
        EXPECT_EQ(0u, peer.extra->_idle_timer);
    });
    ASSERT_TRUE(peer.ConsumerIdle());
    const bthread_timer_t first = peer.extra->_idle_timer;
    ASSERT_NE(0u, first);
    peer.Receive(brpc::FRAME_TYPE_DATA, "second");
    ASSERT_TRUE(peer.ConsumerIdle());
    const bthread_timer_t second = peer.extra->_idle_timer;
    EXPECT_NE(0u, second);
    EXPECT_NE(first, second);
    peer.CloseAndJoin();
    EXPECT_EQ(0u, peer.extra->_idle_timer);
    EXPECT_EQ(EINVAL, bthread_timer_del(first));
    EXPECT_EQ(EINVAL, bthread_timer_del(second));
    EXPECT_EQ(-1, peer.feedback.load());
    EXPECT_EQ((std::vector<std::string>{"first", "second"}), peer.received);
}

namespace {

enum class ResponseStreamClose {
    FIRST,
    EXTRA,
    EXTRA_DURING_BIND,
    EXTRA_AFTER_RPC_ERROR,
};

class CloseBeforeResponseService : public test::EchoService {
public:
    explicit CloseBeforeResponseService(ResponseStreamClose when) : _when(when) {}

    void Echo(google::protobuf::RpcController* controller,
              const test::EchoRequest* request,
              test::EchoResponse* response,
              google::protobuf::Closure* done) override {
        BRPC_SCOPE_EXIT { finished.store(true, std::memory_order_release); };
        brpc::ClosureGuard done_guard(done);
        auto* cntl = static_cast<brpc::Controller*>(controller);
        response->set_message(request->message());
        ASSERT_EQ(0, brpc::StreamAccept(accepted, *cntl, nullptr));
        ASSERT_EQ(3u, accepted.size());
        if (_when == ResponseStreamClose::EXTRA_AFTER_RPC_ERROR) {
            cntl->SetFailed(EIO, "original RPC error");
        }
        if (_when != ResponseStreamClose::EXTRA_DURING_BIND) {
            const size_t index = _when == ResponseStreamClose::FIRST ? 0 : 1;
            ASSERT_EQ(0, brpc::StreamClose(accepted[index]));
            return;
        }

        // Pin the extra stream and block SetHostSocket until the sender has
        // taken its own reference and StreamClose has marked the stream failed.
        brpc::StreamUniquePtr extra;
        ASSERT_EQ(0, brpc::Stream::Address(accepted[1], &extra));
        std::unique_lock<bthread_mutex_t> lock(extra->_connect_mutex);
        const int32_t refs = extra->nref();
        std::thread sender([reply = done_guard.release()] { reply->Run(); });
        EXPECT_TRUE(WaitForTrue([&] { return extra->nref() > refs; }, 2000));
        std::thread closer([&] { EXPECT_EQ(0, brpc::StreamClose(extra->id())); });
        EXPECT_TRUE(WaitForTrue([&] { return extra->Failed(); }, 2000));
        lock.unlock();
        closer.join();
        sender.join();
    }

    brpc::StreamIds accepted;
    std::atomic<bool> finished{false};

private:
    const ResponseStreamClose _when;
};

void CheckResponseStreamBindingFailure(ResponseStreamClose when) {
    CloseBeforeResponseService service(when);
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init(server.listen_address(), nullptr));
    brpc::Controller cntl;
    cntl.set_max_retry(0);
    cntl.set_timeout_ms(5000);
    brpc::StreamIds streams;
    ASSERT_EQ(0, brpc::StreamCreate(streams, 3, cntl, nullptr));
    test::EchoRequest request;
    request.set_message("hello");
    test::EchoResponse response;
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_TRUE(WaitForTrue(service.finished, 2000));

    // An omitted response would time out. A successful response with a stale
    // stream ID would install remote settings on the client.
    const bool existing_error = when == ResponseStreamClose::EXTRA_AFTER_RPC_ERROR;
    EXPECT_EQ(existing_error ? EIO : EINVAL, cntl.ErrorCode()) << cntl.ErrorText();
    EXPECT_NE(std::string::npos, cntl.ErrorText().find(
        existing_error ? "original RPC error" : "Fail to bind stream="));
    EXPECT_FALSE(cntl.has_remote_stream());
    for (const auto* batch : {&streams, &service.accepted}) {
        for (brpc::StreamId id : *batch) {
            brpc::StreamUniquePtr stream;
            EXPECT_NE(0, brpc::Stream::Address(id, &stream));
            brpc::StreamClose(id);
        }
    }
}

}  // namespace

TEST_F(StreamingRpcTest, first_response_stream_closed_before_sending_response) {
    CheckResponseStreamBindingFailure(ResponseStreamClose::FIRST);
}

TEST_F(StreamingRpcTest, extra_response_stream_closed_before_sending_response) {
    CheckResponseStreamBindingFailure(ResponseStreamClose::EXTRA);
}

TEST_F(StreamingRpcTest, extra_response_stream_closed_during_binding) {
    CheckResponseStreamBindingFailure(ResponseStreamClose::EXTRA_DURING_BIND);
}

TEST_F(StreamingRpcTest, response_stream_binding_preserves_rpc_error) {
    CheckResponseStreamBindingFailure(ResponseStreamClose::EXTRA_AFTER_RPC_ERROR);
}

TEST_F(StreamingRpcTest, auto_close_if_host_socket_closed) {
    HandlerControl hc;
    hc.block = true;
    OrderedInputHandler handler(&hc);
    brpc::StreamOptions opt;
    opt.handler = &handler;
    const int N = 10000;
    opt.max_buf_size = sizeof(uint32_t) *  N;
    brpc::Server server;
    MyServiceWithStream service(opt);
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(9007, nullptr));
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init("127.0.0.1:9007", nullptr));
    brpc::Controller cntl;
    brpc::StreamId request_stream;
    brpc::StreamOptions request_stream_options;
    request_stream_options.max_buf_size = sizeof(uint32_t) * N;
    ASSERT_EQ(0, StreamCreate(&request_stream, cntl, &request_stream_options));
    brpc::ScopedStream stream_guard(request_stream);
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText() << " request_stream=" << request_stream;

    {
        brpc::StreamUniquePtr ptr;
        ASSERT_EQ(0, brpc::Stream::Address(request_stream, &ptr));
        brpc::Stream* s = ptr.get();
        ASSERT_TRUE(s->_connected.load(butil::memory_order_acquire));
        brpc::Socket* host_socket = s->_host_socket;
        ASSERT_TRUE(host_socket != nullptr);
        host_socket->SetFailed();
    }

    usleep(100);
    butil::IOBuf out;
    out.append("test");
    ASSERT_EQ(EINVAL, brpc::StreamWrite(request_stream, out));
    while (!handler.stopped()) {
        usleep(100);
    }
    ASSERT_TRUE(handler.failed());
    ASSERT_EQ(0, handler.idle_times());
    ASSERT_EQ(0, handler._expected_next_value);
}

TEST_F(StreamingRpcTest, failed_when_rst) {
    OrderedInputHandler handler;
    brpc::StreamOptions opt;
    opt.handler = &handler;
    opt.messages_in_batch = 100;
    brpc::Server server;
    MyServiceWithStream service(opt);
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(9007, nullptr));
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init("127.0.0.1:9007", nullptr));
    brpc::Controller cntl;
    brpc::StreamId request_stream;
    brpc::StreamOptions request_stream_options;
    request_stream_options.max_buf_size = 0;
    ASSERT_EQ(0, StreamCreate(&request_stream, cntl, &request_stream_options));
    brpc::ScopedStream stream_guard(request_stream);
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText() << " request_stream=" << request_stream;
    const int N = 10000;
    for (int i = 0; i < N; ++i) {
        int network = htonl(i);
        butil::IOBuf out;
        out.append(&network, sizeof(network));
        ASSERT_EQ(0, brpc::StreamWrite(request_stream, out)) << "i=" << i;
    }

    while (handler._expected_next_value != N) {
        usleep(100);
    }
    {
        brpc::StreamUniquePtr ptr;
        ASSERT_EQ(0, brpc::Stream::Address(request_stream, &ptr));
        brpc::Stream* s = ptr.get();
        ASSERT_TRUE(s->_connected.load(butil::memory_order_acquire));
        ASSERT_TRUE(s->_host_socket != nullptr);
        brpc::policy::SendStreamRst(s->_host_socket,
                                    s->_remote_settings.stream_id());
    }
    // ASSERT_EQ(0, brpc::StreamClose(request_stream));
    server.Stop(0);
    server.Join();
    while (!handler.stopped() && !handler.failed()) {
        usleep(100);
    }
    ASSERT_TRUE(handler.failed());
    ASSERT_EQ(0, handler.idle_times());
    ASSERT_EQ(N, handler._expected_next_value);
}

TEST_F(StreamingRpcTest, idle_timeout) {
    HandlerControl hc;
    hc.block = true;
    OrderedInputHandler handler(&hc);
    brpc::StreamOptions opt;
    opt.handler = &handler;
    opt.idle_timeout_ms = 2;
    const int N = 10000;
    opt.max_buf_size = sizeof(uint32_t) *  N;
    brpc::Server server;
    MyServiceWithStream service(opt);
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(9007, nullptr));
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init("127.0.0.1:9007", nullptr));
    brpc::Controller cntl;
    brpc::StreamId request_stream;
    brpc::StreamOptions request_stream_options;
    request_stream_options.max_buf_size = sizeof(uint32_t) * N;
    ASSERT_EQ(0, StreamCreate(&request_stream, cntl, &request_stream_options));
    brpc::ScopedStream stream_guard(request_stream);
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText() << " request_stream=" << request_stream;
    usleep(10 * 1000 + 800);
    ASSERT_EQ(0, brpc::StreamClose(request_stream));
    while (!handler.stopped()) {
        usleep(100);
    }
    ASSERT_FALSE(handler.failed());
//    ASSERT_TRUE(handler.idle_times() >= 4 && handler.idle_times() <= 6)
//               << handler.idle_times();
    ASSERT_EQ(0, handler._expected_next_value);
}

class PingPongHandler : public brpc::StreamInputHandler {
public:
    int on_received_messages(brpc::StreamId id,
                             butil::IOBuf *const messages[],
                             size_t size) override {
        if (size != 1) {
            LOG(INFO) << "size=" << size;
            _error = true;
            return 0;
        }
        for (size_t i = 0; i < size; ++i) {
            CHECK(messages[i]->length() == sizeof(int));
            int network = 0;
            messages[i]->cutn(&network, sizeof(int));
            if ((int)ntohl(network) != _expected_next_value) {
                _error = true;
            }
            int send_back = ntohl(network) + 1;
            _expected_next_value = send_back + 1;
            butil::IOBuf out;
            network = htonl(send_back);
            out.append(&network, sizeof(network));
            // don't care the return value
            brpc::StreamWrite(id, out);
        }
        return 0;
    }

    void on_idle_timeout(brpc::StreamId /*id*/) override {
        ++_idle_times;
    }

    void on_closed(brpc::StreamId /*id*/) override {
        ASSERT_FALSE(_stopped);
        _stopped = true;
    }


    void on_failed(brpc::StreamId id, int error_code,
                   const std::string& /*error_text*/) override {
        ASSERT_FALSE(_failed);
        ASSERT_NE(0, error_code);
        _failed = true;
    }

    bool error() const { return _error; }
    bool failed() const { return _failed; }
    bool stopped() const { return _stopped; }
    int idle_times() const { return _idle_times; }
private:
    int _expected_next_value{0};
    bool _error{false};
    bool _failed{false};
    bool _stopped{false};
    int _idle_times{0};
};

TEST_F(StreamingRpcTest, ping_pong) {
    PingPongHandler resh;
    brpc::StreamOptions opt;
    opt.handler = &resh;
    const int N = 10000;
    opt.max_buf_size = sizeof(uint32_t) *  N;
    brpc::Server server;
    MyServiceWithStream service(opt);
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(9007, nullptr));
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init("127.0.0.1:9007", nullptr));
    brpc::Controller cntl;
    brpc::StreamId request_stream;
    brpc::StreamOptions request_stream_options;
    PingPongHandler reqh;
    reqh._expected_next_value = 1;
    request_stream_options.handler = &reqh;
    request_stream_options.max_buf_size = sizeof(uint32_t) * N;
    ASSERT_EQ(0, StreamCreate(&request_stream, cntl, &request_stream_options));
    brpc::ScopedStream stream_guard(request_stream);
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText() << " request_stream=" << request_stream;
    int send = 0;
    butil::IOBuf out;
    out.append(&send, sizeof(send));
    ASSERT_EQ(0, brpc::StreamWrite(request_stream, out));
    usleep(10 * 1000);
    ASSERT_EQ(0, brpc::StreamClose(request_stream));
    while (!resh.stopped() || !reqh.stopped()) {
        usleep(100);
    }
    ASSERT_FALSE(resh.error());
    ASSERT_FALSE(reqh.error());
    ASSERT_EQ(0, resh.idle_times());
    ASSERT_EQ(0, reqh.idle_times());
}

class SendNAfterAcceptStream : public AfterAcceptStream {
public:
    explicit SendNAfterAcceptStream(int n)
        : _n(n) {}
    void action(brpc::StreamId s) {
        for (int i = 0; i < _n; ++i) {
            int network = htonl(i);
            butil::IOBuf out;
            out.append(&network, sizeof(network));
            ASSERT_EQ(0, brpc::StreamWrite(s, out)) << "i=" << i;
        }
    }
private:
    int _n;
};

TEST_F(StreamingRpcTest, server_send_data_before_run_done) {
    const int N = 10000;
    SendNAfterAcceptStream after_accept(N);
    brpc::StreamOptions opt;
    opt.max_buf_size = -1;
    brpc::Server server;
    MyServiceWithStream service(opt, &after_accept);
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(9007, nullptr));
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init("127.0.0.1:9007", nullptr));
    OrderedInputHandler handler;
    brpc::StreamOptions request_stream_options;
    request_stream_options.handler = &handler;
    brpc::StreamId request_stream;
    brpc::Controller cntl;
    ASSERT_EQ(0, StreamCreate(&request_stream, cntl, &request_stream_options));
    brpc::ScopedStream stream_guard(request_stream);
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText() << " request_stream=" << request_stream;
    // wait flushing all the pending messages
    while (handler._expected_next_value != N) {
        usleep(100);
    }
    ASSERT_EQ(0, brpc::StreamClose(request_stream));
    while (!handler.stopped()) {
        usleep(100);
    }
    ASSERT_FALSE(handler.failed());
    ASSERT_EQ(0, handler.idle_times());
}

TEST_F(StreamingRpcTest, segment_stream_data_automatically) {
    GFLAGS_NAMESPACE::SetCommandLineOption("stream_write_max_segment_size", "1");
    OrderedInputHandler handler;
    brpc::StreamOptions opt;
    opt.handler = &handler;
    opt.messages_in_batch = 100;
    brpc::Server server;
    MyServiceWithStream service(opt);
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(9007, nullptr));
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init("127.0.0.1:9007", nullptr));
    brpc::Controller cntl;
    brpc::StreamId request_stream;
    brpc::StreamOptions request_stream_options;
    ASSERT_EQ(0, StreamCreate(&request_stream, cntl, &request_stream_options));
    brpc::ScopedStream stream_guard(request_stream);
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText() << " request_stream=" << request_stream;
    const int N = 1000;
    for (int i = 0; i < N; ++i) {
        int network = htonl(i);
        butil::IOBuf out;
        out.append(&network, sizeof(network));
        ASSERT_EQ(0, brpc::StreamWrite(request_stream, out)) << "i=" << i;
    }

    brpc::SocketUniquePtr host_socket_ptr;
    {
        brpc::StreamUniquePtr ptr;
        ASSERT_EQ(0, brpc::Stream::Address(request_stream, &ptr));
        ASSERT_TRUE(ptr->_connected.load(butil::memory_order_acquire));
        brpc::Socket* host_socket = ptr->_host_socket;
        ASSERT_TRUE(host_socket != nullptr);
        host_socket->ReAddress(&host_socket_ptr);
    }

    ASSERT_EQ(0, brpc::StreamClose(request_stream));
    server.Stop(0);
    server.Join();
    while (!handler.stopped()) {
        usleep(100);
    }
    const int64_t now_ms = butil::cpuwide_time_ms();
    host_socket_ptr->UpdateStatsEverySecond(now_ms);
    brpc::SocketStat stat;
    host_socket_ptr->GetStat(&stat);
    // A whole message (with all its segments) is now written to the host socket
    // in a single wait-free Socket::Write, so the number of host-socket messages
    // no longer reflects the number of stream frames. Heavy segmentation still
    // shows up as extra on-wire bytes: each 1-byte segment carries a full STRM
    // frame header + meta, so out_size_m is far larger than the raw payload.
    ASSERT_LT(N * sizeof(N), stat.out_size_m);
    ASSERT_FALSE(handler.failed());
    ASSERT_EQ(0, handler.idle_times());
    ASSERT_EQ(N, handler._expected_next_value);
    GFLAGS_NAMESPACE::SetCommandLineOption("stream_write_max_segment_size", "536870912");
}

TEST_F(StreamingRpcTest, create_request_stream_twice_on_same_controller_returns_error) {
    brpc::Controller cntl;

    brpc::StreamId first_stream = brpc::INVALID_STREAM_ID;
    ASSERT_EQ(0, brpc::StreamCreate(&first_stream, cntl, nullptr));
    brpc::ScopedStream stream_guard(first_stream);

    brpc::StreamId second_stream = brpc::INVALID_STREAM_ID;
    ASSERT_EQ(-1, brpc::StreamCreate(&second_stream, cntl, nullptr));
    ASSERT_EQ(brpc::INVALID_STREAM_ID, second_stream);
}

// Handler that tracks per-stream reception so a single handler instance can be
// shared by all streams created in one batch (StreamCreate uses the same
// StreamOptions, thus the same handler, for every stream).
class MultiStreamHandler : public brpc::StreamInputHandler {
public:
    int on_received_messages(brpc::StreamId id,
                             butil::IOBuf* const messages[],
                             size_t size) override {
        std::unique_lock<bthread::Mutex> lck(_mu);
        for (size_t i = 0; i < size; ++i) {
            if (messages[i]->length() != sizeof(int)) {
                _error = true;
                continue;
            }
            int network = 0;
            messages[i]->cutn(&network, sizeof(int));
            const int value = (int)ntohl(network);
            // Each stream should receive a strictly increasing sequence 0..N-1.
            if (value != _expected[id]) {
                _error = true;
            }
            ++_expected[id];
            ++_received[id];
        }
        return 0;
    }

    void on_idle_timeout(brpc::StreamId /*id*/) override {}

    void on_closed(brpc::StreamId id) override {
        std::unique_lock<bthread::Mutex> lck(_mu);
        ++_closed[id];
    }

    void on_failed(brpc::StreamId /*id*/, int /*error_code*/,
                   const std::string& /*error_text*/) override {
        std::unique_lock<bthread::Mutex> lck(_mu);
        _failed = true;
    }

    size_t received(brpc::StreamId id) {
        std::unique_lock<bthread::Mutex> lck(_mu);
        return _received[id];
    }
    size_t closed(brpc::StreamId id) {
        std::unique_lock<bthread::Mutex> lck(_mu);
        return _closed[id];
    }
    size_t total_received() {
        std::unique_lock<bthread::Mutex> lck(_mu);
        size_t sum = 0;
        for (const auto& kv : _received) {
            sum += kv.second;
        }
        return sum;
    }
    size_t num_streams() {
        std::unique_lock<bthread::Mutex> lck(_mu);
        return _received.size();
    }
    bool error() {
        std::unique_lock<bthread::Mutex> lck(_mu);
        return _error;
    }
    bool failed() {
        std::unique_lock<bthread::Mutex> lck(_mu);
        return _failed;
    }

private:
    bthread::Mutex _mu;
    std::unordered_map<brpc::StreamId, int> _expected;
    std::unordered_map<brpc::StreamId, size_t> _received;
    std::unordered_map<brpc::StreamId, size_t> _closed;
    bool _error{false};
    bool _failed{false};
};

// Server that accepts a batch of streams and sends N ordered ints on every
// accepted stream, including the extra streams.
class MyServiceWithExtraStream : public test::EchoService {
public:
    MyServiceWithExtraStream(const brpc::StreamOptions& options,
                             size_t stream_count, int n)
        : _options(options), _stream_count(stream_count), _n(n) {}

    void Echo(::google::protobuf::RpcController* controller,
              const ::test::EchoRequest* request,
              ::test::EchoResponse* response,
              ::google::protobuf::Closure* done) override {
        brpc::ClosureGuard done_guard(done);
        brpc::Controller* cntl = static_cast<brpc::Controller*>(controller);
        response->set_message(request->message());

        brpc::StreamIds response_streams;
        ASSERT_EQ(0, brpc::StreamAccept(response_streams, *cntl, &_options));
        ASSERT_EQ(_stream_count, response_streams.size());

        // Send ordered ints on each accepted stream.
        for (size_t s = 0; s < response_streams.size(); ++s) {
            for (int i = 0; i < _n; ++i) {
                int network = htonl(i);
                butil::IOBuf out;
                out.append(&network, sizeof(network));
                ASSERT_EQ(0, brpc::StreamWrite(response_streams[s], out))
                    << "stream_index=" << s << " i=" << i;
            }
        }
    }

private:
    brpc::StreamOptions _options;
    size_t _stream_count;
    int _n;
};

class MyServiceWithMismatchedExtraStreamIds : public test::EchoService {
public:
    MyServiceWithMismatchedExtraStreamIds(size_t stream_count, int adjustment)
        : _stream_count(stream_count), _adjustment(adjustment) {}

    void Echo(::google::protobuf::RpcController* controller,
              const ::test::EchoRequest* request,
              ::test::EchoResponse* response,
              ::google::protobuf::Closure* done) override {
        brpc::ClosureGuard done_guard(done);
        brpc::Controller* cntl = static_cast<brpc::Controller*>(controller);
        response->set_message(request->message());

        brpc::ControllerPrivateAccessor accessor(cntl);
        brpc::StreamSettings* settings = accessor.remote_stream_settings();
        if (_adjustment < 0) {
            settings->mutable_extra_stream_ids()->RemoveLast();
        } else {
            settings->add_extra_stream_ids(settings->extra_stream_ids(0));
        }

        ASSERT_EQ(0, brpc::StreamAccept(response_streams, *cntl, nullptr));
        ASSERT_EQ((int)_stream_count + _adjustment,
                  (int)response_streams.size());
    }

    brpc::StreamIds response_streams;

private:
    size_t _stream_count;
    int _adjustment;
};

class MyServiceWithStreamCountLimit : public test::EchoService {
public:
    void Echo(::google::protobuf::RpcController* controller,
              const ::test::EchoRequest* request,
              ::test::EchoResponse* response,
              ::google::protobuf::Closure* done) override {
        brpc::ClosureGuard done_guard(done);
        brpc::Controller* cntl = static_cast<brpc::Controller*>(controller);
        response->set_message(request->message());

        response_streams.clear();
        accept_result.store(
            brpc::StreamAccept(response_streams, *cntl, nullptr),
            std::memory_order_release);
        accepted_streams.store(
            response_streams.size(), std::memory_order_release);
    }

    std::atomic<int> accept_result{0};
    std::atomic<size_t> accepted_streams{0};
    brpc::StreamIds response_streams;
};

TEST_F(StreamingRpcTest, limit_streams_accepted_per_request) {
    std::string old_stream_limit;
    ASSERT_TRUE(GFLAGS_NAMESPACE::GetCommandLineOption(
        "stream_max_streams_per_request", &old_stream_limit));
    BRPC_SCOPE_EXIT {
        GFLAGS_NAMESPACE::SetCommandLineOption(
            "stream_max_streams_per_request", old_stream_limit.c_str());
    };
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "stream_max_streams_per_request", "2").empty());

    brpc::Server server;
    MyServiceWithStreamCountLimit service;
    ASSERT_EQ(0, server.AddService(
        &service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));

    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init(server.listen_address(), nullptr));

    for (size_t stream_count : {2u, 3u, 2u}) {
        brpc::Controller cntl;
        brpc::StreamIds request_streams;
        ASSERT_EQ(0, brpc::StreamCreate(
            request_streams, stream_count, cntl, nullptr));
        ASSERT_EQ(stream_count, request_streams.size());

        test::EchoService_Stub stub(&channel);
        stub.Echo(&cntl, &request, &response, nullptr);
        if (stream_count == 2) {
            ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
            ASSERT_EQ(0, service.accept_result.load(
                             std::memory_order_acquire));
            ASSERT_EQ(stream_count, service.accepted_streams.load(
                                        std::memory_order_acquire));
        } else {
            ASSERT_TRUE(cntl.Failed());
            ASSERT_EQ(brpc::EREQUEST, cntl.ErrorCode());
            ASSERT_NE(std::string::npos, cntl.ErrorText().find(
                                             "stream_max_streams_per_request"));
            ASSERT_EQ(-1, service.accept_result.load(
                              std::memory_order_acquire));
            ASSERT_EQ(0u, service.accepted_streams.load(
                              std::memory_order_acquire));
        }

        for (brpc::StreamId stream_id : service.response_streams) {
            ASSERT_EQ(0, brpc::StreamClose(stream_id));
        }
        for (brpc::StreamId stream_id : request_streams) {
            ASSERT_EQ(0, brpc::StreamClose(stream_id));
        }
    }

    server.Stop(0);
    server.Join();
}

TEST_F(StreamingRpcTest, reject_mismatched_returned_stream_identifiers) {
    const size_t STREAM_COUNT = 3;

    for (int adjustment : {-1, 1}) {
        brpc::Server server;
        MyServiceWithMismatchedExtraStreamIds service(STREAM_COUNT, adjustment);
        ASSERT_EQ(0, server.AddService(
            &service, brpc::SERVER_DOESNT_OWN_SERVICE));
        ASSERT_EQ(0, server.Start(0, nullptr));

        brpc::Channel channel;
        ASSERT_EQ(0, channel.Init(server.listen_address(), nullptr));

        brpc::Controller cntl;
        brpc::StreamIds request_streams;
        ASSERT_EQ(0, brpc::StreamCreate(request_streams, STREAM_COUNT, cntl,
                                        nullptr));
        ASSERT_EQ(STREAM_COUNT, request_streams.size());

        test::EchoService_Stub stub(&channel);
        stub.Echo(&cntl, &request, &response, nullptr);
        ASSERT_TRUE(cntl.Failed());
        ASSERT_EQ(brpc::ERESPONSE, cntl.ErrorCode());
        const std::string expected_error =
            "extra_stream_ids, expected " + std::to_string(STREAM_COUNT - 1);
        ASSERT_NE(std::string::npos,
                  cntl.ErrorText().find(expected_error));

        for (brpc::StreamId stream_id : request_streams) {
            brpc::StreamUniquePtr stream;
            ASSERT_NE(0, brpc::Stream::Address(stream_id, &stream));
        }
        for (brpc::StreamId stream_id : service.response_streams) {
            ASSERT_EQ(0, brpc::StreamClose(stream_id));
        }

        server.Stop(0);
        server.Join();
    }
}

TEST_F(StreamingRpcTest, batch_create_extra_stream) {
    const size_t STREAM_COUNT = 3;  // 1 first stream + 2 extra streams
    const int N = 1000;

    MultiStreamHandler handler;

    brpc::StreamOptions server_stream_opt;
    server_stream_opt.max_buf_size = -1;

    brpc::Server server;
    MyServiceWithExtraStream service(server_stream_opt, STREAM_COUNT, N);
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(9007, nullptr));

    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init("127.0.0.1:9007", nullptr));

    brpc::Controller cntl;
    brpc::StreamOptions client_stream_opt;
    client_stream_opt.handler = &handler;
    brpc::StreamIds request_streams;
    ASSERT_EQ(0, brpc::StreamCreate(request_streams, STREAM_COUNT, cntl,
                                    &client_stream_opt));
    ASSERT_EQ(STREAM_COUNT, request_streams.size());

    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    // Every stream, including the extra streams, must end up connected with a valid host_socket.
    for (size_t i = 0; i < request_streams.size(); ++i) {
        const brpc::StreamId sid = request_streams[i];
        ASSERT_TRUE(WaitForTrue([sid]() {
            brpc::StreamUniquePtr ptr;
            if (brpc::Stream::Address(sid, &ptr) != 0) {
                return false;
            }
            brpc::Stream* s = ptr.get();
            return s->_host_socket != nullptr &&
                   s->_connected.load(butil::memory_order_acquire);
        }, 5000)) << "stream_index=" << i;
    }

    // Every stream (first + extra) should receive all N ordered messages.
    for (size_t i = 0; i < request_streams.size(); ++i) {
        const brpc::StreamId sid = request_streams[i];
        ASSERT_TRUE(WaitForTrue([&handler, sid, N]() {
            return handler.received(sid) >= N;
        }, 5000))
            << "stream_index=" << i << " received=" << handler.received(sid);
        ASSERT_EQ(N, handler.received(sid)) << "stream_index=" << i;
    }
    ASSERT_FALSE(handler.error());
    ASSERT_FALSE(handler.failed());

    for (auto sid : request_streams) {
        brpc::StreamClose(sid);
    }
    server.Stop(0);
    server.Join();

    // Wait for on_closed() of every stream so the handler outlives the
    // asynchronous consumer bthreads.
    for (size_t i = 0; i < request_streams.size(); ++i) {
        const brpc::StreamId sid = request_streams[i];
        ASSERT_TRUE(WaitForTrue([&handler, sid]() {
            return handler.closed(sid) >= 1;
        }, 2000));
    }
}

// Regression test for extra streams that only carry *upstream* data: the server
// accepts the batch of streams but never sends anything downstream, so the
// client's extra streams can NOT obtain their host_socket via Stream::OnReceived.
// This forces Controller::HandleStreamConnection to set the extra streams'
// host_socket itself. If it (incorrectly) sets host_socket on the first stream
// instead (s->SetHostSocket, which is a no-op because the first stream's
// host_socket was already set while receiving the RPC response),
// Stream::SetConnected() CHECK-fails on every extra stream here.
TEST_F(StreamingRpcTest, batch_create_extra_stream_upstream_only) {
    const size_t STREAM_COUNT = 3;  // 1 first stream + 2 extra streams
    const int N = 1000;

    MultiStreamHandler server_handler;

    brpc::StreamOptions server_stream_opt;
    server_stream_opt.handler = &server_handler;  // receive upstream data
    server_stream_opt.max_buf_size = 0;

    brpc::Server server;
    // n = 0: server never sends downstream data on any accepted stream.
    MyServiceWithExtraStream service(server_stream_opt, STREAM_COUNT, 0);
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(9007, nullptr));

    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init("127.0.0.1:9007", nullptr));

    brpc::Controller cntl;
    // No downstream handler is needed on the client side.
    brpc::StreamOptions client_stream_opt;
    client_stream_opt.max_buf_size = -1;
    brpc::StreamIds request_streams;
    ASSERT_EQ(0, brpc::StreamCreate(request_streams, STREAM_COUNT, cntl,
                                    &client_stream_opt));
    ASSERT_EQ(STREAM_COUNT, request_streams.size());

    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    // Without any downstream data, extra streams have no chance to get their
    // host_socket set via OnReceived. They must still become connected, which
    // only holds if HandleStreamConnection sets host_socket on the extra
    // streams themselves.
    for (size_t i = 0; i < request_streams.size(); ++i) {
        const brpc::StreamId sid = request_streams[i];
        ASSERT_TRUE(WaitForTrue([sid]() {
            brpc::StreamUniquePtr ptr;
            if (brpc::Stream::Address(sid, &ptr) != 0) {
                return false;
            }
            brpc::Stream* s = ptr.get();
            return s->_host_socket != nullptr &&
                   s->_connected.load(butil::memory_order_acquire);
        }, 5000)) << "stream_index=" << i;
    }

    // Push ordered ints upstream on every stream (first + extra).
    for (size_t i = 0; i < request_streams.size(); ++i) {
        for (int j = 0; j < N; ++j) {
            int network = htonl(j);
            butil::IOBuf out;
            out.append(&network, sizeof(network));
            ASSERT_EQ(0, brpc::StreamWrite(request_streams[i], out))
                << "stream_index=" << i << " j=" << j;
        }
    }

    // The server must receive all N ordered messages on each of the accepted
    // streams (kStreamCount streams in total). Server-side stream ids are not
    // known here, so verify the aggregate.
    const size_t TOTAL = STREAM_COUNT * N;
    ASSERT_TRUE(WaitForTrue([&server_handler, TOTAL]() {
        return server_handler.total_received() >= TOTAL;
    }, 5000)) << "total_received=" << server_handler.total_received();
    ASSERT_EQ(TOTAL, server_handler.total_received());
    ASSERT_EQ(STREAM_COUNT, server_handler.num_streams());
    ASSERT_FALSE(server_handler.error());
    ASSERT_FALSE(server_handler.failed());

    for (auto sid : request_streams) {
        brpc::StreamClose(sid);
    }
    server.Stop(0);
    server.Join();
}

TEST_F(StreamingRpcTest, unconsumed_bytes_reclaimed_on_stream_close) {
    GFLAGS_NAMESPACE::SetCommandLineOption(
        "socket_max_streams_unconsumed_bytes", "10485760");
    BRPC_SCOPE_EXIT {
        GFLAGS_NAMESPACE::SetCommandLineOption(
            "socket_max_streams_unconsumed_bytes", "0");
    };

    class BlockingHandler : public brpc::StreamInputHandler {
    public:
        BlockingHandler() : blocked(true) {}

        int on_received_messages(brpc::StreamId,
                                 butil::IOBuf* const[], size_t) override {
            while (blocked.load(std::memory_order_acquire)) {
                usleep(100);
            }
            return 0;
        }
        void on_idle_timeout(brpc::StreamId) override {}
        void on_closed(brpc::StreamId) override {}

        std::atomic<bool> blocked;
    } handler;

    brpc::StreamOptions opt;
    opt.handler = &handler;
    opt.max_buf_size = 1024 * 1024;

    brpc::Server server;
    MyServiceWithStream service(opt);
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(9007, nullptr));

    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init("127.0.0.1:9007", nullptr));

    brpc::Controller cntl;
    brpc::StreamId request_stream;
    brpc::StreamOptions request_stream_options;
    request_stream_options.max_buf_size = 1024 * 1024;
    ASSERT_EQ(0, StreamCreate(&request_stream, cntl, &request_stream_options));
    brpc::ScopedStream stream_guard(request_stream);

    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    brpc::SocketUniquePtr host_socket;
    {
        brpc::StreamUniquePtr ptr;
        ASSERT_EQ(0, brpc::Stream::Address(request_stream, &ptr));
        ASSERT_TRUE(ptr->_connected.load(butil::memory_order_acquire));
        ASSERT_TRUE(ptr->_host_socket != nullptr);
        ptr->_host_socket->ReAddress(&host_socket);
    }
    int64_t baseline = host_socket->_total_streams_unconsumed_size.load(
        butil::memory_order_relaxed);

    size_t write_size = 100 * 1024;
    butil::IOBuf out;
    out.append(std::string(write_size, 'x'));
    ASSERT_EQ(0, brpc::StreamWrite(request_stream, out));
    ASSERT_TRUE(WaitForTrue([&]() {
        return host_socket->_total_streams_unconsumed_size.load(
            butil::memory_order_relaxed) >= baseline + static_cast<int64_t>(write_size);
    }, 2000));

    ASSERT_EQ(0, brpc::StreamClose(request_stream));
    ASSERT_TRUE(WaitForTrue([&]() {
        return host_socket->_total_streams_unconsumed_size.load(
            butil::memory_order_relaxed) == baseline;
    }, 2000));

    handler.blocked.store(false, std::memory_order_release);
    server.Stop(0);
    server.Join();
}
