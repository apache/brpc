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

// Date: Sun Jul 13 15:04:18 CST 2014

#include <atomic>
#include <cstddef>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <butil/build_config.h> // OS_MACOSX
#if defined(OS_MACOSX)
#include <sys/event.h>
#endif
#include <gtest/gtest.h>
#include <gflags/gflags.h>
#include <google/protobuf/text_format.h>
#include <unistd.h>
#include <butil/strings/string_number_conversions.h>
#include <brpc/policy/http_rpc_protocol.h>
#include <butil/base64.h>
#include "brpc/http_method.h"
#include "brpc/global.h"
#include "brpc/grpc.h"
#include "butil/iobuf.h"
#include "butil/logging.h"
#include "butil/sys_byteorder.h"
#include "butil/files/scoped_file.h"
#include "butil/fd_guard.h"
#include "butil/fd_utility.h"
#include "butil/file_util.h"
#include "brpc/socket.h"
#include "brpc/acceptor.h"
#include "brpc/server.h"
#include "brpc/channel.h"
#include "brpc/policy/most_common_message.h"
#include "echo.pb.h"
#include "brpc/policy/http_rpc_protocol.h"
#include "brpc/policy/http2_rpc_protocol.h"
#include "json2pb/pb_to_json.h"
#include "json2pb/json_to_pb.h"
#include "brpc/details/method_status.h"
#include "brpc/rpc_dump.h"
#include "bthread/unstable.h"

namespace brpc {
DECLARE_bool(rpc_dump);
DECLARE_string(rpc_dump_dir);
DECLARE_int32(rpc_dump_max_requests_in_one_file);
DECLARE_bool(allow_chunked_length);
DECLARE_int32(max_connection_pool_size);
DECLARE_uint64(max_body_size);
DECLARE_int64(socket_max_unwritten_bytes);
DECLARE_uint32(http_max_header_count);
DECLARE_uint32(http_max_query_count);
extern bvar::CollectorSpeedLimit g_rpc_dump_sl;
namespace policy {
DECLARE_int64(h2_max_pending_data_bytes);
DECLARE_uint32(h2_max_continuation_frames);
DECLARE_uint32(h2_max_settings_per_frame);
DECLARE_uint32(h2_max_control_frames_per_sec);
DECLARE_uint32(h2_max_control_frames_burst);
DECLARE_uint32(h2_max_interim_responses);
}
}

int main(int argc, char* argv[]) {
    testing::InitGoogleTest(&argc, argv);
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true);
    if (GFLAGS_NAMESPACE::SetCommandLineOption("socket_max_unwritten_bytes", "2000000").empty()) {
        std::cerr << "Fail to set -socket_max_unwritten_bytes" << std::endl;
        return -1;
    }
    if (GFLAGS_NAMESPACE::SetCommandLineOption("crash_on_fatal_log", "true").empty()) {
        std::cerr << "Fail to set -crash_on_fatal_log" << std::endl;
        return -1;
    }
    return RUN_ALL_TESTS();
}

namespace {

static const std::string EXP_REQUEST = "hello";
static const std::string EXP_RESPONSE = "world";
static const std::string EXP_RESPONSE_CONTENT_LENGTH = "1024";
static const std::string EXP_RESPONSE_TRANSFER_ENCODING = "chunked";

static bool WaitReadable(int fd, int timeout_ms) {
    pollfd pfd = {fd, POLLIN, 0};
    int rc;
    do {
        rc = ::poll(&pfd, 1, timeout_ms);
    } while (rc < 0 && errno == EINTR);
    return rc > 0;
}

static bool ReadHttpRequestHeaders(int fd, int timeout_ms) {
    std::string req;
    char buf[1024];
    while (req.find("\r\n\r\n") == std::string::npos) {
        if (!WaitReadable(fd, timeout_ms)) {
            return false;
        }
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n <= 0) {
            return false;
        }
        req.append(buf, n);
    }
    return true;
}

static bool WriteAll(int fd, const std::string& data) {
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n <= 0) {
            return false;
        }
        off += n;
    }
    return true;
}

static const std::string MOCK_CREDENTIAL = "mock credential";
static const std::string MOCK_USER = "mock user";

class MyAuthenticator : public brpc::Authenticator {
public:
    MyAuthenticator() {}

    int GenerateCredential(std::string* auth_str) const {
        *auth_str = MOCK_CREDENTIAL;
        return 0;
    }

    int VerifyCredential(const std::string& auth_str,
                         const butil::EndPoint&,
                         brpc::AuthContext* ctx) const {
        EXPECT_EQ(MOCK_CREDENTIAL, auth_str);
        ctx->set_user(MOCK_USER);
        return 0;
    }
};

class MyEchoService : public ::test::EchoService {
public:
    void Echo(::google::protobuf::RpcController* cntl_base,
              const ::test::EchoRequest* req,
              ::test::EchoResponse* res,
              ::google::protobuf::Closure* done) {
        brpc::ClosureGuard done_guard(done);
        brpc::Controller* cntl =
            static_cast<brpc::Controller*>(cntl_base);
        const std::string* sleep_ms_str =
            cntl->http_request().uri().GetQuery("sleep_ms");
        if (sleep_ms_str) {
            bthread_usleep(strtol(sleep_ms_str->data(), nullptr, 10) * 1000);
        }
        res->set_message(EXP_RESPONSE);
    }
};

class HttpTest : public ::testing::Test{
protected:
    HttpTest() {
        EXPECT_EQ(0, _server.AddBuiltinServices());
        EXPECT_EQ(0, _server.AddService(
            &_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
        // Hack: Regard `_server' as running 
        _server._status = brpc::Server::RUNNING;
        _server._options.auth = &_auth;
        if (!_server._options.rpc_pb_message_factory) {
            _server._options.rpc_pb_message_factory = new brpc::DefaultRpcPBMessageFactory();
        }

        EXPECT_EQ(0, pipe(_pipe_fds));

        brpc::SocketId id;
        brpc::SocketOptions options;
        options.fd = _pipe_fds[1];
        EXPECT_EQ(0, brpc::Socket::Create(options, &id));
        EXPECT_EQ(0, brpc::Socket::Address(id, &_socket));

        brpc::SocketOptions h2_client_options;
        h2_client_options.user = brpc::get_client_side_messenger();
        h2_client_options.fd = _pipe_fds[1];
        EXPECT_EQ(0, brpc::Socket::Create(h2_client_options, &id));
        EXPECT_EQ(0, brpc::Socket::Address(id, &_h2_client_sock));
    };

    virtual ~HttpTest() {};
    virtual void SetUp() {};
    virtual void TearDown() {};

    void VerifyMessage(brpc::InputMessageBase* msg, bool expect) {
        if (msg->_socket == nullptr) {
            _socket->ReAddress(&msg->_socket);
        }
        msg->_arg = &_server;
        EXPECT_EQ(expect, brpc::policy::VerifyHttpRequest(msg));
    }

    void VerifyMessageFromLocalPort(brpc::InputMessageBase* msg,
                                    bool expect,
                                    int local_port) {
        brpc::SocketId id;
        brpc::SocketOptions options;
        options.fd = dup(_pipe_fds[1]);
        EXPECT_GE(options.fd, 0);
        options.local_side = butil::EndPoint(butil::my_ip(), local_port);
        EXPECT_EQ(0, brpc::Socket::Create(options, &id));

        brpc::SocketUniquePtr socket;
        EXPECT_EQ(0, brpc::Socket::Address(id, &socket));
        socket->ReAddress(&msg->_socket);
        msg->_arg = &_server;
        EXPECT_EQ(expect, brpc::policy::VerifyHttpRequest(msg));
    }

    void ProcessMessage(void (*process)(brpc::InputMessageBase*),
                        brpc::InputMessageBase* msg, bool set_eof) {
        if (msg->_socket == nullptr) {
            _socket->ReAddress(&msg->_socket);
        }
        msg->_arg = &_server;
        _socket->PostponeEOF();
        if (set_eof) {
            _socket->SetEOF();
        }
        (*process)(msg);
    }

    brpc::policy::HttpContext* MakePostRequestMessage(const std::string& path) {
        brpc::policy::HttpContext* msg = new brpc::policy::HttpContext(false);
        msg->header().uri().set_path(path);
        msg->header().set_content_type("application/json");
        msg->header().set_method(brpc::HTTP_METHOD_POST);

        test::EchoRequest req;
        req.set_message(EXP_REQUEST);
        butil::IOBufAsZeroCopyOutputStream req_stream(&msg->body());
        EXPECT_TRUE(json2pb::ProtoMessageToJson(req, &req_stream, nullptr));
        return msg;
    }

    brpc::policy::HttpContext* MakePostProtoJsonRequestMessage(const std::string& path) {
        brpc::policy::HttpContext* msg = new brpc::policy::HttpContext(false);
        msg->header().uri().set_path(path);
        msg->header().set_content_type("application/proto-json");
        msg->header().set_method(brpc::HTTP_METHOD_POST);

        test::EchoRequest req;
        req.set_message(EXP_REQUEST);
        butil::IOBufAsZeroCopyOutputStream req_stream(&msg->body());
        json2pb::Pb2ProtoJsonOptions options;
        std::string error;
        EXPECT_TRUE(json2pb::ProtoMessageToProtoJson(req, &req_stream, options, &error)) << error;
        return msg;
    }

    brpc::policy::HttpContext* MakePostProtoTextRequestMessage(
        const std::string& path) {
        brpc::policy::HttpContext* msg = new brpc::policy::HttpContext(false);
        msg->header().uri().set_path(path);
        msg->header().set_content_type("application/proto-text");
        msg->header().set_method(brpc::HTTP_METHOD_POST);

        test::EchoRequest req;
        req.set_message(EXP_REQUEST);
        butil::IOBufAsZeroCopyOutputStream req_stream(&msg->body());
        EXPECT_TRUE(google::protobuf::TextFormat::Print(req, &req_stream));
        return msg;
    }

    brpc::policy::HttpContext* MakeGetRequestMessage(const std::string& path) {
        brpc::policy::HttpContext* msg = new brpc::policy::HttpContext(false);
        msg->header().uri().set_path(path);
        msg->header().set_method(brpc::HTTP_METHOD_GET);
        return msg;
    }

    void InitHttpPooledChannel(brpc::Channel* channel,
                               const butil::EndPoint& ep,
                               const std::string& connection_group) {
        brpc::ChannelOptions options;
        options.protocol = brpc::PROTOCOL_HTTP;
        options.connection_type = brpc::CONNECTION_TYPE_POOLED;
        options.connection_group = connection_group;
        options.max_retry = 0;
        ASSERT_EQ(0, channel->Init(ep, &options));
    }

    void CallVersion(brpc::Channel* channel, brpc::Controller* cntl) {
        cntl->http_request().uri() = "/status";
        cntl->http_request().set_method(brpc::HTTP_METHOD_GET);
        channel->CallMethod(nullptr, cntl, nullptr, nullptr, nullptr);
    }

    void CallHttpEcho(brpc::Channel* channel, brpc::Controller* cntl) {
        test::EchoRequest req;
        test::EchoResponse res;
        req.set_message(EXP_REQUEST);
        cntl->http_request().uri() = "/EchoService/Echo";
        cntl->http_request().set_method(brpc::HTTP_METHOD_POST);
        cntl->http_request().set_content_type("application/json");
        channel->CallMethod(nullptr, cntl, &req, &res, nullptr);
    }


    brpc::policy::HttpContext* MakeResponseMessage(int code) {
        brpc::policy::HttpContext* msg = new brpc::policy::HttpContext(false);
        msg->header().set_status_code(code);
        msg->header().set_content_type("application/json");
        
        test::EchoResponse res;
        res.set_message(EXP_RESPONSE);
        butil::IOBufAsZeroCopyOutputStream res_stream(&msg->body());
        EXPECT_TRUE(json2pb::ProtoMessageToJson(res, &res_stream, nullptr));
        return msg;
    }

    void CheckResponseCode(bool expect_empty, int expect_code) {
        int bytes_in_pipe = 0;
        ioctl(_pipe_fds[0], FIONREAD, &bytes_in_pipe);
        if (expect_empty) {
            EXPECT_EQ(0, bytes_in_pipe);
            return;
        }

        EXPECT_GT(bytes_in_pipe, 0);
        butil::IOPortal buf;
        EXPECT_EQ((ssize_t)bytes_in_pipe,
                  buf.append_from_file_descriptor(_pipe_fds[0], 1024));
        brpc::ParseResult pr =
                brpc::policy::ParseHttpMessage(&buf, _socket.get(), false, nullptr);
        EXPECT_EQ(brpc::PARSE_OK, pr.error());
        brpc::policy::HttpContext* msg =
            static_cast<brpc::policy::HttpContext*>(pr.message());

        EXPECT_EQ(expect_code, msg->header().status_code());
        msg->Destroy();
    }

    void MakeH2EchoRequestBuf(butil::IOBuf* out, brpc::Controller* cntl, int* h2_stream_id) {
        butil::IOBuf request_buf;
        test::EchoRequest req;
        req.set_message(EXP_REQUEST);
        cntl->http_request().set_method(brpc::HTTP_METHOD_POST);
        brpc::policy::SerializeHttpRequest(&request_buf, cntl, &req);
        ASSERT_FALSE(cntl->Failed());
        brpc::policy::H2UnsentRequest* h2_req = brpc::policy::H2UnsentRequest::New(cntl);
        cntl->_current_call.stream_user_data = h2_req;
        brpc::SocketMessage* socket_message = nullptr;
        brpc::policy::PackH2Request(nullptr, &socket_message, cntl->call_id().value,
                                    nullptr, cntl, request_buf, nullptr);
        butil::Status st = socket_message->AppendAndDestroySelf(out, _h2_client_sock.get());
        ASSERT_TRUE(st.ok());
        *h2_stream_id = h2_req->_stream_id;
    }

    void MakeH2EchoResponseBuf(butil::IOBuf* out, int h2_stream_id) {
        brpc::policy::H2Context* srv_ctx =
            static_cast<brpc::policy::H2Context*>(_socket->parsing_context());
        if (srv_ctx == NULL) {
            srv_ctx = new brpc::policy::H2Context(_socket.get(), &_server);
            ASSERT_EQ(0, srv_ctx->Init());
            _socket->initialize_parsing_context(&srv_ctx);
        }
        if (srv_ctx->FindStream(h2_stream_id) == NULL) {
            brpc::policy::H2StreamContext* srv_sctx =
                new brpc::policy::H2StreamContext(false);
            srv_sctx->Init(srv_ctx, h2_stream_id);
            srv_sctx->_remote_ended = true;
            ASSERT_EQ(0, srv_ctx->TryToInsertStream(h2_stream_id, srv_sctx));
        }

        brpc::Controller cntl;
        test::EchoResponse res;
        res.set_message(EXP_RESPONSE);
        cntl.http_request().set_content_type("application/proto");
        {
            butil::IOBufAsZeroCopyOutputStream wrapper(&cntl.response_attachment());
            EXPECT_TRUE(res.SerializeToZeroCopyStream(&wrapper));
        }
        brpc::policy::H2UnsentResponse* h2_res = brpc::policy::H2UnsentResponse::New(&cntl, h2_stream_id, false /*is grpc*/);
        butil::Status st = h2_res->AppendAndDestroySelf(out, _socket.get());
        ASSERT_TRUE(st.ok());
    }

    int _pipe_fds[2];
    brpc::SocketUniquePtr _socket;
    brpc::SocketUniquePtr _h2_client_sock;
    brpc::Server _server;

    MyEchoService _svc;
    MyAuthenticator _auth;
};

TEST_F(HttpTest, reject_oversized_http_body) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_max_body_size = 4;
    butil::IOBuf buf;
    buf.append("POST / HTTP/1.1\r\nContent-Length: 5\r\n\r\nhello");

    brpc::ParseResult result =
        brpc::policy::ParseHttpMessage(&buf, _socket.get(), false, nullptr);
    EXPECT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, result.error());
    int bytes_in_pipe = 0;
    ASSERT_EQ(0, ioctl(_pipe_fds[0], FIONREAD, &bytes_in_pipe));
    ASSERT_GT(bytes_in_pipe, 0);
    butil::IOPortal response;
    ASSERT_EQ(bytes_in_pipe,
              response.append_from_file_descriptor(_pipe_fds[0], bytes_in_pipe));
    EXPECT_NE(std::string::npos, response.to_string().find(" 413 "));
}

TEST_F(HttpTest, reject_oversized_chunked_http_body) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_max_body_size = 4;
    butil::IOBuf buf;
    buf.append("POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
               "3\r\nabc\r\n2\r\nde\r\n0\r\n\r\n");

    brpc::ParseResult result =
        brpc::policy::ParseHttpMessage(&buf, _socket.get(), false, nullptr);
    EXPECT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, result.error());
    int bytes_in_pipe = 0;
    ASSERT_EQ(0, ioctl(_pipe_fds[0], FIONREAD, &bytes_in_pipe));
    ASSERT_GT(bytes_in_pipe, 0);
    butil::IOPortal response;
    ASSERT_EQ(bytes_in_pipe,
              response.append_from_file_descriptor(_pipe_fds[0], bytes_in_pipe));
    EXPECT_NE(std::string::npos, response.to_string().find(" 413 "));
}

TEST_F(HttpTest, indenting_ostream) {
    std::ostringstream os1;
    brpc::IndentingOStream is1(os1, 2);
    brpc::IndentingOStream is2(is1, 2);
    os1 << "begin1\nhello" << std::endl << "world\nend1" << std::endl;
    is1 << "begin2\nhello" << std::endl << "world\nend2" << std::endl;
    is2 << "begin3\nhello" << std::endl << "world\nend3" << std::endl;
    ASSERT_EQ(
    "begin1\nhello\nworld\nend1\nbegin2\n  hello\n  world\n  end2\n"
    "  begin3\n    hello\n    world\n    end3\n",
    os1.str());
}

TEST_F(HttpTest, parse_http_address) {
    const std::string EXP_HOSTNAME = "www.baidu.com:9876";
    butil::EndPoint EXP_ENDPOINT;
    {
        std::string url = "https://" + EXP_HOSTNAME;
        EXPECT_TRUE(brpc::policy::ParseHttpServerAddress(&EXP_ENDPOINT, url.c_str()));
    }
    {
        butil::EndPoint ep;
        std::string url = "http://" +
                          std::string(endpoint2str(EXP_ENDPOINT).c_str());
        EXPECT_TRUE(brpc::policy::ParseHttpServerAddress(&ep, url.c_str()));
        EXPECT_EQ(EXP_ENDPOINT, ep);
    }
    {
        butil::EndPoint ep;
        std::string url = "https://" +
            std::string(butil::ip2str(EXP_ENDPOINT.ip).c_str());
        EXPECT_TRUE(brpc::policy::ParseHttpServerAddress(&ep, url.c_str()));
        EXPECT_EQ(EXP_ENDPOINT.ip, ep.ip);
        EXPECT_EQ(443, ep.port);
    }
    {
        butil::EndPoint ep;
        EXPECT_FALSE(brpc::policy::ParseHttpServerAddress(&ep, "invalid_url"));
    }
    {
        butil::EndPoint ep;
        EXPECT_FALSE(brpc::policy::ParseHttpServerAddress(
            &ep, "https://no.such.machine:9090"));
    }
}

TEST_F(HttpTest, verify_request) {
    {
        brpc::policy::HttpContext* msg =
            MakePostRequestMessage("/EchoService/Echo");
        VerifyMessage(msg, false);
        msg->Destroy();
    }
    {
        brpc::policy::HttpContext* msg = MakeGetRequestMessage("/status");
        VerifyMessage(msg, false);
        msg->Destroy();
    }
    {
        brpc::policy::HttpContext* msg = MakeGetRequestMessage("/status");
        msg->header().SetHeader("Authorization", MOCK_CREDENTIAL);
        VerifyMessage(msg, true);
        msg->Destroy();
    }
    {
        brpc::policy::HttpContext* msg =
                MakePostRequestMessage("/EchoService/Echo");
        _socket->SetFailed();
        VerifyMessage(msg, false);
        msg->Destroy();
    }
    {
        brpc::policy::HttpContext* msg =
            MakePostProtoJsonRequestMessage("/EchoService/Echo");
        VerifyMessage(msg, false);
        msg->Destroy();
    }
    {
        brpc::policy::HttpContext* msg =
                MakePostProtoTextRequestMessage("/EchoService/Echo");
        VerifyMessage(msg, false);
        msg->Destroy();
    }
}

TEST_F(HttpTest, verify_builtin_request_on_internal_port) {
    _server._options.internal_port = 9527;
    {
        brpc::policy::HttpContext* msg = MakeGetRequestMessage("/status");
        VerifyMessage(msg, false);
        msg->Destroy();
    }
    {
        brpc::policy::HttpContext* msg = MakeGetRequestMessage("/status");
        VerifyMessageFromLocalPort(msg, true, _server._options.internal_port);
        msg->Destroy();
    }
}

TEST_F(HttpTest, builtin_auth_policy_on_public_and_internal_port) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_max_connection_pool_size = 1;

    butil::EndPoint ep;
    ASSERT_EQ(0, str2endpoint("127.0.0.1:0", &ep));

    brpc::Server server;
    MyEchoService svc;
    MyAuthenticator auth;
    brpc::ServerOptions options;
    options.auth = &auth;
    ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));

    butil::EndPoint internal_ep = ep;
    {
        // Reserve both ports on the server's address at the same time so the
        // kernel cannot reuse the internal port for the public listener.
        butil::fd_guard public_fd(tcp_listen(ep));
        ASSERT_GE(public_fd, 0);
        butil::fd_guard internal_fd(tcp_listen(internal_ep));
        ASSERT_GE(internal_fd, 0);
        ASSERT_EQ(0, butil::get_local_side(public_fd, &ep));
        ASSERT_EQ(0, butil::get_local_side(internal_fd, &internal_ep));
        ASSERT_NE(ep.port, internal_ep.port);
    }
    options.internal_port = internal_ep.port;
    ASSERT_EQ(0, server.Start(ep, &options));
    ep = server.listen_address();

    {
        brpc::Channel chan;
        brpc::ChannelOptions copt;
        copt.protocol = brpc::PROTOCOL_HTTP;
        copt.max_retry = 0;
        ASSERT_EQ(0, chan.Init(ep, &copt));

        brpc::Controller cntl;
        cntl.http_request().uri() = "/status";
        cntl.http_request().set_method(brpc::HTTP_METHOD_GET);
        chan.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_TRUE(cntl.Failed());
        ASSERT_EQ(brpc::EHTTP, cntl.ErrorCode()) << cntl.ErrorText();
        ASSERT_EQ(brpc::HTTP_STATUS_FORBIDDEN, cntl.http_response().status_code());
    }

    {
        brpc::Channel chan;
        brpc::ChannelOptions copt;
        copt.protocol = brpc::PROTOCOL_HTTP;
        copt.max_retry = 0;
        ASSERT_EQ(0, chan.Init(internal_ep, &copt));

        brpc::Controller cntl;
        cntl.http_request().uri() = "/status";
        cntl.http_request().set_method(brpc::HTTP_METHOD_GET);
        chan.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_EQ(brpc::HTTP_STATUS_OK, cntl.http_response().status_code());
    }

    {
        const std::string connection_group = "builtin-auth-policy";
        brpc::Channel builtin_channel;
        brpc::Channel protected_channel;
        brpc::ChannelOptions copt;
        copt.protocol = brpc::PROTOCOL_HTTP;
        copt.connection_type = brpc::CONNECTION_TYPE_POOLED;
        copt.connection_group = connection_group;
        copt.max_retry = 0;
        ASSERT_EQ(0, builtin_channel.Init(ep, &copt));
        ASSERT_EQ(0, protected_channel.Init(ep, &copt));

        brpc::Controller builtin_cntl;
        CallVersion(&builtin_channel, &builtin_cntl);
        ASSERT_TRUE(builtin_cntl.Failed());
        ASSERT_EQ(brpc::EHTTP, builtin_cntl.ErrorCode()) << builtin_cntl.ErrorText();
        ASSERT_EQ(brpc::HTTP_STATUS_FORBIDDEN, builtin_cntl.http_response().status_code());

        brpc::Controller protected_cntl;
        CallHttpEcho(&protected_channel, &protected_cntl);
        ASSERT_TRUE(protected_cntl.Failed());
    }

    {
        // A builtin request is exempted from authentication on internal_port
        // and its verdict latches the whole connection, so the exemption would
        // carry over to whatever is sent next on that very connection. Only
        // builtin services are served there, which keeps the latch harmless.
        const std::string connection_group = "builtin-auth-policy-internal";
        brpc::Channel builtin_channel;
        brpc::Channel protected_channel;
        brpc::ChannelOptions copt;
        copt.protocol = brpc::PROTOCOL_HTTP;
        copt.connection_type = brpc::CONNECTION_TYPE_POOLED;
        copt.connection_group = connection_group;
        copt.max_retry = 0;
        ASSERT_EQ(0, builtin_channel.Init(internal_ep, &copt));
        ASSERT_EQ(0, protected_channel.Init(internal_ep, &copt));

        brpc::Controller builtin_cntl;
        CallVersion(&builtin_channel, &builtin_cntl);
        ASSERT_FALSE(builtin_cntl.Failed()) << builtin_cntl.ErrorText();
        ASSERT_EQ(brpc::HTTP_STATUS_OK, builtin_cntl.http_response().status_code());

        brpc::Controller protected_cntl;
        CallHttpEcho(&protected_channel, &protected_cntl);
        ASSERT_TRUE(protected_cntl.Failed());
        ASSERT_EQ(brpc::EHTTP, protected_cntl.ErrorCode()) << protected_cntl.ErrorText();
        ASSERT_EQ(brpc::HTTP_STATUS_FORBIDDEN,
                  protected_cntl.http_response().status_code());
    }

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

TEST_F(HttpTest, process_request_failed_socket) {
    brpc::policy::HttpContext* msg = MakePostRequestMessage("/EchoService/Echo");
    _socket->SetFailed();
    ProcessMessage(brpc::policy::ProcessHttpRequest, msg, false);
    ASSERT_EQ(0ll, _server._nerror_bvar.get_value());
    CheckResponseCode(true, 0);
}

TEST_F(HttpTest, reject_get_to_pb_services_with_required_fields) {
    brpc::policy::HttpContext* msg = MakeGetRequestMessage("/EchoService/Echo");
    _server._status = brpc::Server::RUNNING;
    ProcessMessage(brpc::policy::ProcessHttpRequest, msg, false);
    ASSERT_EQ(0ll, _server._nerror_bvar.get_value());
    const brpc::Server::MethodProperty* mp =
        _server.FindMethodPropertyByFullName("test.EchoService.Echo");
    ASSERT_TRUE(mp);
    ASSERT_TRUE(mp->status);
    ASSERT_EQ(1ll, mp->status->_nerror_bvar.get_value());
    CheckResponseCode(false, brpc::HTTP_STATUS_BAD_REQUEST);
}

TEST_F(HttpTest, process_request_logoff) {
    brpc::policy::HttpContext* msg = MakePostRequestMessage("/EchoService/Echo");
    _server._status = brpc::Server::READY;
    ProcessMessage(brpc::policy::ProcessHttpRequest, msg, false);
    ASSERT_EQ(1ll, _server._nerror_bvar.get_value());
    CheckResponseCode(false, brpc::HTTP_STATUS_SERVICE_UNAVAILABLE);
}

TEST_F(HttpTest, process_request_wrong_method) {
    brpc::policy::HttpContext* msg = MakePostRequestMessage("/NO_SUCH_METHOD");
    ProcessMessage(brpc::policy::ProcessHttpRequest, msg, false);
    ASSERT_EQ(1ll, _server._nerror_bvar.get_value());
    CheckResponseCode(false, brpc::HTTP_STATUS_NOT_FOUND);
}

TEST_F(HttpTest, grpc_response_status_validation) {
    const std::string invalid[] = {
        "", "invalid", "0junk", "+0", "-0", "-1", " 0", "0 ",
        "4294967296",
        "18446744073709551616", std::string(1000, '9'),
        std::string("0\0junk", 6),
    };
    auto check = [this](const std::string& status, int expected_error) {
        SCOPED_TRACE(status);
        brpc::Controller cntl;
        auto* msg = new brpc::policy::H2StreamContext(false);
        msg->set_correlation_id(cntl.call_id().value);
        msg->header().set_status_code(brpc::HTTP_STATUS_OK);
        msg->header().set_content_type("application/grpc");
        msg->header().SetHeader("grpc-status", status);
        // gRPC prefix for an empty, uncompressed message.
        const char prefix[5] = {};
        msg->body().append(prefix, sizeof(prefix));
        ProcessMessage(brpc::policy::ProcessHttpResponse, msg, false);
        EXPECT_EQ(expected_error, cntl.ErrorCode()) << cntl.ErrorText();
    };
    for (const auto& status : invalid) {
        check(status, brpc::ERESPONSE);
    }
    check("000", 0);
    check("17", brpc::GrpcStatusToErrorCode(brpc::GRPC_UNKNOWN));
    check("256", brpc::GrpcStatusToErrorCode(brpc::GRPC_UNKNOWN));
    for (int code = brpc::GRPC_OK; code < brpc::GRPC_MAX; ++code) {
        check(std::to_string(code),
              brpc::GrpcStatusToErrorCode(static_cast<brpc::GrpcStatus>(code)));
    }
}

TEST_F(HttpTest, process_response_after_eof) {
    test::EchoResponse res;
    brpc::Controller cntl;
    cntl._response = &res;
    brpc::policy::HttpContext* msg =
            MakeResponseMessage(brpc::HTTP_STATUS_OK);
    _socket->set_correlation_id(cntl.call_id().value);
    ProcessMessage(brpc::policy::ProcessHttpResponse, msg, true);
    ASSERT_EQ(EXP_RESPONSE, res.message());
    ASSERT_TRUE(_socket->Failed());
}

TEST_F(HttpTest, process_response_error_code) {
    {
        brpc::Controller cntl;
        _socket->set_correlation_id(cntl.call_id().value);
        brpc::policy::HttpContext* msg =
                MakeResponseMessage(brpc::HTTP_STATUS_CONTINUE);
        ProcessMessage(brpc::policy::ProcessHttpResponse, msg, false);
        ASSERT_EQ(brpc::EHTTP, cntl.ErrorCode());
        ASSERT_EQ(brpc::HTTP_STATUS_CONTINUE, cntl.http_response().status_code());
    }
    {
        brpc::Controller cntl;
        _socket->set_correlation_id(cntl.call_id().value);
        brpc::policy::HttpContext* msg =
                MakeResponseMessage(brpc::HTTP_STATUS_TEMPORARY_REDIRECT);
        ProcessMessage(brpc::policy::ProcessHttpResponse, msg, false);
        ASSERT_EQ(brpc::EHTTP, cntl.ErrorCode());
        ASSERT_EQ(brpc::HTTP_STATUS_TEMPORARY_REDIRECT,
                  cntl.http_response().status_code());
    }
    {
        brpc::Controller cntl;
        _socket->set_correlation_id(cntl.call_id().value);
        brpc::policy::HttpContext* msg =
                MakeResponseMessage(brpc::HTTP_STATUS_BAD_REQUEST);
        ProcessMessage(brpc::policy::ProcessHttpResponse, msg, false);
        ASSERT_EQ(brpc::EHTTP, cntl.ErrorCode());
        ASSERT_EQ(brpc::HTTP_STATUS_BAD_REQUEST,
                  cntl.http_response().status_code());
    }
    {
        brpc::Controller cntl;
        _socket->set_correlation_id(cntl.call_id().value);
        brpc::policy::HttpContext* msg = MakeResponseMessage(12345);
        ProcessMessage(brpc::policy::ProcessHttpResponse, msg, false);
        ASSERT_EQ(brpc::EHTTP, cntl.ErrorCode());
        ASSERT_EQ(12345, cntl.http_response().status_code());
    }
}

TEST_F(HttpTest, parse_skips_interim_responses) {
    const std::string final_response =
        "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello";
    // Interim responses before the final response in the same read are
    // discarded so the final response is returned.
    {
        butil::IOBuf buf;
        buf.append("HTTP/1.1 100 Continue\r\n\r\n"
                   "HTTP/1.1 103 Early Hints\r\nLink: </style.css>\r\n\r\n");
        buf.append(final_response);
        brpc::ParseResult pr =
            brpc::policy::ParseHttpMessage(&buf, _h2_client_sock.get(), false, nullptr);
        ASSERT_EQ(brpc::PARSE_OK, pr.error());
        brpc::DestroyingPtr<brpc::policy::HttpContext> msg(
            static_cast<brpc::policy::HttpContext*>(pr.message()));
        ASSERT_EQ(brpc::HTTP_STATUS_OK, msg->header().status_code());
        ASSERT_EQ("hello", msg->body().to_string());
        ASSERT_TRUE(buf.empty());
    }
    // An interim response in its own read does not complete the message; the
    // final response in a later read does.
    {
        butil::IOBuf buf;
        buf.append("HTTP/1.1 100 Continue\r\n\r\n");
        brpc::ParseResult pr =
            brpc::policy::ParseHttpMessage(&buf, _h2_client_sock.get(), false, nullptr);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
        ASSERT_TRUE(buf.empty());
        buf.append(final_response);
        pr = brpc::policy::ParseHttpMessage(&buf, _h2_client_sock.get(), false, nullptr);
        ASSERT_EQ(brpc::PARSE_OK, pr.error());
        brpc::DestroyingPtr<brpc::policy::HttpContext> msg(
            static_cast<brpc::policy::HttpContext*>(pr.message()));
        ASSERT_EQ(brpc::HTTP_STATUS_OK, msg->header().status_code());
        ASSERT_EQ("hello", msg->body().to_string());
    }
    // 101 Switching Protocols switches away from HTTP instead of preceding
    // a final HTTP response; it must be rejected as fatal.
    {
        butil::IOBuf buf;
        buf.append("HTTP/1.1 101 Switching Protocols\r\n"
                   "Upgrade: websocket\r\n\r\n");
        buf.append(final_response);
        brpc::ParseResult pr =
            brpc::policy::ParseHttpMessage(&buf, _h2_client_sock.get(), false, nullptr);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ASSERT_EQ(nullptr, pr.message());
    }
}

TEST_F(HttpTest, pooled_http_ignores_interim_response) {
    butil::EndPoint ep(butil::IP_ANY, 0);
    butil::fd_guard listenfd(butil::tcp_listen(ep));
    ASSERT_GE(listenfd, 0);
    sockaddr_in addr;
    socklen_t addr_len = sizeof(addr);
    ASSERT_EQ(0, getsockname(listenfd, reinterpret_cast<sockaddr*>(&addr),
                             &addr_len));
    ep.port = ntohs(addr.sin_port);

    std::atomic<int> server_result(0);
    std::thread server_thread([&]() {
        if (!WaitReadable(listenfd, 3000)) {
            server_result.store(-1);
            return;
        }
        int fd = accept(listenfd, nullptr, nullptr);
        if (fd < 0) {
            server_result.store(-2);
            return;
        }
        butil::fd_guard fd_guard(fd);
        if (!ReadHttpRequestHeaders(fd, 3000)) {
            server_result.store(-3);
            return;
        }
        if (!WriteAll(fd, "HTTP/1.1 100 Continue\r\n\r\n")) {
            server_result.store(-4);
            return;
        }
        // Let the client act on the interim response before sending the
        // final one, so that a client that fails the RPC on 1xx returns the
        // desynchronized socket to the pool.
        ::usleep(20 * 1000);
        if (!WriteAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\none")) {
            server_result.store(-5);
            return;
        }
        if (!ReadHttpRequestHeaders(fd, 3000)) {
            server_result.store(-6);
            return;
        }
        if (!WriteAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\ntwo")) {
            server_result.store(-7);
            return;
        }
        server_result.store(1);
    });

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_HTTP;
    options.connection_type = brpc::CONNECTION_TYPE_POOLED;
    options.connection_group = "pooled-http-interim";
    options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(ep, &options));

    int error1 = 0;
    std::string body1;
    {
        brpc::Controller cntl;
        cntl.set_timeout_ms(2000);
        cntl.http_request().uri() = "/one";
        cntl.http_request().set_method(brpc::HTTP_METHOD_GET);
        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        error1 = cntl.ErrorCode();
        body1 = cntl.response_attachment().to_string();
    }
    int error2 = 0;
    std::string body2;
    {
        brpc::Controller cntl;
        cntl.set_timeout_ms(2000);
        cntl.http_request().uri() = "/two";
        cntl.http_request().set_method(brpc::HTTP_METHOD_GET);
        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        error2 = cntl.ErrorCode();
        body2 = cntl.response_attachment().to_string();
    }
    server_thread.join();
    ASSERT_EQ(1, server_result.load());
    ASSERT_EQ(0, error1);
    ASSERT_EQ("one", body1);
    ASSERT_EQ(0, error2);
    ASSERT_EQ("two", body2);
}

TEST_F(HttpTest, pooled_progressive_read_rejects_malformed_1xx) {
    butil::EndPoint ep(butil::IP_ANY, 0);
    butil::fd_guard listenfd(butil::tcp_listen(ep));
    ASSERT_GE(listenfd, 0);
    sockaddr_in addr;
    socklen_t addr_len = sizeof(addr);
    ASSERT_EQ(0, getsockname(listenfd, reinterpret_cast<sockaddr*>(&addr),
                             &addr_len));
    ep.port = ntohs(addr.sin_port);

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_HTTP;
    options.connection_type = brpc::CONNECTION_TYPE_POOLED;
    options.connection_group = "pooled-http-progressive-malformed-1xx";
    options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(ep, &options));
    // Use a separate connection group so the next RPC is served by a fresh
    // connection instead of any state left behind by the failed one.
    brpc::Channel channel2;
    options.connection_group = "pooled-http-progressive-malformed-1xx-next";
    ASSERT_EQ(0, channel2.Init(ep, &options));

    std::atomic<int> server_result(0);
    std::thread server_thread([&]() {
        if (!WaitReadable(listenfd, 3000)) {
            server_result.store(-1);
            return;
        }
        int fd = accept(listenfd, nullptr, nullptr);
        if (fd < 0) {
            server_result.store(-2);
            return;
        }
        {
            butil::fd_guard fd_guard(fd);
            if (!ReadHttpRequestHeaders(fd, 3000)) {
                server_result.store(-3);
                return;
            }
            // Send only the non-compliant 1xx headers. With progressive read
            // enabled the client must reject the message at the header stage
            // and close the connection without waiting for body bytes.
            if (!WriteAll(fd,
                          "HTTP/1.1 100 Continue\r\nContent-Length: 5\r\n\r\n")) {
                server_result.store(-4);
                return;
            }
            // The poisoned socket must not go back to the pool; the client
            // closes it once the RPC fails.
            if (!WaitReadable(fd, 3000)) {
                server_result.store(-5);
                return;
            }
            char buf[64];
            if (::read(fd, buf, sizeof(buf)) > 0) {
                server_result.store(-5);
                return;
            }
        }
        // Wait for a connection that sends the next RPC, skipping probe
        // connections (e.g. health checks) that close without a request.
        const int64_t deadline_us = butil::cpuwide_time_us() + 3000000;
        int fd2 = -1;
        while (fd2 < 0) {
            int64_t remain_us = deadline_us - butil::cpuwide_time_us();
            if (remain_us <= 0 ||
                !WaitReadable(listenfd, (int)(remain_us / 1000))) {
                server_result.store(-6);
                return;
            }
            int fd_candidate = accept(listenfd, nullptr, nullptr);
            if (fd_candidate < 0) {
                server_result.store(-7);
                return;
            }
            butil::fd_guard candidate_guard(fd_candidate);
            std::string req;
            bool closed_without_data = false;
            while (req.find("\r\n\r\n") == std::string::npos) {
                remain_us = deadline_us - butil::cpuwide_time_us();
                if (remain_us <= 0 ||
                    !WaitReadable(fd_candidate, (int)(remain_us / 1000))) {
                    server_result.store(-8);
                    return;
                }
                char buf[1024];
                ssize_t n = ::read(fd_candidate, buf, sizeof(buf));
                if (n <= 0) {
                    closed_without_data = true;
                    break;
                }
                req.append(buf, n);
            }
            if (closed_without_data) {
                continue;
            }
            if (req.find("GET /two ") == std::string::npos) {
                server_result.store(-8);
                return;
            }
            fd2 = candidate_guard.release();
        }
        butil::fd_guard fd2_guard(fd2);
        if (!WriteAll(fd2, "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\ntwo")) {
            server_result.store(-9);
            return;
        }
        server_result.store(1);
    });

    {
        brpc::Controller cntl;
        cntl.response_will_be_read_progressively();
        cntl.set_timeout_ms(2000);
        cntl.http_request().uri() = "/one";
        cntl.http_request().set_method(brpc::HTTP_METHOD_GET);
        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        EXPECT_TRUE(cntl.Failed());
        EXPECT_NE(brpc::EHTTP, cntl.ErrorCode());
        EXPECT_NE(brpc::ERPCTIMEDOUT, cntl.ErrorCode());
    }
    {
        brpc::Controller cntl;
        cntl.set_timeout_ms(2000);
        cntl.http_request().uri() = "/two";
        cntl.http_request().set_method(brpc::HTTP_METHOD_GET);
        channel2.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
        EXPECT_EQ("two", cntl.response_attachment().to_string());
    }
    server_thread.join();
    ASSERT_EQ(1, server_result.load());
}

TEST_F(HttpTest, pooled_progressive_read_rejects_switching_protocols) {
    butil::EndPoint ep(butil::IP_ANY, 0);
    butil::fd_guard listenfd(butil::tcp_listen(ep));
    ASSERT_GE(listenfd, 0);
    sockaddr_in addr;
    socklen_t addr_len = sizeof(addr);
    ASSERT_EQ(0, getsockname(listenfd, reinterpret_cast<sockaddr*>(&addr),
                             &addr_len));
    ep.port = ntohs(addr.sin_port);

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_HTTP;
    options.connection_type = brpc::CONNECTION_TYPE_POOLED;
    options.connection_group = "pooled-http-progressive-101";
    options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(ep, &options));

    std::atomic<int> server_result(0);
    std::thread server_thread([&]() {
        if (!WaitReadable(listenfd, 3000)) {
            server_result.store(-1);
            return;
        }
        int fd = accept(listenfd, nullptr, nullptr);
        if (fd < 0) {
            server_result.store(-2);
            return;
        }
        butil::fd_guard fd_guard(fd);
        if (!ReadHttpRequestHeaders(fd, 3000)) {
            server_result.store(-3);
            return;
        }
        // 101 is not an interim response and must stay fatal.
        if (!WriteAll(fd, "HTTP/1.1 101 Switching Protocols\r\n"
                          "Upgrade: websocket\r\n\r\n"
                          "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello")) {
            server_result.store(-4);
            return;
        }
        if (!WaitReadable(fd, 3000)) {
            server_result.store(-5);
            return;
        }
        char buf[64];
        server_result.store(::read(fd, buf, sizeof(buf)) > 0 ? -5 : 1);
    });

    brpc::Controller cntl;
    cntl.response_will_be_read_progressively();
    cntl.set_timeout_ms(2000);
    cntl.http_request().uri() = "/upgrade";
    cntl.http_request().set_method(brpc::HTTP_METHOD_GET);
    channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    EXPECT_TRUE(cntl.Failed());
    EXPECT_NE(brpc::EHTTP, cntl.ErrorCode());
    EXPECT_NE(brpc::ERPCTIMEDOUT, cntl.ErrorCode());
    server_thread.join();
    ASSERT_EQ(1, server_result.load());
}

TEST_F(HttpTest, pooled_http_rejects_switching_protocols) {
    butil::EndPoint ep(butil::IP_ANY, 0);
    butil::fd_guard listenfd(butil::tcp_listen(ep));
    ASSERT_GE(listenfd, 0);
    sockaddr_in addr;
    socklen_t addr_len = sizeof(addr);
    ASSERT_EQ(0, getsockname(listenfd, reinterpret_cast<sockaddr*>(&addr),
                             &addr_len));
    ep.port = ntohs(addr.sin_port);

    std::atomic<int> server_result(0);
    std::thread server_thread([&]() {
        if (!WaitReadable(listenfd, 3000)) {
            server_result.store(-1);
            return;
        }
        int fd = accept(listenfd, nullptr, nullptr);
        if (fd < 0) {
            server_result.store(-2);
            return;
        }
        butil::fd_guard fd_guard(fd);
        if (!ReadHttpRequestHeaders(fd, 3000)) {
            server_result.store(-3);
            return;
        }
        if (!WriteAll(fd, "HTTP/1.1 101 Switching Protocols\r\n"
                          "Upgrade: websocket\r\n\r\n"
                          "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello")) {
            server_result.store(-4);
            return;
        }
        if (!WaitReadable(fd, 3000)) {
            server_result.store(-5);
            return;
        }
        char buf[64];
        ssize_t n = ::read(fd, buf, sizeof(buf));
        server_result.store(n <= 0 ? 1 : -6);
    });

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_HTTP;
    options.connection_type = brpc::CONNECTION_TYPE_POOLED;
    options.connection_group = "pooled-http-101";
    options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(ep, &options));

    brpc::Controller cntl;
    cntl.set_timeout_ms(2000);
    cntl.http_request().uri() = "/upgrade";
    cntl.http_request().set_method(brpc::HTTP_METHOD_GET);
    channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_TRUE(cntl.Failed());
    server_thread.join();
    ASSERT_EQ(1, server_result.load());
}

TEST_F(HttpTest, progressive_read_closes_short_socket_after_interim_only) {
    butil::EndPoint ep(butil::IP_ANY, 0);
    butil::fd_guard listenfd(butil::tcp_listen(ep));
    ASSERT_GE(listenfd, 0);
    sockaddr_in addr;
    socklen_t addr_len = sizeof(addr);
    ASSERT_EQ(0, getsockname(listenfd, reinterpret_cast<sockaddr*>(&addr),
                             &addr_len));
    ep.port = ntohs(addr.sin_port);

    std::atomic<int> server_result(0);
    std::thread server_thread([&]() {
        if (!WaitReadable(listenfd, 3000)) {
            server_result.store(-1);
            return;
        }
        int fd = accept(listenfd, nullptr, nullptr);
        if (fd < 0) {
            server_result.store(-2);
            return;
        }
        butil::fd_guard fd_guard(fd);
        if (!ReadHttpRequestHeaders(fd, 3000)) {
            server_result.store(-3);
            return;
        }
        if (!WriteAll(fd, "HTTP/1.1 103 Early Hints\r\n\r\n")) {
            server_result.store(-4);
            return;
        }
        // The peer stays silent after the interim response. The client must
        // close the connection when the RPC ends before the final response.
        if (!WaitReadable(fd, 3000)) {
            server_result.store(-5);
            return;
        }
        char buf[64];
        ssize_t n = ::read(fd, buf, sizeof(buf));
        server_result.store(n <= 0 ? 1 : -6);
    });

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_HTTP;
    options.connection_type = brpc::CONNECTION_TYPE_SHORT;
    options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(ep, &options));

    brpc::Controller cntl;
    cntl.response_will_be_read_progressively();
    cntl.set_timeout_ms(100);
    cntl.http_request().uri() = "/only-interim";
    cntl.http_request().set_method(brpc::HTTP_METHOD_GET);
    channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(brpc::ERPCTIMEDOUT, cntl.ErrorCode());
    server_thread.join();
    ASSERT_EQ(1, server_result.load());
}

TEST_F(HttpTest, complete_flow) {
    butil::IOBuf request_buf;
    butil::IOBuf total_buf;
    brpc::Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    cntl._response = &res;
    cntl._connection_type = brpc::CONNECTION_TYPE_SHORT;
    cntl._method = test::EchoService::descriptor()->method(0);
    ASSERT_EQ(0, brpc::Socket::Address(_socket->id(), &cntl._current_call.sending_sock));

    // Send request
    req.set_message(EXP_REQUEST);
    brpc::policy::SerializeHttpRequest(&request_buf, &cntl, &req);
    ASSERT_FALSE(cntl.Failed());
    brpc::policy::PackHttpRequest(
        &total_buf, nullptr, cntl.call_id().value,
        cntl._method, &cntl, request_buf, &_auth);
    ASSERT_FALSE(cntl.Failed());

    // Verify and handle request
    brpc::ParseResult req_pr =
            brpc::policy::ParseHttpMessage(&total_buf, _socket.get(), false, nullptr);
    ASSERT_EQ(brpc::PARSE_OK, req_pr.error());
    brpc::InputMessageBase* req_msg = req_pr.message();
    VerifyMessage(req_msg, true);
    ProcessMessage(brpc::policy::ProcessHttpRequest, req_msg, false);

    // Read response from pipe
    butil::IOPortal response_buf;
    response_buf.append_from_file_descriptor(_pipe_fds[0], 1024);
    brpc::ParseResult res_pr =
            brpc::policy::ParseHttpMessage(&response_buf, _socket.get(), false, nullptr);
    ASSERT_EQ(brpc::PARSE_OK, res_pr.error());
    brpc::InputMessageBase* res_msg = res_pr.message();
    ProcessMessage(brpc::policy::ProcessHttpResponse, res_msg, false);

    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(EXP_RESPONSE, res.message());
}

TEST_F(HttpTest, chunked_uploading) {
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;

    // Send request via curl using chunked encoding
    const std::string req = "{\"message\":\"hello\"}";
    const std::string res_fname = "curl.out";
    std::string cmd;
    butil::string_printf(&cmd, "curl -X POST -d '%s' -H 'Transfer-Encoding:chunked' "
                        "-H 'Content-Type:application/json' -o %s "
                        "http://localhost:%d/EchoService/Echo",
                        req.c_str(), res_fname.c_str(), port);
    ASSERT_EQ(0, system(cmd.c_str()));

    // Check response
    const std::string exp_res = "{\"message\":\"world\"}";
    butil::ScopedFILE fp(res_fname.c_str(), "r");
    char buf[128];
    ASSERT_TRUE(fgets(buf, sizeof(buf), fp));
    EXPECT_EQ(exp_res, std::string(buf));
}

enum DonePlace {
    DONE_BEFORE_CREATE_PA = 0,
    DONE_AFTER_CREATE_PA_BEFORE_DESTROY_PA,
    DONE_AFTER_DESTROY_PA,
};
// For writing into PA.
const char PA_DATA[] = "abcdefghijklmnopqrstuvwxyz1234567890!@#$%^&*()_=-+";
const size_t PA_DATA_LEN = sizeof(PA_DATA) - 1/*not count the ending zero*/;

static void CopyPAPrefixedWithSeqNo(char* buf, uint64_t seq_no) {
    memcpy(buf, PA_DATA, PA_DATA_LEN);
    *(uint64_t*)buf = seq_no;
}

class DownloadServiceImpl : public ::test::DownloadService {
public:
    DownloadServiceImpl(DonePlace done_place = DONE_BEFORE_CREATE_PA,
                        size_t num_repeat = 1,
                        int write_interval_us = 0,
                        int initial_write_delay_us = 0)
        : _done_place(done_place)
        , _nrep(num_repeat)
        , _write_interval_us(write_interval_us)
        , _initial_write_delay_us(initial_write_delay_us)
        , _nwritten(0)
        , _ever_full(false)
        , _last_errno(0) {}
    
    void Download(::google::protobuf::RpcController* cntl_base,
                  const ::test::HttpRequest*,
                  ::test::HttpResponse*,
                  ::google::protobuf::Closure* done) {
        brpc::ClosureGuard done_guard(done);
        brpc::Controller* cntl =
            static_cast<brpc::Controller*>(cntl_base);
        cntl->http_response().set_content_type("text/plain");
        brpc::StopStyle stop_style = (_nrep == std::numeric_limits<size_t>::max() 
                ? brpc::FORCE_STOP : brpc::WAIT_FOR_STOP);
        butil::intrusive_ptr<brpc::ProgressiveAttachment> pa
            = cntl->CreateProgressiveAttachment(stop_style);
        if (pa == nullptr) {
            cntl->SetFailed("The socket was just failed");
            return;
        }
        if (_done_place == DONE_BEFORE_CREATE_PA) {
            done_guard.reset(nullptr);
        }
        if (_initial_write_delay_us > 0) {
            bthread_usleep(_initial_write_delay_us);
        }
        ASSERT_GT(PA_DATA_LEN, 8u);  // long enough to hold a 64-bit decimal.
        char buf[PA_DATA_LEN];
        for (size_t c = 0; c < _nrep;) {
            CopyPAPrefixedWithSeqNo(buf, c);
            if (pa->Write(buf, sizeof(buf)) != 0) {
                if (errno == brpc::EOVERCROWDED) {
                    LOG_EVERY_SECOND(INFO) << "full pa=" << pa.get();
                    _ever_full = true;
                    bthread_usleep(10000);
                    continue;
                } else {
                    _last_errno = errno;
                    break;
                }
            } else {
                _nwritten += PA_DATA_LEN;
                if (_write_interval_us > 0) {
                    bthread_usleep(_write_interval_us);
                }
            }
            ++c;
        }
        if (_done_place == DONE_AFTER_CREATE_PA_BEFORE_DESTROY_PA) {
            done_guard.reset(nullptr);
        }
        LOG(INFO) << "Destroy pa="  << pa.get();
        pa.reset(nullptr);
        if (_done_place == DONE_AFTER_DESTROY_PA) {
            done_guard.reset(nullptr);
        }
    }

    void DownloadFailed(::google::protobuf::RpcController* cntl_base,
                        const ::test::HttpRequest*,
                        ::test::HttpResponse*,
                        ::google::protobuf::Closure* done) {
        brpc::ClosureGuard done_guard(done);
        brpc::Controller* cntl =
            static_cast<brpc::Controller*>(cntl_base);
        cntl->http_response().set_content_type("text/plain");
        brpc::StopStyle stop_style = (_nrep == std::numeric_limits<size_t>::max() 
                ? brpc::FORCE_STOP : brpc::WAIT_FOR_STOP);
        butil::intrusive_ptr<brpc::ProgressiveAttachment> pa
            = cntl->CreateProgressiveAttachment(stop_style);
        if (pa == nullptr) {
            cntl->SetFailed("The socket was just failed");
            return;
        }
        char buf[PA_DATA_LEN];
        while (true) {
            if (pa->Write(buf, sizeof(buf)) != 0) {
                if (errno == brpc::EOVERCROWDED) {
                    LOG_EVERY_SECOND(INFO) << "full pa=" << pa.get();
                    bthread_usleep(10000);
                    continue;
                } else {
                    _last_errno = errno;
                    break;
                }
            }
            break;
        }
        // The remote client will not receive the data written to the
        // progressive attachment when the controller failed.
        cntl->SetFailed("Intentionally set controller failed");
        done_guard.reset(nullptr);
        
        // Return value of Write after controller has failed should
        // be less than zero.
        CHECK_LT(pa->Write(buf, sizeof(buf)), 0);
        CHECK_EQ(errno, ECANCELED);
    }
    
    void set_done_place(DonePlace done_place) { _done_place = done_place; }
    size_t written_bytes() const { return _nwritten; }
    bool ever_full() const { return _ever_full; }
    int last_errno() const { return _last_errno; }
    
private:
    DonePlace _done_place;
    size_t _nrep;
    int _write_interval_us;
    int _initial_write_delay_us;
    size_t _nwritten;
    bool _ever_full;
    int _last_errno;
};
    
TEST_F(HttpTest, read_chunked_response_normally) {
    brpc::Server server;
    DownloadServiceImpl svc;
    ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;

    for (int i = 0; i < 3; ++i) {
        svc.set_done_place((DonePlace)i);
        brpc::Channel channel;
        brpc::ChannelOptions options;
        options.protocol = brpc::PROTOCOL_HTTP;
        ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));
        brpc::Controller cntl;
        cntl.http_request().uri() = "/DownloadService/Download";
        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

        std::string expected(PA_DATA_LEN, 0);
        CopyPAPrefixedWithSeqNo(&expected[0], 0);
        ASSERT_EQ(expected, cntl.response_attachment());
    }
}

TEST_F(HttpTest, read_failed_chunked_response) {
    brpc::Server server;
    DownloadServiceImpl svc;
    ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_HTTP;
    ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));

    brpc::Controller cntl;
    cntl.http_request().uri() = "/DownloadService/DownloadFailed";
    cntl.response_will_be_read_progressively();
    channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    EXPECT_TRUE(cntl.response_attachment().empty());
    ASSERT_TRUE(cntl.Failed());
    ASSERT_NE(cntl.ErrorText().find("HTTP/1.1 500 Internal Server Error"),
              std::string::npos) << cntl.ErrorText();
    ASSERT_NE(cntl.ErrorText().find("Intentionally set controller failed"),
              std::string::npos) << cntl.ErrorText();
    ASSERT_EQ(0, svc.last_errno());
}

class ReadBody : public brpc::ProgressiveReader,
                 public brpc::SharedObject {
public:
    ReadBody()
        : _nread(0)
        , _ncount(0)
        , _destroyed(false) {
        butil::intrusive_ptr<ReadBody>(this).detach(); // ref
    }
                
    butil::Status OnReadOnePart(const void* data, size_t length) {
        _nread += length;
        while (length > 0) {
            size_t nappend = std::min(_buf.size() + length, PA_DATA_LEN) - _buf.size();
            _buf.append((const char*)data, nappend);
            data = (const char*)data + nappend;
            length -= nappend;
            if (_buf.size() >= PA_DATA_LEN) {
                EXPECT_EQ(PA_DATA_LEN, _buf.size());
                char expected[PA_DATA_LEN];
                CopyPAPrefixedWithSeqNo(expected, _ncount++);
                EXPECT_EQ(0, memcmp(expected, _buf.data(), PA_DATA_LEN))
                    << "ncount=" << _ncount;
                _buf.clear();
            }
        }
        return butil::Status::OK();
    }
    void OnEndOfMessage(const butil::Status& st) {
        butil::intrusive_ptr<ReadBody>(this, false); // deref
        ASSERT_LT(_buf.size(), PA_DATA_LEN);
        ASSERT_EQ(0, memcmp(_buf.data(), PA_DATA, _buf.size()));
        _destroyed = true;
        _destroying_st = st;
        LOG(INFO) << "Destroy ReadBody=" << this << ", " << st;
    }
    bool destroyed() const { return _destroyed; }
    const butil::Status& destroying_status() const { return _destroying_st; }
    size_t read_bytes() const { return _nread; }
private:
    std::string _buf;
    size_t _nread;
    size_t _ncount;
    bool _destroyed;
    butil::Status _destroying_st;
};

class TimeoutReadBody : public brpc::ProgressiveReader,
                        public brpc::SharedObject {
public:
    explicit TimeoutReadBody(int read_delay_us = 0, int read_error = 0)
        : _read_delay_us(read_delay_us)
        , _read_error(read_error)
        , _nread(0)
        , _nend(0)
        , _end_error(0) {
        butil::intrusive_ptr<TimeoutReadBody>(this).detach();
    }

    butil::Status OnReadOnePart(const void*, size_t length) override {
        if (_read_delay_us > 0) {
            bthread_usleep(_read_delay_us);
        }
        _nread.fetch_add(length);
        if (_read_error != 0) {
            return butil::Status(_read_error, "intended progressive read failure");
        }
        return butil::Status::OK();
    }

    void OnEndOfMessage(const butil::Status& status) override {
        _end_error.store(status.error_code());
        _nend.fetch_add(1);
        butil::intrusive_ptr<TimeoutReadBody>(this, false);
    }

    size_t read_bytes() const { return _nread.load(); }
    int end_count() const { return _nend.load(); }
    int end_error() const { return _end_error.load(); }

private:
    const int _read_delay_us;
    const int _read_error;
    std::atomic<size_t> _nread;
    std::atomic<int> _nend;
    std::atomic<int> _end_error;
};

#ifdef BUTIL_USE_ASAN
static const int GENERAL_DELAY_US = 1000000; // 1s
#else
static const int GENERAL_DELAY_US = 300000; // 0.3s
#endif

TEST_F(HttpTest, read_long_body_progressively) {
    DownloadServiceImpl svc(DONE_BEFORE_CREATE_PA,
                            std::numeric_limits<size_t>::max());
    butil::intrusive_ptr<ReadBody> reader;
    {
        brpc::Server server;
        ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));
        ASSERT_EQ(0, server.Start(0, nullptr));
        int port = server.listen_address().port;
        {
            brpc::Channel channel;
            brpc::ChannelOptions options;
            options.protocol = brpc::PROTOCOL_HTTP;
            ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));
            {
                brpc::Controller cntl;
                cntl.response_will_be_read_progressively();
                cntl.http_request().uri() = "/DownloadService/Download";
                channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
                ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
                ASSERT_TRUE(cntl.response_attachment().empty());
                reader.reset(new ReadBody);
                cntl.ReadProgressiveAttachmentBy(reader.get());
                size_t last_read = 0;
                for (size_t i = 0; i < 3; ++i) {
                    sleep(1);
                    size_t current_read = reader->read_bytes();
                    LOG(INFO) << "read=" << current_read - last_read
                              << " total=" << current_read;
                    last_read = current_read;
                }
                // Read something in past N seconds.
                ASSERT_GT(last_read, (size_t)100000);
            }
            // the socket still holds a ref.
            ASSERT_FALSE(reader->destroyed());
        }
        // Wait for recycling of the main socket.
        usleep(GENERAL_DELAY_US);
        // even if the main socket is recycled, the pooled socket for
        // receiving data is not affected.
        ASSERT_FALSE(reader->destroyed());
    }
    // Wait for close of the connection due to server's stopping.
    usleep(GENERAL_DELAY_US);
    ASSERT_TRUE(reader->destroyed());
    ASSERT_EQ(ECONNRESET, reader->destroying_status().error_code());
}

TEST_F(HttpTest, read_short_body_progressively) {
    butil::intrusive_ptr<ReadBody> reader;
    brpc::Server server;
    const int NREP = 10000;
    DownloadServiceImpl svc(DONE_BEFORE_CREATE_PA, NREP);
    ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;
    {
        brpc::Channel channel;
        brpc::ChannelOptions options;
        options.protocol = brpc::PROTOCOL_HTTP;
        ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));
        {
            brpc::Controller cntl;
            cntl.response_will_be_read_progressively();
            cntl.http_request().uri() = "/DownloadService/Download";
            channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
            ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
            ASSERT_TRUE(cntl.response_attachment().empty());
            reader.reset(new ReadBody);
            cntl.ReadProgressiveAttachmentBy(reader.get());
            size_t last_read = 0;
            for (size_t i = 0; i < 3; ++i) {
                sleep(1);
                size_t current_read = reader->read_bytes();
                LOG(INFO) << "read=" << current_read - last_read
                          << " total=" << current_read;
                last_read = current_read;
            }
            ASSERT_EQ(NREP * PA_DATA_LEN, svc.written_bytes());
            ASSERT_EQ(NREP * PA_DATA_LEN, last_read);
        }
        ASSERT_TRUE(reader->destroyed());
        ASSERT_EQ(0, reader->destroying_status().error_code());
    }
}

TEST_F(HttpTest, progressive_read_timeout_keeps_active_reader_alive) {
    DownloadServiceImpl svc(DONE_BEFORE_CREATE_PA, 8, 100000);
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_HTTP;
    ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));

    brpc::Controller cntl;
    cntl.response_will_be_read_progressively();
    cntl.set_progressive_read_timeout_ms(500);
    cntl.http_request().uri() = "/DownloadService/Download";
    channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    butil::intrusive_ptr<TimeoutReadBody> reader(new TimeoutReadBody);
    cntl.ReadProgressiveAttachmentBy(reader.get());
    for (int i = 0; i < 200 && reader->end_count() == 0; ++i) {
        bthread_usleep(10000);
    }
    ASSERT_EQ(1, reader->end_count());
    EXPECT_EQ(0, reader->end_error());
    EXPECT_EQ(8 * PA_DATA_LEN, reader->read_bytes());
}

TEST_F(HttpTest, progressive_read_timeout_closes_idle_http1_reader_once) {
    DownloadServiceImpl svc(DONE_BEFORE_CREATE_PA, 2, 300000);
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;

    butil::intrusive_ptr<TimeoutReadBody> reader(new TimeoutReadBody);
    {
        brpc::Channel channel;
        brpc::ChannelOptions options;
        options.protocol = brpc::PROTOCOL_HTTP;
        ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));
        {
            brpc::Controller cntl;
            cntl.response_will_be_read_progressively();
            cntl.set_progressive_read_timeout_ms(50);
            cntl.http_request().uri() = "/DownloadService/Download";
            channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
            ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
            cntl.ReadProgressiveAttachmentBy(reader.get());
            bthread_usleep(400000);
            EXPECT_EQ(0, reader->end_count());
        }
    }
    for (int i = 0; i < 100 && reader->end_count() == 0; ++i) {
        bthread_usleep(10000);
    }
    ASSERT_EQ(1, reader->end_count());
    EXPECT_EQ(brpc::EPROGREADTIMEOUT, reader->end_error());
    bthread_usleep(400000);
    EXPECT_EQ(1, reader->end_count());
}

TEST_F(HttpTest, progressive_read_timeout_before_first_body_part) {
    DownloadServiceImpl svc(DONE_BEFORE_CREATE_PA, 1, 0, 300000);
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;

    butil::intrusive_ptr<TimeoutReadBody> reader(new TimeoutReadBody);
    {
        brpc::Channel channel;
        brpc::ChannelOptions options;
        options.protocol = brpc::PROTOCOL_HTTP;
        ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));
        {
            brpc::Controller cntl;
            cntl.response_will_be_read_progressively();
            cntl.set_progressive_read_timeout_ms(50);
            cntl.http_request().uri() = "/DownloadService/Download";
            channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
            ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
            cntl.ReadProgressiveAttachmentBy(reader.get());
            bthread_usleep(400000);
            EXPECT_EQ(size_t(0), reader->read_bytes());
            EXPECT_EQ(0, reader->end_count());
        }
    }
    for (int i = 0; i < 100 && reader->end_count() == 0; ++i) {
        bthread_usleep(10000);
    }
    ASSERT_EQ(1, reader->end_count());
    EXPECT_EQ(brpc::EPROGREADTIMEOUT, reader->end_error());
}

TEST_F(HttpTest, progressive_read_timeout_ignores_slow_user_callback) {
    DownloadServiceImpl svc(DONE_BEFORE_CREATE_PA, 3, 50000);
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_HTTP;
    ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));

    brpc::Controller cntl;
    cntl.response_will_be_read_progressively();
    cntl.set_progressive_read_timeout_ms(50);
    cntl.http_request().uri() = "/DownloadService/Download";
    channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    butil::intrusive_ptr<TimeoutReadBody> reader(
        new TimeoutReadBody(200000));
    cntl.ReadProgressiveAttachmentBy(reader.get());
    for (int i = 0; i < 100 && reader->end_count() == 0; ++i) {
        bthread_usleep(10000);
    }
    ASSERT_EQ(1, reader->end_count());
    EXPECT_EQ(0, reader->end_error());
    EXPECT_EQ(3 * PA_DATA_LEN, reader->read_bytes());
}

TEST_F(HttpTest, progressive_read_timeout_preserves_reader_error) {
    DownloadServiceImpl svc(DONE_BEFORE_CREATE_PA, 10);
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_HTTP;
    ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));

    brpc::Controller cntl;
    cntl.response_will_be_read_progressively();
    cntl.set_progressive_read_timeout_ms(1000);
    cntl.http_request().uri() = "/DownloadService/Download";
    channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    butil::intrusive_ptr<TimeoutReadBody> reader(
        new TimeoutReadBody(0, EIO));
    cntl.ReadProgressiveAttachmentBy(reader.get());
    for (int i = 0; i < 100 && reader->end_count() == 0; ++i) {
        bthread_usleep(10000);
    }
    ASSERT_EQ(1, reader->end_count());
    EXPECT_EQ(EIO, reader->end_error());
}

TEST_F(HttpTest, progressive_read_timeout_rejects_http2) {
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_H2;
    ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));

    brpc::Controller cntl;
    cntl.response_will_be_read_progressively();
    cntl.set_progressive_read_timeout_ms(1000);
    cntl.http_request().uri() = "/EchoService/Echo";
    test::EchoRequest req;
    req.set_message(EXP_REQUEST);
    channel.CallMethod(nullptr, &cntl, &req, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    butil::intrusive_ptr<TimeoutReadBody> reader(new TimeoutReadBody);
    cntl.ReadProgressiveAttachmentBy(reader.get());
    ASSERT_EQ(1, reader->end_count());
    EXPECT_EQ(ENOTSUP, reader->end_error());
    EXPECT_EQ(size_t(0), reader->read_bytes());
}

TEST_F(HttpTest, read_progressively_after_cntl_destroys) {
    DownloadServiceImpl svc(DONE_BEFORE_CREATE_PA,
                            std::numeric_limits<size_t>::max());
    butil::intrusive_ptr<ReadBody> reader;
    {
        brpc::Server server;
        ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));
        ASSERT_EQ(0, server.Start(0, nullptr));
        int port = server.listen_address().port;
        {
            brpc::Channel channel;
            brpc::ChannelOptions options;
            options.protocol = brpc::PROTOCOL_HTTP;
            ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));
            {
                brpc::Controller cntl;
                cntl.response_will_be_read_progressively();
                cntl.http_request().uri() = "/DownloadService/Download";
                channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
                ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
                ASSERT_TRUE(cntl.response_attachment().empty());
                reader.reset(new ReadBody);
                cntl.ReadProgressiveAttachmentBy(reader.get());
            }
            size_t last_read = 0;
            for (size_t i = 0; i < 3; ++i) {
                sleep(1);
                size_t current_read = reader->read_bytes();
                LOG(INFO) << "read=" << current_read - last_read
                          << " total=" << current_read;
                last_read = current_read;
            }
            // Read something in past N seconds.
            ASSERT_GT(last_read, (size_t)100000);
            ASSERT_FALSE(reader->destroyed());
        }
        // Wait for recycling of the main socket.
        usleep(GENERAL_DELAY_US);
        ASSERT_FALSE(reader->destroyed());
    }
    // Wait for close of the connection due to server's stopping.
    usleep(GENERAL_DELAY_US);
    ASSERT_TRUE(reader->destroyed());
    ASSERT_EQ(ECONNRESET, reader->destroying_status().error_code());
}

TEST_F(HttpTest, read_progressively_after_long_delay) {
    butil::intrusive_ptr<ReadBody> reader;
    DownloadServiceImpl svc(DONE_BEFORE_CREATE_PA,
                            std::numeric_limits<size_t>::max());
    {
        brpc::Server server;
        ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));
        ASSERT_EQ(0, server.Start(0, nullptr));
        int port = server.listen_address().port;
        {
            brpc::Channel channel;
            brpc::ChannelOptions options;
            options.protocol = brpc::PROTOCOL_HTTP;
            ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));
            {
                brpc::Controller cntl;
                cntl.response_will_be_read_progressively();
                cntl.http_request().uri() = "/DownloadService/Download";
                channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
                ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
                ASSERT_TRUE(cntl.response_attachment().empty());
                LOG(INFO) << "Sleep 3 seconds to make PA at server-side full";
                sleep(3);
                EXPECT_TRUE(svc.ever_full());
                ASSERT_EQ(0, svc.last_errno());
                reader.reset(new ReadBody);
                cntl.ReadProgressiveAttachmentBy(reader.get());
                size_t last_read = 0;
                for (size_t i = 0; i < 3; ++i) {
                    sleep(1);
                    size_t current_read = reader->read_bytes();
                    LOG(INFO) << "read=" << current_read - last_read
                              << " total=" << current_read;
                    last_read = current_read;
                }
                // Read something in past N seconds.
                ASSERT_GT(last_read, (size_t)100000);
            }
            ASSERT_FALSE(reader->destroyed());
        }
        // Wait for recycling of the main socket.
        usleep(GENERAL_DELAY_US);
        ASSERT_FALSE(reader->destroyed());
    }
    // Wait for close of the connection due to server's stopping.
    usleep(GENERAL_DELAY_US);
    ASSERT_TRUE(reader->destroyed());
    ASSERT_EQ(ECONNRESET, reader->destroying_status().error_code());
}

TEST_F(HttpTest, skip_progressive_reading) {
    DownloadServiceImpl svc(DONE_BEFORE_CREATE_PA,
                            std::numeric_limits<size_t>::max());
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;
    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_HTTP;
    ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));
    {
        brpc::Controller cntl;
        cntl.response_will_be_read_progressively();
        cntl.http_request().uri() = "/DownloadService/Download";
        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_TRUE(cntl.response_attachment().empty());
    }
    const size_t old_written_bytes = svc.written_bytes();
    LOG(INFO) << "Sleep 3 seconds after destroy of Controller";
    sleep(3);
    const size_t new_written_bytes = svc.written_bytes();
    ASSERT_EQ(0, svc.last_errno());
    LOG(INFO) << "Server still wrote " << new_written_bytes - old_written_bytes;
    // The server side still wrote things.
    ASSERT_GT(new_written_bytes - old_written_bytes, (size_t)100000);
}

class AlwaysFailRead : public brpc::ProgressiveReader {
public:
    // @ProgressiveReader
    butil::Status OnReadOnePart(const void* /*data*/, size_t /*length*/) {
        return butil::Status(-1, "intended fail at %s:%d", __FILE__, __LINE__);
    }
    void OnEndOfMessage(const butil::Status& st) {
        LOG(INFO) << "Destroy " << this << ": " << st;
        delete this;
    }
};

TEST_F(HttpTest, failed_on_read_one_part) {
    brpc::Server server;
    DownloadServiceImpl svc(DONE_BEFORE_CREATE_PA,
                            std::numeric_limits<size_t>::max());
    ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;
    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_HTTP;
    ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));
    {
        brpc::Controller cntl;
        cntl.response_will_be_read_progressively();
        cntl.http_request().uri() = "/DownloadService/Download";
        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_TRUE(cntl.response_attachment().empty());
        cntl.ReadProgressiveAttachmentBy(new AlwaysFailRead);
    }
    LOG(INFO) << "Sleep 1 second";
    sleep(1);
    ASSERT_NE(0, svc.last_errno());
}

TEST_F(HttpTest, broken_socket_stops_progressive_reading) {
    butil::intrusive_ptr<ReadBody> reader;
    brpc::Server server;
    DownloadServiceImpl svc(DONE_BEFORE_CREATE_PA,
                            std::numeric_limits<size_t>::max());
    ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;
        
    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_HTTP;
    ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));
    {
        brpc::Controller cntl;
        cntl.response_will_be_read_progressively();
        cntl.http_request().uri() = "/DownloadService/Download";
        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_TRUE(cntl.response_attachment().empty());
        reader.reset(new ReadBody);
        cntl.ReadProgressiveAttachmentBy(reader.get());
        size_t last_read = 0;
        for (size_t i = 0; i < 3; ++i) {
            sleep(1);
            size_t current_read = reader->read_bytes();
            LOG(INFO) << "read=" << current_read - last_read
                      << " total=" << current_read;
            last_read = current_read;
        }
        // Read something in past N seconds.
        ASSERT_GT(last_read, (size_t)100000);
    }
    // the socket still holds a ref.
    ASSERT_FALSE(reader->destroyed());
    LOG(INFO) << "Stopping the server";
    server.Stop(0);
    server.Join();
        
    // Wait for error reporting from the socket.
    usleep(GENERAL_DELAY_US);
    ASSERT_TRUE(reader->destroyed());
    ASSERT_EQ(ECONNRESET, reader->destroying_status().error_code());
}

#ifndef BUTIL_USE_ASAN
static const std::string TEST_PROGRESSIVE_HEADER = "Progressive";
static const std::string TEST_PROGRESSIVE_HEADER_VAL = "Progressive-val";

class ServerProgressiveReader : public ReadBody {
public:
    ServerProgressiveReader(brpc::Controller* cntl, google::protobuf::Closure* done) 
        : _cntl(cntl)
        , _done(done) {}

    // @ProgressiveReader
    void OnEndOfMessage(const butil::Status& st) {
        butil::intrusive_ptr<ReadBody>(this);
        brpc::ClosureGuard done_guard(_done);
        ASSERT_LT(_buf.size(), PA_DATA_LEN);
        ASSERT_EQ(0, memcmp(_buf.data(), PA_DATA, _buf.size()));
        _destroyed = true;
        _destroying_st = st;
        LOG(INFO) << "Destroy ReadBody=" << this << ", " << st;
        _cntl->response_attachment().append("Success");
    }
private:
    brpc::Controller* _cntl;
    google::protobuf::Closure* _done;
};

class ServerAlwaysFailReader : public brpc::ProgressiveReader {
public:
    ServerAlwaysFailReader(brpc::Controller* cntl, google::protobuf::Closure* done) 
        : _cntl(cntl)
        , _done(done) {}

    // @ProgressiveReader
    butil::Status OnReadOnePart(const void* /*data*/, size_t /*length*/) {
        return butil::Status(-1, "intended fail at %s:%d", __FILE__, __LINE__);
    }    

    void OnEndOfMessage(const butil::Status& st) {
        brpc::ClosureGuard done_guard(_done);
        CHECK_EQ(-1, st.error_code());
        _cntl->SetFailed("Must Failed");
        LOG(INFO) << "Destroy " << this << ": " << st;
        delete this;
    }
private:
    brpc::Controller* _cntl;
    google::protobuf::Closure* _done;
};

class UploadServiceImpl : public ::test::UploadService {
public:
    void Upload(::google::protobuf::RpcController* controller,
                        const ::test::HttpRequest* request,
                        ::test::HttpResponse* response,
                        ::google::protobuf::Closure* done) {
        brpc::Controller* cntl = static_cast<brpc::Controller*>(controller);
        check_header(cntl);
        cntl->request_will_be_read_progressively();
        cntl->ReadProgressiveAttachmentBy(new ServerProgressiveReader(cntl, done));
    }
                        
    void UploadFailed(::google::protobuf::RpcController* controller,
                        const ::test::HttpRequest* request,
                        ::test::HttpResponse* response,
                        ::google::protobuf::Closure* done) {
        brpc::Controller* cntl = static_cast<brpc::Controller*>(controller);
        check_header(cntl);
        cntl->request_will_be_read_progressively();
        cntl->ReadProgressiveAttachmentBy(new ServerAlwaysFailReader(cntl, done));
    }

private:
    void check_header(brpc::Controller* cntl) {
        const std::string* test_header = cntl->http_request().GetHeader(TEST_PROGRESSIVE_HEADER);
        CHECK(test_header != nullptr);
        CHECK_EQ(*test_header, TEST_PROGRESSIVE_HEADER_VAL);
    }
};

TEST_F(HttpTest, server_end_read_short_body_progressively) {
    brpc::ServiceOptions opt;
    opt.enable_progressive_read = true;
    opt.ownership = brpc::SERVER_DOESNT_OWN_SERVICE;
    UploadServiceImpl upsvc;
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&upsvc, opt));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_HTTP;
    ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));
    brpc::Controller cntl;
    cntl.http_request().uri() = "/UploadService/Upload";
    cntl.http_request().SetHeader(TEST_PROGRESSIVE_HEADER, TEST_PROGRESSIVE_HEADER_VAL);
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    
    ASSERT_GT(PA_DATA_LEN, 8u);  // long enough to hold a 64-bit decimal.
    char buf[PA_DATA_LEN];
    for (size_t c = 0; c < 10000;) {
        CopyPAPrefixedWithSeqNo(buf, c);
        if (cntl.request_attachment().append(buf, sizeof(buf)) != 0) {
            if (errno == brpc::EOVERCROWDED) {
                LOG(INFO) << "full msg=" << cntl.request_attachment().to_string();
            } else {
                LOG(INFO) << "Error:" << errno;
            }
            break;
        }
        ++c;
    }
    channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed());
}

// Fixme!!! Server progressive reader has a heap-use-after-free bug detected by ASan.
// For details, see https://github.com/apache/brpc/issues/2145#issuecomment-2329413363
TEST_F(HttpTest, server_end_read_failed) {
    brpc::ServiceOptions opt;
    opt.enable_progressive_read = true;
    opt.ownership = brpc::SERVER_DOESNT_OWN_SERVICE;
    UploadServiceImpl upsvc;
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&upsvc, opt));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_HTTP;
    ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));
    brpc::Controller cntl;
    cntl.http_request().uri() = "/UploadService/UploadFailed";
    cntl.http_request().SetHeader(TEST_PROGRESSIVE_HEADER, TEST_PROGRESSIVE_HEADER_VAL);
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);

    ASSERT_GT(PA_DATA_LEN, 8u);  // long enough to hold a 64-bit decimal.
    char buf[PA_DATA_LEN];
    for (size_t c = 0; c < 10;) {
        CopyPAPrefixedWithSeqNo(buf, c);
        if (cntl.request_attachment().append(buf, sizeof(buf)) != 0) {
            if (errno == brpc::EOVERCROWDED) {
                LOG(INFO) << "full msg=" << cntl.request_attachment().to_string();
            } else {
                LOG(INFO) << "Error:" << errno;
            }
            break;
        }
        ++c;
    }
    channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_TRUE(cntl.Failed());
}
#endif // BUTIL_USE_ASAN

TEST_F(HttpTest, http2_sanity) {
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = "h2";
    ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));

    // Check that the first request larger than the default window completes
    // after SETTINGS and WINDOW_UPDATE make more capacity available.
    // main() sets -socket_max_unwritten_bytes=2000000 for HTTP/1 overcrowding
    // tests, so raise -h2_max_pending_data_bytes to allow buffering the 2MB
    // HTTP/2 request before the initial SETTINGS/WINDOW_UPDATE arrives.
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::policy::FLAGS_h2_max_pending_data_bytes = 4 * 1024 * 1024;
    brpc::Controller cntl;
    test::EchoRequest big_req;
    test::EchoResponse res;
    std::string message(2 * 1024 * 1024 /* 2M */, 'x');
    big_req.set_message(message);
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.http_request().uri() = "/EchoService/Echo";
    channel.CallMethod(nullptr, &cntl, &big_req, &res, nullptr);
    ASSERT_FALSE(cntl.Failed());
    ASSERT_EQ(EXP_RESPONSE, res.message());

    // socket replacement when streamId runs out, the initial streamId is a special
    // value set in ctor of H2Context so that the number 15000 is enough to run out
    // of stream.
    test::EchoRequest req;
    req.set_message(EXP_REQUEST);
    for (int i = 0; i < 15000; ++i) {
        brpc::Controller cntl;
        cntl.http_request().set_content_type("application/json");
        cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
        cntl.http_request().uri() = "/EchoService/Echo";
        channel.CallMethod(nullptr, &cntl, &req, &res, nullptr);
        ASSERT_FALSE(cntl.Failed());
        ASSERT_EQ(EXP_RESPONSE, res.message());
    }

    // check connection window size
    brpc::SocketUniquePtr main_ptr;
    brpc::SocketUniquePtr agent_ptr;
    EXPECT_EQ(brpc::Socket::Address(channel._server_id, &main_ptr), 0);
    EXPECT_EQ(main_ptr->GetAgentSocket(&agent_ptr, nullptr), 0);
    brpc::policy::H2Context* ctx = static_cast<brpc::policy::H2Context*>(agent_ptr->parsing_context());
    ASSERT_GT(ctx->_remote_window_left.load(butil::memory_order_relaxed),
             brpc::H2Settings::DEFAULT_INITIAL_WINDOW_SIZE / 2);
}

TEST_F(HttpTest, http2_ping) {
    // This test injects PING frames before and after header and data.
    brpc::Controller cntl;

    // Prepare request
    butil::IOBuf req_out;
    int h2_stream_id = 0;
    MakeH2EchoRequestBuf(&req_out, &cntl, &h2_stream_id);
    // Prepare response
    butil::IOBuf res_out;
    char pingbuf[9 /*FRAME_HEAD_SIZE*/ + 8 /*Opaque Data*/];
    brpc::policy::SerializeFrameHead(pingbuf, 8, brpc::policy::H2_FRAME_PING, 0, 0);
    // insert ping before header and data
    res_out.append(pingbuf, sizeof(pingbuf));
    MakeH2EchoResponseBuf(&res_out, h2_stream_id);
    // insert ping after header and data
    res_out.append(pingbuf, sizeof(pingbuf));
    // parse response
    brpc::ParseResult res_pr =
            brpc::policy::ParseH2Message(&res_out, _h2_client_sock.get(), false, nullptr);
    ASSERT_TRUE(res_pr.is_ok());
    // process response
    ProcessMessage(brpc::policy::ProcessHttpResponse, res_pr.message(), false);
    ASSERT_FALSE(cntl.Failed());
}

inline void SaveUint32(void* out, uint32_t v) {
    uint8_t* p = (uint8_t*)out;
    p[0] = (v >> 24) & 0xFF;
    p[1] = (v >> 16) & 0xFF;
    p[2] = (v >> 8) & 0xFF;
    p[3] = v & 0xFF;
}

TEST_F(HttpTest, http2_rst_before_header) {
    brpc::Controller cntl;
    // Prepare request
    butil::IOBuf req_out;
    int h2_stream_id = 0;
    MakeH2EchoRequestBuf(&req_out, &cntl, &h2_stream_id);
    // Prepare response
    butil::IOBuf res_out;
    char rstbuf[9 /*FRAME_HEAD_SIZE*/ + 4];
    brpc::policy::SerializeFrameHead(rstbuf, 4, brpc::policy::H2_FRAME_RST_STREAM, 0, h2_stream_id);
    SaveUint32(rstbuf + 9, brpc::H2_INTERNAL_ERROR);
    res_out.append(rstbuf, sizeof(rstbuf));
    MakeH2EchoResponseBuf(&res_out, h2_stream_id);
    // parse response
    brpc::ParseResult res_pr =
            brpc::policy::ParseH2Message(&res_out, _h2_client_sock.get(), false, nullptr);
    ASSERT_TRUE(res_pr.is_ok());
    // process response
    ProcessMessage(brpc::policy::ProcessHttpResponse, res_pr.message(), false);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_TRUE(cntl.ErrorCode() == brpc::EHTTP);
    ASSERT_TRUE(cntl.http_response().status_code() == brpc::HTTP_STATUS_INTERNAL_SERVER_ERROR);
    ASSERT_NE(std::string::npos,
              cntl.ErrorText().find("terminated by RST_STREAM: INTERNAL_ERROR[0x2]"))
        << cntl.ErrorText();
}

TEST_F(HttpTest, http2_rst_flow_control_error_message) {
    brpc::Controller cntl;
    butil::IOBuf req_out;
    int h2_stream_id = 0;
    MakeH2EchoRequestBuf(&req_out, &cntl, &h2_stream_id);
    butil::IOBuf res_out;
    char rstbuf[9 /*FRAME_HEAD_SIZE*/ + 4];
    brpc::policy::SerializeFrameHead(
        rstbuf, 4, brpc::policy::H2_FRAME_RST_STREAM, 0, h2_stream_id);
    SaveUint32(rstbuf + 9, brpc::H2_FLOW_CONTROL_ERROR);
    res_out.append(rstbuf, sizeof(rstbuf));
    brpc::ParseResult res_pr =
        brpc::policy::ParseH2Message(&res_out, _h2_client_sock.get(), false, NULL);
    ASSERT_TRUE(res_pr.is_ok());
    ProcessMessage(brpc::policy::ProcessHttpResponse, res_pr.message(), false);
    ASSERT_TRUE(cntl.Failed());
    EXPECT_EQ(brpc::EHTTP, cntl.ErrorCode());
    EXPECT_EQ(brpc::HTTP_STATUS_INTERNAL_SERVER_ERROR,
              cntl.http_response().status_code());
    EXPECT_NE(std::string::npos,
              cntl.ErrorText().find("terminated by RST_STREAM: FLOW_CONTROL_ERROR[0x3]"))
        << cntl.ErrorText();
}

TEST_F(HttpTest, http2_rst_after_header_and_data) {
    brpc::Controller cntl;
    // Prepare request
    butil::IOBuf req_out;
    int h2_stream_id = 0;
    MakeH2EchoRequestBuf(&req_out, &cntl, &h2_stream_id);
    // Prepare response
    butil::IOBuf res_out;
    MakeH2EchoResponseBuf(&res_out, h2_stream_id);
    char rstbuf[9 /*FRAME_HEAD_SIZE*/ + 4];
    brpc::policy::SerializeFrameHead(rstbuf, 4, brpc::policy::H2_FRAME_RST_STREAM, 0, h2_stream_id);
    SaveUint32(rstbuf + 9, brpc::H2_INTERNAL_ERROR);
    res_out.append(rstbuf, sizeof(rstbuf));
    // parse response
    brpc::ParseResult res_pr =
            brpc::policy::ParseH2Message(&res_out, _h2_client_sock.get(), false, nullptr);
    ASSERT_TRUE(res_pr.is_ok());
    // process response
    ProcessMessage(brpc::policy::ProcessHttpResponse, res_pr.message(), false);
    ASSERT_FALSE(cntl.Failed());
    ASSERT_TRUE(cntl.http_response().status_code() == brpc::HTTP_STATUS_OK);
}

TEST_F(HttpTest, http2_window_used_up_buffers_request) {
    brpc::Controller cntl;
    butil::IOBuf request_buf;
    test::EchoRequest req;
    // longer message to trigger using up window size sooner
    req.set_message("FLOW_CONTROL_FLOW_CONTROL");
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.http_request().set_content_type("application/proto");
    brpc::policy::SerializeHttpRequest(&request_buf, &cntl, &req);

    char settingsbuf[brpc::policy::FRAME_HEAD_SIZE + 36];
    brpc::H2Settings h2_settings;
    // The fake server advertises an unlimited stream count so the test can
    // fill the flow-control window with many streams: this test exercises
    // WINDOW_UPDATE buffering, not SETTINGS_MAX_CONCURRENT_STREAMS (which
    // defaults to a bounded value now).
    h2_settings.max_concurrent_streams = std::numeric_limits<uint32_t>::max();
    const size_t nb = brpc::policy::SerializeH2Settings(h2_settings, settingsbuf + brpc::policy::FRAME_HEAD_SIZE);
    brpc::policy::SerializeFrameHead(settingsbuf, nb, brpc::policy::H2_FRAME_SETTINGS, 0, 0);
    butil::IOBuf buf;
    buf.append(settingsbuf, brpc::policy::FRAME_HEAD_SIZE + nb);
    brpc::policy::ParseH2Message(&buf, _h2_client_sock.get(), false, nullptr);

    brpc::policy::H2Context* ctx = static_cast<brpc::policy::H2Context*>(
        _h2_client_sock->parsing_context());
    int nsuc = brpc::H2Settings::DEFAULT_INITIAL_WINDOW_SIZE / cntl.request_attachment().size();
    for (int i = 0; i <= nsuc; i++) {
        brpc::policy::H2UnsentRequest* h2_req = brpc::policy::H2UnsentRequest::New(&cntl);
        cntl._current_call.stream_user_data = h2_req;
        brpc::SocketMessage* socket_message = nullptr;
        brpc::policy::PackH2Request(nullptr, &socket_message, cntl.call_id().value,
                                    nullptr, &cntl, request_buf, nullptr);
        butil::IOBuf dummy;
        butil::Status st = socket_message->AppendAndDestroySelf(&dummy, _h2_client_sock.get());
        ASSERT_TRUE(st.ok());
        if (i == nsuc) {
            const int blocked_stream_id = h2_req->_stream_id;
            ASSERT_GT(ctx->_pending_data_size.load(), 0u);
            ASSERT_NE(nullptr, ctx->FindStream(blocked_stream_id));
            h2_req->DestroyStreamUserData(
                _h2_client_sock, &cntl, ECANCELED, false);
            ASSERT_EQ(0u, ctx->_pending_data_size.load());
            EXPECT_EQ(nullptr, ctx->FindStream(blocked_stream_id));
        } else {
            h2_req->DestroyStreamUserData(_h2_client_sock, &cntl, 0, false);
        }
    }
}

TEST_F(HttpTest, http2_client_upload_timeout_sends_rst_and_cleans_server_stream) {
    brpc::Server server;
    EXPECT_EQ(0, server.AddService(&_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions srv_options;
    // Configure stream_window_size (256KB) > connection_window_size (64KB) so a
    // 100KB request sends HEADERS + the first ~64KB of DATA frames to the server
    // (stored in server sctx->body(), which is < quota=128KB so server does not
    // immediately send WINDOW_UPDATE), while the remaining ~36KB of DATA stays
    // buffered in client _pending_data until the RPC times out mid-upload.
    srv_options.h2_settings.stream_window_size = 256 * 1024;
    srv_options.h2_settings.connection_window_size =
        brpc::H2Settings::DEFAULT_INITIAL_WINDOW_SIZE;
    ASSERT_EQ(0, server.Start(0, &srv_options));

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = "h2";
    ASSERT_EQ(0, channel.Init(server.listen_address(), &options));

    // Warmup RPC ensures the connection is established and the client has
    // received the server's SETTINGS frame.
    {
        brpc::Controller cntl;
        test::EchoRequest req;
        test::EchoResponse res;
        req.set_message(EXP_REQUEST);
        cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
        cntl.http_request().uri() = "/EchoService/Echo";
        channel.CallMethod(NULL, &cntl, &req, &res, NULL);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_EQ(EXP_RESPONSE, res.message());
    }

    auto read_bvar = [](const char* name) -> int64_t {
        std::string val = bvar::Variable::describe_exposed(name);
        int64_t out = -1;
        butil::StringToInt64(val, &out);
        return out;
    };
    const int64_t base_stream_count = read_bvar("h2_stream_context_count");
    const int64_t base_rst_count = read_bvar("h2_stream_reset_count");

    // Case 1: Send a 100KB POST request: ~64KB of DATA is uploaded to the server
    // and ~36KB remains buffered on the client waiting for connection WINDOW_UPDATE.
    // When it times out mid-upload, DestroyStreamUserData must send
    // RST_STREAM(CANCEL) so the server releases its half-open H2StreamContext
    // and partial request body.
    {
        brpc::Controller cntl;
        test::EchoRequest req;
        test::EchoResponse res;
        req.set_message(std::string(100 * 1024, 'a'));
        cntl.set_timeout_ms(50);
        cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
        cntl.http_request().uri() = "/EchoService/Echo";
        channel.CallMethod(NULL, &cntl, &req, &res, NULL);
        ASSERT_TRUE(cntl.Failed());
        EXPECT_EQ(brpc::ERPCTIMEDOUT, cntl.ErrorCode());
    }

    for (int i = 0; i < 40; ++i) {
        if (read_bvar("h2_stream_context_count") == base_stream_count) {
            break;
        }
        bthread_usleep(5000);
    }
    EXPECT_EQ(base_stream_count, read_bvar("h2_stream_context_count"));
    EXPECT_EQ(0, read_bvar("h2_pending_data_bytes"));
    // Both client (sending RST_STREAM) and server (receiving RST_STREAM in
    // OnResetStream) increment h2_stream_reset_count in the same process.
    EXPECT_EQ(base_rst_count + 2, read_bvar("h2_stream_reset_count"));

    // Case 2: Small request completes upload (END_STREAM sent, client _pending_data
    // is empty), then times out while waiting for the server response.
    // DestroyStreamUserData must still send RST_STREAM(CANCEL).
    {
        brpc::Controller cntl;
        test::EchoRequest req;
        test::EchoResponse res;
        req.set_message(EXP_REQUEST);
        cntl.set_timeout_ms(50);
        cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
        cntl.http_request().uri() = "/EchoService/Echo?sleep_ms=200";
        channel.CallMethod(NULL, &cntl, &req, &res, NULL);
        ASSERT_TRUE(cntl.Failed());
        EXPECT_EQ(brpc::ERPCTIMEDOUT, cntl.ErrorCode());
    }
    for (int i = 0; i < 40; ++i) {
        if (read_bvar("h2_stream_context_count") == base_stream_count) {
            break;
        }
        bthread_usleep(5000);
    }
    EXPECT_EQ(base_stream_count, read_bvar("h2_stream_context_count"));
    EXPECT_EQ(base_rst_count + 4, read_bvar("h2_stream_reset_count"));
}

TEST_F(HttpTest, http2_server_stop_drains_pending_response) {
    brpc::Server server;
    brpc::ServerOptions server_options;
    server_options.idle_timeout_sec = 1;
    EXPECT_EQ(0, server.AddService(&_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, &server_options));

    butil::fd_guard client_fd(butil::tcp_connect(server.listen_address(), NULL));
    ASSERT_GE(client_fd, 0);

    // Advertise a 10-byte initial stream window so the 19-byte JSON response
    // ({"message":"world"}) sends 10 bytes immediately and leaves 9 bytes
    // buffered in the server's H2Context after HttpResponseSender destroys the
    // server-side Controller.
    brpc::policy::H2Context* cli_ctx =
        new brpc::policy::H2Context(_h2_client_sock.get(), NULL);
    ASSERT_EQ(0, cli_ctx->Init());
    cli_ctx->_client_preface_pending = true;
    cli_ctx->_unack_local_settings.stream_window_size = 10;
    cli_ctx->_local_settings.stream_window_size = 10;
    _h2_client_sock->initialize_parsing_context(&cli_ctx);

    brpc::Controller cntl;
    cntl.http_request().uri() = "/EchoService/Echo";
    butil::IOBuf req_out;
    int h2_stream_id = 0;
    MakeH2EchoRequestBuf(&req_out, &cntl, &h2_stream_id);
    const ssize_t req_size = static_cast<ssize_t>(req_out.size());
    ASSERT_EQ(req_size, req_out.cut_into_file_descriptor(client_fd));

    auto read_bvar = [](const char* name) -> int64_t {
        std::string val = bvar::Variable::describe_exposed(name);
        int64_t out = -1;
        butil::StringToInt64(val, &out);
        return out;
    };

    butil::IOPortal resp_buf;
    for (int i = 0; i < 100; ++i) {
        int bytes_in_sock = 0;
        ioctl(client_fd, FIONREAD, &bytes_in_sock);
        if (bytes_in_sock > 0) {
            ASSERT_GT(resp_buf.append_from_file_descriptor(client_fd, bytes_in_sock), 0);
            brpc::ParseResult pr = brpc::policy::ParseH2Message(
                &resp_buf, _h2_client_sock.get(), false, NULL);
            ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
        }
        brpc::policy::H2StreamContext* cli_sctx = cli_ctx->FindStream(h2_stream_id);
        if (cli_sctx != NULL && cli_sctx->body().size() == 10 &&
            read_bvar("h2_pending_data_bytes") == 9) {
            break;
        }
        bthread_usleep(5000);
    }
    ASSERT_EQ(9, read_bvar("h2_pending_data_bytes"));

    // Stop the server while the remaining 9 bytes of response DATA are waiting
    // for WINDOW_UPDATE. The connection must stay alive until the deferred
    // response finishes draining.
    server.Stop(0);
    butil::atomic<bool> join_done(false);
    std::thread join_thread([&]() {
        server.Join();
        join_done.store(true, butil::memory_order_release);
    });
    bthread_usleep(50000);
    EXPECT_FALSE(join_done.load(butil::memory_order_acquire));
    EXPECT_EQ(9, read_bvar("h2_pending_data_bytes"));

    // Send stream and connection WINDOW_UPDATE so the server can flush the
    // remaining 9 bytes + END_STREAM and finish draining.
    char winbuf[(brpc::policy::FRAME_HEAD_SIZE + 4) * 2];
    brpc::policy::SerializeFrameHead(
        winbuf, 4, brpc::policy::H2_FRAME_WINDOW_UPDATE, 0, h2_stream_id);
    SaveUint32(winbuf + brpc::policy::FRAME_HEAD_SIZE, 10);
    brpc::policy::SerializeFrameHead(
        winbuf + brpc::policy::FRAME_HEAD_SIZE + 4,
        4, brpc::policy::H2_FRAME_WINDOW_UPDATE, 0, 0);
    SaveUint32(winbuf + brpc::policy::FRAME_HEAD_SIZE * 2 + 4, 10);
    ASSERT_EQ(static_cast<ssize_t>(sizeof(winbuf)),
              ::write(client_fd, winbuf, sizeof(winbuf)));

    join_thread.join();
    EXPECT_TRUE(join_done.load(butil::memory_order_acquire));
    EXPECT_EQ(0, read_bvar("h2_pending_data_bytes"));

    brpc::ParseResult res_pr =
        brpc::MakeParseError(brpc::PARSE_ERROR_NOT_ENOUGH_DATA);
    for (int i = 0; i < 100 && !res_pr.is_ok(); ++i) {
        int bytes_in_sock = 0;
        ioctl(client_fd, FIONREAD, &bytes_in_sock);
        if (bytes_in_sock > 0) {
            ASSERT_GT(resp_buf.append_from_file_descriptor(client_fd, bytes_in_sock), 0);
            res_pr = brpc::policy::ParseH2Message(
                &resp_buf, _h2_client_sock.get(), false, NULL);
        } else {
            bthread_usleep(5000);
        }
    }
    ASSERT_TRUE(res_pr.is_ok());
    ProcessMessage(brpc::policy::ProcessHttpResponse, res_pr.message(), false);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    EXPECT_EQ("{\"message\":\"world\"}", cntl.response_attachment().to_string());
}

TEST_F(HttpTest, http2_idle_timeout_cleans_up_pending_response) {
    brpc::Server server;
    brpc::ServerOptions server_options;
    server_options.idle_timeout_sec = 1;
    EXPECT_EQ(0, server.AddService(&_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, &server_options));

    auto read_bvar = [](const char* name) -> int64_t {
        std::string val = bvar::Variable::describe_exposed(name);
        int64_t out = -1;
        butil::StringToInt64(val, &out);
        return out;
    };

    auto start_stalled_zero_window_request = [&](butil::fd_guard* out_fd) {
        butil::fd_guard fd(butil::tcp_connect(server.listen_address(), NULL));
        ASSERT_GE(fd, 0);

        brpc::policy::H2Context* cli_ctx =
            new brpc::policy::H2Context(_h2_client_sock.get(), NULL);
        ASSERT_EQ(0, cli_ctx->Init());
        cli_ctx->_client_preface_pending = true;
        cli_ctx->_unack_local_settings.stream_window_size = 0;
        cli_ctx->_local_settings.stream_window_size = 0;
        _h2_client_sock->reset_parsing_context(cli_ctx);

        brpc::Controller cntl;
        cntl.http_request().uri() = "/EchoService/Echo";
        butil::IOBuf req_out;
        int h2_stream_id = 0;
        MakeH2EchoRequestBuf(&req_out, &cntl, &h2_stream_id);
        const ssize_t req_size = static_cast<ssize_t>(req_out.size());
        ASSERT_EQ(req_size, req_out.cut_into_file_descriptor(fd));

        butil::IOPortal resp_buf;
        for (int i = 0; i < 100; ++i) {
            int bytes_in_sock = 0;
            ioctl(fd, FIONREAD, &bytes_in_sock);
            if (bytes_in_sock > 0) {
                ASSERT_GT(resp_buf.append_from_file_descriptor(fd, bytes_in_sock), 0);
                brpc::ParseResult pr = brpc::policy::ParseH2Message(
                    &resp_buf, _h2_client_sock.get(), false, NULL);
                ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
            }
            if (read_bvar("h2_pending_data_bytes") == 19) {
                break;
            }
            bthread_usleep(5000);
        }
        ASSERT_EQ(19, read_bvar("h2_pending_data_bytes"));
        cntl._current_call.stream_user_data->DestroyStreamUserData(
            _h2_client_sock, &cntl, 0, false);
        cntl._current_call.stream_user_data = NULL;
        out_fd->reset(fd.release());
    };

    // Case 1: While the server is running, idle expiration must fail the
    // stalled connection and clean up its buffered response even when the peer
    // keeps TCP open without sending WINDOW_UPDATE or RST_STREAM.
    butil::fd_guard client_fd1;
    start_stalled_zero_window_request(&client_fd1);
    for (int i = 0; i < 300 && read_bvar("h2_pending_data_bytes") != 0; ++i) {
        bthread_usleep(10000);
    }
    ASSERT_EQ(0, read_bvar("h2_pending_data_bytes"));

    // Case 2: If Server::Stop() is called before idle expiration while a
    // deferred response is buffered on a stalled connection, idle expiration
    // must still clean up the buffered response and unblock Server::Join().
    butil::fd_guard client_fd2;
    start_stalled_zero_window_request(&client_fd2);

    server.Stop(0);
    butil::atomic<bool> join_done(false);
    std::thread join_thread([&]() {
        server.Join();
        join_done.store(true, butil::memory_order_release);
    });
    bthread_usleep(50000);
    EXPECT_FALSE(join_done.load(butil::memory_order_acquire));
    EXPECT_EQ(19, read_bvar("h2_pending_data_bytes"));

    for (int i = 0; i < 300 && !join_done.load(butil::memory_order_acquire); ++i) {
        bthread_usleep(10000);
    }
    EXPECT_TRUE(join_done.load(butil::memory_order_acquire));
    join_thread.join();
    EXPECT_EQ(0, read_bvar("h2_pending_data_bytes"));
    EXPECT_EQ(0, read_bvar("h2_unsent_request_count"));
}

TEST_F(HttpTest, http2_deferred_response_notify_registration_failure_resets_stream) {
    brpc::Controller cntl;
    butil::IOBuf req_out;
    int h2_stream_id = 0;
    MakeH2EchoRequestBuf(&req_out, &cntl, &h2_stream_id);

    brpc::policy::H2Context* srv_ctx =
        new brpc::policy::H2Context(_socket.get(), &_server);
    ASSERT_EQ(0, srv_ctx->Init());
    _socket->initialize_parsing_context(&srv_ctx);
    srv_ctx->_remote_settings.stream_window_size = 0;

    brpc::policy::H2StreamContext* srv_sctx =
        new brpc::policy::H2StreamContext(false);
    srv_sctx->Init(srv_ctx, h2_stream_id);
    srv_sctx->_remote_ended = true;
    ASSERT_EQ(0, srv_ctx->TryToInsertStream(h2_stream_id, srv_sctx));

    // Saturate _socket->_id_wait_list so Socket::NotifyOnFailed() fails with
    // EAGAIN while _socket itself remains healthy (!_socket->Failed()).
    bthread_id_t dummy_id = INVALID_BTHREAD_ID;
    ASSERT_EQ(0, bthread_id_create(&dummy_id, NULL, NULL));
    {
        BAIDU_SCOPED_LOCK(_socket->_id_wait_list_mutex);
        int consecutive_eagain = 0;
        while (consecutive_eagain < 26000) {
            const int rc =
                bthread_id_list_add(&_socket->_id_wait_list, dummy_id);
            if (rc == EAGAIN) {
                ++consecutive_eagain;
            } else {
                ASSERT_EQ(0, rc);
                consecutive_eagain = 0;
            }
        }
    }
    ASSERT_FALSE(_socket->Failed());

    butil::IOBuf res_out;
    MakeH2EchoResponseBuf(&res_out, h2_stream_id);

    EXPECT_FALSE(_socket->Failed());
    EXPECT_EQ(nullptr, srv_ctx->FindStream(h2_stream_id));
    EXPECT_EQ(0u, srv_ctx->_pending_data_size.load());
    EXPECT_EQ(0, _socket->_idle_fail_ref_count.load());

    brpc::ParseResult res_pr =
        brpc::policy::ParseH2Message(&res_out, _h2_client_sock.get(), false, NULL);
    ASSERT_TRUE(res_pr.is_ok());
    ProcessMessage(brpc::policy::ProcessHttpResponse, res_pr.message(), false);
    ASSERT_TRUE(cntl.Failed());
    EXPECT_EQ(brpc::EHTTP, cntl.ErrorCode());
    EXPECT_EQ(brpc::HTTP_STATUS_INTERNAL_SERVER_ERROR,
              cntl.http_response().status_code());
    EXPECT_NE(std::string::npos,
              cntl.ErrorText().find("terminated by RST_STREAM: INTERNAL_ERROR[0x2]"))
        << cntl.ErrorText();

    EXPECT_EQ(0, bthread_id_error(dummy_id, 0));
}

TEST(Http2FlowControlTest, oversized_body_returns_connection_window) {
    brpc::GlobalInitializeOrDie();
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_max_body_size = 4;

    for (bool client_side : {false, true}) {
        SCOPED_TRACE(client_side);
        int fds[2];
        ASSERT_EQ(0, pipe(fds));
        butil::fd_guard read_fd(fds[0]);
        butil::fd_guard write_fd(fds[1]);
        brpc::SocketOptions options;
        options.fd = write_fd;
        if (client_side) {
            options.user = brpc::get_client_side_messenger();
        }
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        write_fd.release();  // Socket owns the fd after successful creation.
        brpc::SocketUniquePtr socket;
        ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
        ASSERT_EQ(0, socket->ReleaseAdditionalReference());

        brpc::policy::H2Context ctx(socket.get(), nullptr);
        ASSERT_EQ(0, ctx.Init());
        ASSERT_EQ(client_side, ctx.is_client_side());
        ctx._conn_state = brpc::policy::H2_CONNECTION_READY;
        // Flush connection credit on each rejected body, while keeping the
        // first three bytes of a split body below the stream-update threshold.
        ctx._local_settings.stream_window_size = 8;
        ctx._unack_local_settings.stream_window_size = 8;

        auto consume_frame = [&](brpc::policy::H2FrameType type, uint8_t flags,
                                 int stream_id, const std::string& payload) {
            char head[brpc::policy::FRAME_HEAD_SIZE];
            brpc::policy::SerializeFrameHead(
                head, payload.size(), type, flags, stream_id);
            butil::IOBuf buf;
            buf.append(head, sizeof(head));
            buf.append(payload);
            butil::IOBufBytesIterator it(buf);
            brpc::ParseResult result = ctx.Consume(it, socket.get());
            EXPECT_EQ(0u, it.bytes_left());
            return result;
        };

        auto start_stream = [&](int stream_id) {
            if (client_side) {
                // A response arrives on a stream already opened by a request.
                std::unique_ptr<brpc::policy::H2StreamContext> sctx(
                    new brpc::policy::H2StreamContext(false));
                sctx->Init(&ctx, stream_id);
                ASSERT_EQ(0, ctx.TryToInsertStream(stream_id, sctx.get()));
                sctx.release();
            }
            // HPACK static entries: :status 200, or :method POST, :scheme http,
            // :path /. END_HEADERS leaves the body open.
            std::string headers = client_side ? "\x88" : "\x83\x86\x84";
            brpc::ParseResult result = consume_frame(
                brpc::policy::H2_FRAME_HEADERS, 0x4, stream_id, headers);
            ASSERT_TRUE(result.is_ok()) << result.error_str();
            ASSERT_EQ(nullptr, result.message());
        };

        auto check_replies = [&](int stream_id, bool reset,
                                 uint32_t expected_credit) {
            int bytes = 0;
            ASSERT_EQ(0, ioctl(read_fd, FIONREAD, &bytes));
            ASSERT_GT(bytes, 0);
            butil::IOPortal replies;
            ASSERT_EQ(bytes,
                      replies.append_from_file_descriptor(read_fd, bytes));
            butil::IOBufBytesIterator it(replies);
            int resets = 0;
            uint32_t connection_credit = 0;
            uint32_t stream_credit = 0;
            while (it.bytes_left() != 0) {
                brpc::policy::H2FrameHead head;
                ASSERT_TRUE(ctx.ConsumeFrameHead(it, &head).is_ok());
                ASSERT_EQ(4u, head.payload_size);
                uint32_t value;
                ASSERT_EQ(sizeof(value),
                          it.copy_and_forward(&value, sizeof(value)));
                value = butil::NetToHost32(value);
                if (head.type == brpc::policy::H2_FRAME_RST_STREAM) {
                    EXPECT_EQ(stream_id, head.stream_id);
                    EXPECT_EQ(brpc::H2_ENHANCE_YOUR_CALM, value);
                    ++resets;
                } else {
                    ASSERT_EQ(brpc::policy::H2_FRAME_WINDOW_UPDATE, head.type);
                    if (head.stream_id == 0) {
                        connection_credit += value;
                    } else {
                        EXPECT_EQ(stream_id, head.stream_id);
                        stream_credit += value;
                    }
                }
            }
            EXPECT_EQ(reset ? 1 : 0, resets);
            EXPECT_EQ(expected_credit, connection_credit);
            EXPECT_EQ(reset ? 0u : expected_credit, stream_credit);
        };

        int stream_id = 1;
        for (bool split_body : {false, true}) {
            for (bool padded : {false, true}) {
                SCOPED_TRACE(stream_id);
                ASSERT_NO_FATAL_FAILURE(start_stream(stream_id));
                if (split_body) {
                    brpc::ParseResult first = consume_frame(
                        brpc::policy::H2_FRAME_DATA, 0, stream_id, "hel");
                    ASSERT_TRUE(first.is_ok());
                    ASSERT_EQ(nullptr, first.message());
                }
                std::string payload = split_body ? "lo" : "hello";
                uint8_t flags = 0x1;  // END_STREAM
                if (padded) {
                    payload.insert(0, 1, '\x02');
                    payload.append(2, '\0');
                    flags |= 0x8;  // PADDED
                }
                brpc::ParseResult result = consume_frame(
                    brpc::policy::H2_FRAME_DATA, flags, stream_id, payload);
                brpc::DestroyingPtr<brpc::InputMessageBase> message(
                    result.message());
                ASSERT_TRUE(result.is_ok()) << result.error_str();
                EXPECT_EQ(client_side, message != nullptr);
                EXPECT_EQ(nullptr, ctx.FindStream(stream_id));
                // All five body bytes must be returned, including the entire
                // offending frame, plus the pad-length byte and padding.
                ASSERT_NO_FATAL_FAILURE(
                    check_replies(stream_id, true, padded ? 8 : 5));
                EXPECT_EQ(0, ctx._deferred_window_update.load(
                                 butil::memory_order_relaxed));
                stream_id += 2;
            }
        }

        // A body exactly at the limit still completes on the same connection.
        // Padding consumes flow-control credit but does not count as body data.
        ASSERT_NO_FATAL_FAILURE(start_stream(stream_id));
        std::string payload(1, '\x02');
        payload.append("good");
        payload.append(2, '\0');
        brpc::ParseResult result = consume_frame(
            brpc::policy::H2_FRAME_DATA, 0x9, stream_id, payload);
        brpc::DestroyingPtr<brpc::policy::H2StreamContext> message(
            static_cast<brpc::policy::H2StreamContext*>(result.message()));
        ASSERT_TRUE(result.is_ok()) << result.error_str();
        ASSERT_TRUE(message != nullptr);
        EXPECT_EQ("good", message->body().to_string());
        ASSERT_NO_FATAL_FAILURE(check_replies(stream_id, false, 7));
        EXPECT_EQ(brpc::policy::H2_CONNECTION_READY, ctx._conn_state);
        EXPECT_FALSE(socket->Failed());
    }
}

TEST_F(HttpTest, http2_settings) {
    char settingsbuf[brpc::policy::FRAME_HEAD_SIZE + 36];
    brpc::H2Settings h2_settings;
    h2_settings.header_table_size = 8192;
    h2_settings.max_concurrent_streams = 1024;
    h2_settings.stream_window_size= (1u << 29) - 1;
    const size_t nb = brpc::policy::SerializeH2Settings(h2_settings, settingsbuf + brpc::policy::FRAME_HEAD_SIZE);
    brpc::policy::SerializeFrameHead(settingsbuf, nb, brpc::policy::H2_FRAME_SETTINGS, 0, 0);
    butil::IOBuf buf;
    buf.append(settingsbuf, brpc::policy::FRAME_HEAD_SIZE + nb);

    brpc::policy::H2Context* ctx = new brpc::policy::H2Context(_socket.get(), nullptr);
    CHECK_EQ(ctx->Init(), 0);
    _socket->initialize_parsing_context(&ctx);
    ctx->_conn_state = brpc::policy::H2_CONNECTION_READY;
    // parse settings
    brpc::policy::ParseH2Message(&buf, _socket.get(), false, nullptr);

    butil::IOPortal response_buf;
    CHECK_EQ(response_buf.append_from_file_descriptor(_pipe_fds[0], 1024),
             (ssize_t)brpc::policy::FRAME_HEAD_SIZE);
    brpc::policy::H2FrameHead frame_head;
    butil::IOBufBytesIterator it(response_buf);
    ctx->ConsumeFrameHead(it, &frame_head);
    CHECK_EQ(frame_head.type, brpc::policy::H2_FRAME_SETTINGS);
    CHECK_EQ(frame_head.flags, 0x01 /* H2_FLAGS_ACK */);
    CHECK_EQ(frame_head.stream_id, 0);
    ASSERT_TRUE(ctx->_remote_settings.header_table_size == 8192);
    ASSERT_TRUE(ctx->_remote_settings.max_concurrent_streams == 1024);
    ASSERT_TRUE(ctx->_remote_settings.stream_window_size == (1u << 29) - 1);
}

TEST_F(HttpTest, http2_header_list_size_limit) {
    // HPACK bomb regression: 1-byte indexed references to a large
    // dynamic-table entry amplify a tiny HEADERS frame into an unbounded
    // decoded header list. SETTINGS_MAX_HEADER_LIST_SIZE is advertise-but-
    // never-enforce without the fix, so ConsumeHeaders accepts the overflow.
    // The default must be bounded, not unlimited.
    brpc::H2Settings default_settings;
    ASSERT_EQ(brpc::H2Settings::DEFAULT_MAX_HEADER_LIST_SIZE,
              default_settings.max_header_list_size);

    brpc::policy::H2Context* ctx =
        new brpc::policy::H2Context(_socket.get(), nullptr);
    CHECK_EQ(ctx->Init(), 0);
    _socket->initialize_parsing_context(&ctx);
    // Tiny limit so the amplification is visible in a few bytes.
    ctx->_unack_local_settings.max_header_list_size = 4096;

    brpc::policy::H2StreamContext sctx(false);
    sctx.Init(ctx, 1);

    // Literal header field with incremental indexing: name "x", value 3000
    // bytes, entry size = 3000 + 1 + 32 = 3033, which fits both the dynamic
    // table (4096) and the decoded-list budget (4096).
    butil::IOBuf buf;
    const uint8_t literal_prefix[] = { 0x40, 0x01, 'x', 0x7F, 0xB9, 0x16 };
    buf.append(literal_prefix, sizeof(literal_prefix));
    buf.append(std::string(3000, 'v'));
    {
        butil::IOBufBytesIterator it(buf);
        ASSERT_EQ(0, sctx.ConsumeHeaders(it));
    }

    // One more header referencing the table entry (dynamic index 62) costs
    // another 3033 decoded bytes and must be refused: the decoded list would
    // reach 6066 > 4096.
    butil::IOBuf ref_buf;
    const uint8_t indexed_ref[] = { 0xBE };  // indexed entry 62
    ref_buf.append(indexed_ref, sizeof(indexed_ref));
    {
        butil::IOBufBytesIterator it(ref_buf);
        ASSERT_LT(sctx.ConsumeHeaders(it), 0);
    }

    // A list that stays within the limit keeps working.
    brpc::policy::H2StreamContext sctx2(false);
    sctx2.Init(ctx, 3);
    butil::IOBuf ok_buf;
    const uint8_t ok_prefix[] = { 0x40, 0x01, 'y', 0x01, 'v' };
    ok_buf.append(ok_prefix, sizeof(ok_prefix));
    {
        butil::IOBufBytesIterator it(ok_buf);
        ASSERT_EQ(0, sctx2.ConsumeHeaders(it));
    }
}

TEST_F(HttpTest, h2_header_list_budget_resets_per_block) {
    // The decoded header-list budget is per header block (RFC 7540
    // section 10.5.1): trailing headers on the same stream start a fresh
    // block. The counter must be reset at the start of a new block, otherwise
    // legit trailers are rejected once the first block used most of the
    // budget.
    brpc::policy::H2Context* ctx =
        new brpc::policy::H2Context(_socket.get(), nullptr);
    CHECK_EQ(ctx->Init(), 0);
    _socket->initialize_parsing_context(&ctx);
    ctx->_unack_local_settings.max_header_list_size = 4096;

    brpc::policy::H2StreamContext* sctx =
        new brpc::policy::H2StreamContext(false);
    sctx->Init(ctx, 1);

    // First block: a 3000-byte header costs 3033 of the 4096 budget.
    butil::IOBuf first;
    const uint8_t p1[] = { 0x40, 0x01, 'x', 0x7F, 0xB9, 0x16 };
    first.append(p1, sizeof(p1));
    first.append(std::string(3000, 'v'));
    butil::IOBufBytesIterator it1(first);
    ASSERT_EQ(0, sctx->ConsumeHeaders(it1));

    // Second block (trailers) on the same stream: a 2000-byte header (2033
    // bytes) exceeds the remaining budget (4096 - 3033 = 1063) but must be
    // accepted because its counter starts at zero.
    butil::IOBuf second;
    const uint8_t p2[] = { 0x40, 0x01, 'x', 0x7F, 0xD1, 0x0E };
    second.append(p2, sizeof(p2));
    second.append(std::string(2000, 'v'));
    butil::IOBufBytesIterator it2(second);
    brpc::policy::H2FrameHead head;
    head.payload_size = second.size();
    head.type = brpc::policy::H2_FRAME_HEADERS;
    head.flags = 0x4;  // H2_FLAGS_END_HEADERS
    head.stream_id = 1;
    const brpc::policy::H2ParseResult res =
        sctx->OnHeaders(it2, head, second.size(), 0);
    ASSERT_TRUE(res.is_ok());
    delete sctx;
}

// Literal header field with a new name, with both lengths in a single 7-bit
// prefix octet. `first_octet` selects the representation: 0x00 is "without
// indexing" (RFC 7541 6.2.2), 0x40 is "with incremental indexing" (6.2.1)
// which also adds the field to the dynamic table.
// 0x80 of a length octet is the Huffman flag and a length of 128 or more needs
// the multi-octet form, so refuse what does not fit instead of emitting a
// corrupt header block.
void AppendLiteralHeader(butil::IOBuf* out, const std::string& name,
                         const std::string& value, uint8_t first_octet = 0x00) {
    ASSERT_LT(name.size(), 0x80u);
    ASSERT_LT(value.size(), 0x80u);
    uint8_t prefix[] = { first_octet, (uint8_t)name.size() };
    out->append(prefix, sizeof(prefix));
    out->append(name);
    uint8_t value_len = (uint8_t)value.size();
    out->append(&value_len, 1);
    out->append(value);
}

// Feed `payload` to `sctx` as one complete HEADERS block, the way
// H2Context::Consume() would. A non-zero stream_id in the result means the
// frame handler asked for a RST_STREAM, a zero one means a GOAWAY that closes
// the whole connection.
brpc::policy::H2ParseResult ConsumeHeadersBlock(
        brpc::policy::H2StreamContext* sctx, const butil::IOBuf& payload,
        int stream_id) {
    brpc::policy::H2FrameHead head;
    head.payload_size = payload.size();
    head.type = brpc::policy::H2_FRAME_HEADERS;
    head.flags = 0x4;  // H2_FLAGS_END_HEADERS
    head.stream_id = stream_id;
    butil::IOBufBytesIterator it(payload);
    return sctx->OnHeaders(it, head, payload.size(), 0);
}

TEST_F(HttpTest, h2_too_many_headers) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_http_max_header_count = 8;

    brpc::policy::H2Context* ctx =
        new brpc::policy::H2Context(_socket.get(), nullptr);
    CHECK_EQ(ctx->Init(), 0);
    _socket->initialize_parsing_context(&ctx);

    {
        std::unique_ptr<brpc::policy::H2StreamContext> sctx(
            new brpc::policy::H2StreamContext(false));
        sctx->Init(ctx, 1);
        butil::IOBuf payload;
        for (int i = 0; i < 8; ++i) {
            AppendLiteralHeader(&payload, "h" + std::to_string(i), "v");
        }
        brpc::policy::H2ParseResult res =
            ConsumeHeadersBlock(sctx.get(), payload, 1);
        ASSERT_TRUE(res.is_ok()) << brpc::H2ErrorToString(res.error());
        ASSERT_EQ(8u, sctx->header().HeaderCount());
    }
    {
        std::unique_ptr<brpc::policy::H2StreamContext> sctx(
            new brpc::policy::H2StreamContext(false));
        sctx->Init(ctx, 3);
        butil::IOBuf payload;
        for (int i = 0; i < 9; ++i) {
            AppendLiteralHeader(&payload, "h" + std::to_string(i), "v");
        }
        // Refusing the request must not cost the connection its other
        // streams, so the frame handler asks for a RST_STREAM (non-zero
        // stream_id) rather than a GOAWAY.
        brpc::policy::H2ParseResult res =
            ConsumeHeadersBlock(sctx.get(), payload, 3);
        ASSERT_FALSE(res.is_ok());
        ASSERT_EQ(brpc::H2_ENHANCE_YOUR_CALM, res.error());
        ASSERT_EQ(3, res.stream_id());
    }
}

TEST_F(HttpTest, h2_too_many_queries_in_path) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_http_max_query_count = 4;

    brpc::policy::H2Context* ctx =
        new brpc::policy::H2Context(_socket.get(), nullptr);
    CHECK_EQ(ctx->Init(), 0);
    _socket->initialize_parsing_context(&ctx);

    {
        std::unique_ptr<brpc::policy::H2StreamContext> sctx(
            new brpc::policy::H2StreamContext(false));
        sctx->Init(ctx, 1);
        butil::IOBuf payload;
        AppendLiteralHeader(&payload, ":path", "/s?a=1&b=2&c=3&d=4");
        brpc::policy::H2ParseResult res =
            ConsumeHeadersBlock(sctx.get(), payload, 1);
        ASSERT_TRUE(res.is_ok()) << brpc::H2ErrorToString(res.error());
    }
    {
        std::unique_ptr<brpc::policy::H2StreamContext> sctx(
            new brpc::policy::H2StreamContext(false));
        sctx->Init(ctx, 3);
        butil::IOBuf payload;
        AppendLiteralHeader(&payload, ":path", "/s?a=1&b=2&c=3&d=4&e=5");
        brpc::policy::H2ParseResult res =
            ConsumeHeadersBlock(sctx.get(), payload, 3);
        ASSERT_FALSE(res.is_ok());
        ASSERT_EQ(brpc::H2_ENHANCE_YOUR_CALM, res.error());
        ASSERT_EQ(3, res.stream_id());
    }
}

// A refused header block still has to be fed to the HPACK decoder in full.
// The dynamic table belongs to the connection, so dropping the tail of a block
// would leave it out of step with the encoding table of the peer and turn
// every later block into garbage, which is why RFC 9113 section 10.5.1 says
// the field block MUST be processed unless the connection is closed.
TEST_F(HttpTest, h2_refused_header_block_keeps_hpack_in_sync) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_http_max_header_count = 2;

    brpc::policy::H2Context* ctx =
        new brpc::policy::H2Context(_socket.get(), nullptr);
    CHECK_EQ(ctx->Init(), 0);
    _socket->initialize_parsing_context(&ctx);

    // Four headers with incremental indexing, two of them past the limit.
    std::unique_ptr<brpc::policy::H2StreamContext> sctx(
        new brpc::policy::H2StreamContext(false));
    sctx->Init(ctx, 1);
    butil::IOBuf payload;
    AppendLiteralHeader(&payload, "a", "1", 0x40);
    AppendLiteralHeader(&payload, "b", "2", 0x40);
    AppendLiteralHeader(&payload, "c", "3", 0x40);
    AppendLiteralHeader(&payload, "d", "4", 0x40);
    brpc::policy::H2ParseResult res =
        ConsumeHeadersBlock(sctx.get(), payload, 1);
    ASSERT_FALSE(res.is_ok());
    ASSERT_EQ(brpc::H2_ENHANCE_YOUR_CALM, res.error());
    ASSERT_EQ(1, res.stream_id());
    // Everything after the offending field is decoded but thrown away.
    ASSERT_EQ(3u, sctx->header().HeaderCount());

    // The static table ends at index 61, so 62 names the newest dynamic entry.
    // That is "d" only because decoding ran to the end of the block; had it
    // stopped at the limit, 62 would still be "c".
    std::unique_ptr<brpc::policy::H2StreamContext> sctx2(
        new brpc::policy::H2StreamContext(false));
    sctx2->Init(ctx, 3);
    butil::IOBuf indexed;
    const uint8_t indexed_field[] = { 0x80 | 62 };  // Indexed Header Field
    indexed.append(indexed_field, sizeof(indexed_field));
    brpc::policy::H2ParseResult res2 =
        ConsumeHeadersBlock(sctx2.get(), indexed, 3);
    ASSERT_TRUE(res2.is_ok()) << brpc::H2ErrorToString(res2.error());
    const std::string* value = sctx2->header().GetHeader("d");
    ASSERT_TRUE(value != nullptr);
    ASSERT_EQ("4", *value);
}

// RFC 9113 section 8.1.1: "Malformed requests or responses that are detected
// MUST be treated as a stream error (Section 5.4.2) of type PROTOCOL_ERROR."
// A bad pseudo-header says nothing about the health of the connection, so it
// must not cost the other streams theirs. :path has its own case table in
// HttpTest.http2_reject_path_not_starting_with_slash.
TEST_F(HttpTest, h2_malformed_pseudo_header_resets_stream_only) {
    struct MalformedField {
        const char* name;
        const char* value;
    };
    MalformedField malformed[] = {
        { ":method", "NOSUCH" },
        { ":status", "20x" },
        { ":nosuchheader", "1" },  // 8.3: undefined pseudo-header
    };

    brpc::policy::H2Context* ctx =
        new brpc::policy::H2Context(_socket.get(), nullptr);
    CHECK_EQ(ctx->Init(), 0);
    _socket->initialize_parsing_context(&ctx);

    int stream_id = 1;
    for (const auto& bad : malformed) {
        std::unique_ptr<brpc::policy::H2StreamContext> sctx(
            new brpc::policy::H2StreamContext(false));
        sctx->Init(ctx, stream_id);
        butil::IOBuf payload;
        AppendLiteralHeader(&payload, bad.name, bad.value);
        brpc::policy::H2ParseResult res =
            ConsumeHeadersBlock(sctx.get(), payload, stream_id);
        std::string desc = std::string(bad.name) + '=' + bad.value;
        ASSERT_FALSE(res.is_ok()) << desc;
        ASSERT_EQ(brpc::H2_PROTOCOL_ERROR, res.error())
            << desc << ": " << brpc::H2ErrorToString(res.error());
        ASSERT_EQ(stream_id, res.stream_id()) << desc;
        stream_id += 2;
    }

    // A malformed block is drained like any other refusal, so a field that
    // follows the bad pseudo-header still reaches the dynamic table. RFC 9113
    // section 4.3 leaves no choice here: only a decoding error may take down
    // the connection, so everything else has to be decoded to the end.
    std::unique_ptr<brpc::policy::H2StreamContext> sctx(
        new brpc::policy::H2StreamContext(false));
    sctx->Init(ctx, stream_id);
    butil::IOBuf payload;
    AppendLiteralHeader(&payload, ":path", "foo");
    AppendLiteralHeader(&payload, "after-the-bad-one", "1", 0x40);
    brpc::policy::H2ParseResult res =
        ConsumeHeadersBlock(sctx.get(), payload, stream_id);
    ASSERT_EQ(brpc::H2_PROTOCOL_ERROR, res.error());
    ASSERT_EQ(stream_id, res.stream_id());

    stream_id += 2;
    std::unique_ptr<brpc::policy::H2StreamContext> sctx2(
        new brpc::policy::H2StreamContext(false));
    sctx2->Init(ctx, stream_id);
    butil::IOBuf indexed;
    const uint8_t indexed_field[] = { 0x80 | 62 };  // newest dynamic entry
    indexed.append(indexed_field, sizeof(indexed_field));
    brpc::policy::H2ParseResult res2 =
        ConsumeHeadersBlock(sctx2.get(), indexed, stream_id);
    ASSERT_TRUE(res2.is_ok()) << brpc::H2ErrorToString(res2.error());
    const std::string* value = sctx2->header().GetHeader("after-the-bad-one");
    ASSERT_TRUE(value != nullptr);
    ASSERT_EQ("1", *value);
}

// RFC 9113 section 8.3: in a header block the pseudo-headers come before the
// regular fields, none of them is repeated, and those defined for requests do
// not appear in responses or the reverse.
TEST_F(HttpTest, h2_misplaced_pseudo_header_resets_stream) {
    const uint8_t END_HEADERS = 0x4;
    brpc::Socket* const server = _socket.get();
    brpc::Socket* const client = _h2_client_sock.get();
    for (brpc::Socket* sock : { server, client }) {
        brpc::policy::H2Context* ctx =
            new brpc::policy::H2Context(sock, nullptr);
        ASSERT_EQ(0, ctx->Init());
        sock->initialize_parsing_context(&ctx);
    }

    struct HeaderBlock {
        brpc::Socket* receiver;
        bool valid;
        std::vector<std::pair<std::string, std::string>> fields;
    };
    const HeaderBlock blocks[] = {
        { server, true, { { ":method", "POST" }, { ":scheme", "http" },
                          { ":path", "/a" }, { ":authority", "a" },
                          { "content-type", "text/plain" }, { "x-a", "1" } } },
        // Repeated.
        { server, false, { { ":method", "GET" }, { ":method", "POST" } } },
        { server, false, { { ":scheme", "http" }, { ":scheme", "https" } } },
        { server, false, { { ":path", "/a" }, { ":path", "/b" } } },
        { server, false, { { ":authority", "a" }, { ":authority", "b" } } },
        { client, false, { { ":status", "200" }, { ":status", "404" } } },
        // After a regular field.
        { server, false, { { "x-a", "1" }, { ":path", "/a" } } },
        { server, false, { { "content-type", "a/b" }, { ":path", "/a" } } },
        { client, false, { { "x-a", "1" }, { ":status", "200" } } },
        // Wrong direction.
        { server, false, { { ":path", "/a" }, { ":status", "200" } } },
        { client, false, { { ":status", "200" }, { ":method", "GET" } } },
        { client, false, { { ":status", "200" }, { ":scheme", "http" } } },
        { client, false, { { ":status", "200" }, { ":path", "/a" } } },
        { client, false, { { ":status", "200" }, { ":authority", "a" } } },
        // Right direction, bad value.
        { client, false, { { ":status", "20x" } } },
    };
    int stream_id = 1;
    for (const auto& block : blocks) {
        brpc::policy::H2Context* ctx = static_cast<brpc::policy::H2Context*>(
            block.receiver->parsing_context());
        // The first `cut` fields are in a HEADERS frame and the others, if
        // any, in a CONTINUATION frame.
        for (size_t cut = 1; cut <= block.fields.size(); ++cut) {
            butil::IOBuf part1;
            butil::IOBuf part2;
            std::string desc = (block.receiver == server ? "server" : "client");
            for (size_t i = 0; i < block.fields.size(); ++i) {
                const std::string& name = block.fields[i].first;
                const std::string& value = block.fields[i].second;
                AppendLiteralHeader(i < cut ? &part1 : &part2, name, value);
                desc += (i == cut ? " | " : " ") + name + '=' + value;
            }
            brpc::policy::H2StreamContext sctx(false);
            sctx.Init(ctx, stream_id);
            brpc::policy::H2FrameHead head;
            head.payload_size = part1.size();
            head.type = brpc::policy::H2_FRAME_HEADERS;
            head.flags = (part2.empty() ? END_HEADERS : 0);
            head.stream_id = stream_id;
            butil::IOBufBytesIterator it1(part1);
            brpc::policy::H2ParseResult res =
                sctx.OnHeaders(it1, head, part1.size(), 0);
            if (!part2.empty()) {
                ASSERT_TRUE(res.is_ok()) << desc;
                head.payload_size = part2.size();
                head.type = brpc::policy::H2_FRAME_CONTINUATION;
                head.flags = END_HEADERS;
                butil::IOBufBytesIterator it2(part2);
                res = sctx.OnContinuation(it2, head);
            }
            EXPECT_EQ(block.valid ? brpc::H2_NO_ERROR : brpc::H2_PROTOCOL_ERROR,
                      res.error()) << desc;
            EXPECT_EQ(block.valid ? 0 : stream_id, res.stream_id()) << desc;
            stream_id += 2;
        }
    }

    // Each header block starts anew. A response can have several of them:
    // interim response, final response, trailers.
    brpc::policy::H2StreamContext sctx(false);
    sctx.Init(static_cast<brpc::policy::H2Context*>(client->parsing_context()),
              stream_id);
    butil::IOBuf interim;
    AppendLiteralHeader(&interim, ":status", "103");
    AppendLiteralHeader(&interim, "x-a", "1");
    ASSERT_TRUE(ConsumeHeadersBlock(&sctx, interim, stream_id).is_ok());
    butil::IOBuf headers;
    AppendLiteralHeader(&headers, ":status", "200");
    AppendLiteralHeader(&headers, "content-type", "application/grpc");
    ASSERT_TRUE(ConsumeHeadersBlock(&sctx, headers, stream_id).is_ok());
    butil::IOBuf trailers;
    AppendLiteralHeader(&trailers, "grpc-status", "0");
    ASSERT_TRUE(ConsumeHeadersBlock(&sctx, trailers, stream_id).is_ok());
    ASSERT_EQ(200, sctx.header().status_code());
    ASSERT_TRUE(sctx.header().GetHeader("grpc-status") != nullptr);
}

// ConsumeHeaders() can be called right after Init(), without OnHeaders().
TEST_F(HttpTest, h2_consume_pseudo_headers_after_init) {
    brpc::policy::H2Context* server_ctx =
        new brpc::policy::H2Context(_socket.get(), nullptr);
    ASSERT_EQ(0, server_ctx->Init());
    _socket->initialize_parsing_context(&server_ctx);
    brpc::policy::H2StreamContext request(false);
    request.Init(server_ctx, 1);
    butil::IOBuf request_buf;
    AppendLiteralHeader(&request_buf, ":method", "POST");
    AppendLiteralHeader(&request_buf, ":path", "/a");
    AppendLiteralHeader(&request_buf, "x-a", "1");
    butil::IOBufBytesIterator request_it(request_buf);
    ASSERT_EQ(0, request.ConsumeHeaders(request_it));
    EXPECT_EQ(brpc::H2_NO_ERROR, request._rejected_error);
    EXPECT_EQ(brpc::HTTP_METHOD_POST, request.header().method());
    EXPECT_EQ("/a", request.header().uri().path());
    EXPECT_TRUE(request.header().GetHeader("x-a") != nullptr);

    brpc::policy::H2Context* client_ctx =
        new brpc::policy::H2Context(_h2_client_sock.get(), nullptr);
    ASSERT_EQ(0, client_ctx->Init());
    _h2_client_sock->initialize_parsing_context(&client_ctx);
    brpc::policy::H2StreamContext response(false);
    response.Init(client_ctx, 1);
    butil::IOBuf response_buf;
    AppendLiteralHeader(&response_buf, ":status", "404");
    AppendLiteralHeader(&response_buf, "x-a", "1");
    butil::IOBufBytesIterator response_it(response_buf);
    ASSERT_EQ(0, response.ConsumeHeaders(response_it));
    EXPECT_EQ(brpc::H2_NO_ERROR, response._rejected_error);
    EXPECT_EQ(404, response.header().status_code());
    EXPECT_TRUE(response.header().GetHeader("x-a") != nullptr);
}

// RFC 9113 section 8.2.1: a field name must not contain 0x00-0x20, 0x7f-0xff
// or a colon that does not start a pseudo-header, and a field value must not
// contain NUL, LF or CR. A message with such a field is malformed, whichever
// side receives it.
TEST_F(HttpTest, h2_field_with_prohibited_character_resets_stream) {
    const std::pair<std::string, std::string> malformed[] = {
        { "x-a", "1\r2" },
        { "x-a", "1\n2" },
        { "x-a", std::string("1\0" "2", 3) },
        { "content-type", "text/plain\r\nx-b: 1" },
        { std::string("x\0a", 3), "1" },
        { "x\x1f" "a", "1" },
        { "x a", "1" },
        { "x:a", "1" },
        { "x\x7f" "a", "1" },
        { "x\x80" "a", "1" },
        { "x\xff" "a", "1" },
        { ":authority", "127.0.0.1\r\nx-b: 1" },
        { ":path", std::string("/a\0b", 4) },
        { ":path", "/a\r\nx-b: 1" },
    };
    for (brpc::Socket* sock : { _socket.get(), _h2_client_sock.get() }) {
        brpc::policy::H2Context* ctx =
            new brpc::policy::H2Context(sock, nullptr);
        ASSERT_EQ(0, ctx->Init());
        sock->initialize_parsing_context(&ctx);
        const std::string side = ctx->is_server_side() ? "server " : "client ";

        int stream_id = 1;
        for (const auto& bad : malformed) {
            const std::string desc = side +
                butil::ToPrintableString(bad.first) + '=' +
                butil::ToPrintableString(bad.second);
            // The bad field and the one after it both enter the dynamic table.
            brpc::policy::H2StreamContext sctx(false);
            sctx.Init(ctx, stream_id);
            butil::IOBuf payload;
            AppendLiteralHeader(&payload, bad.first, bad.second, 0x40);
            AppendLiteralHeader(&payload, "after-the-bad-one", "1", 0x40);
            brpc::policy::H2ParseResult res =
                ConsumeHeadersBlock(&sctx, payload, stream_id);
            ASSERT_FALSE(res.is_ok()) << desc;
            ASSERT_EQ(brpc::H2_PROTOCOL_ERROR, res.error())
                << desc << ": " << brpc::H2ErrorToString(res.error());
            ASSERT_EQ(stream_id, res.stream_id()) << desc;
            stream_id += 2;

            // Index 62 is the newest dynamic entry, the good field.
            brpc::policy::H2StreamContext sctx2(false);
            sctx2.Init(ctx, stream_id);
            const uint8_t good_field[] = { 0x80 | 62 };
            payload.clear();
            payload.append(good_field, sizeof(good_field));
            res = ConsumeHeadersBlock(&sctx2, payload, stream_id);
            ASSERT_TRUE(res.is_ok()) << desc;
            ASSERT_TRUE(sctx2.header().GetHeader("after-the-bad-one") != nullptr)
                << desc;
            stream_id += 2;

            // Index 63 is the bad field, which is refused again.
            brpc::policy::H2StreamContext sctx3(false);
            sctx3.Init(ctx, stream_id);
            const uint8_t bad_field[] = { 0x80 | 63 };
            payload.clear();
            payload.append(bad_field, sizeof(bad_field));
            res = ConsumeHeadersBlock(&sctx3, payload, stream_id);
            ASSERT_EQ(brpc::H2_PROTOCOL_ERROR, res.error()) << desc;
            ASSERT_EQ(stream_id, res.stream_id()) << desc;
            stream_id += 2;
        }

        // Everything else is still accepted: the visible ASCII characters next
        // to the prohibited ranges in a name, HTAB and obs-text in a value.
        brpc::policy::H2StreamContext sctx(false);
        sctx.Init(ctx, stream_id);
        butil::IOBuf payload;
        AppendLiteralHeader(&payload, "x!~", "a\tb \xe4\xbd\xa0");
        brpc::policy::H2ParseResult res =
            ConsumeHeadersBlock(&sctx, payload, stream_id);
        ASSERT_TRUE(res.is_ok()) << side << brpc::H2ErrorToString(res.error());
        const std::string* value = sctx.header().GetHeader("x!~");
        ASSERT_TRUE(value != nullptr);
        ASSERT_EQ("a\tb \xe4\xbd\xa0", *value);
    }
}

TEST_F(HttpTest, h2_oversized_single_headers_block_rejected) {
    // A single HEADERS frame whose decoded header list exceeds
    // max_header_list_size must be rejected at the block boundary (before
    // any CONTINUATION), not accepted into _remaining_header_fragment.
    brpc::policy::H2Context* ctx =
        new brpc::policy::H2Context(_socket.get(), nullptr);
    CHECK_EQ(ctx->Init(), 0);
    _socket->initialize_parsing_context(&ctx);
    ctx->_unack_local_settings.max_header_list_size = 64;

    brpc::policy::H2StreamContext* sctx =
        new brpc::policy::H2StreamContext(false);
    sctx->Init(ctx, 1);

    // One literal-with-incremental-indexing header with a 200-byte value:
    // its decoded cost (200 + 1 + 32 = 233) exceeds the 64-byte budget.
    butil::IOBuf payload;
    const uint8_t p[] = { 0x40, 0x01, 'x', 0x7F, 0xC1, 0x01 };
    payload.append(p, sizeof(p));
    payload.append(std::string(200, 'v'));
    butil::IOBufBytesIterator it(payload);
    brpc::policy::H2FrameHead head;
    head.payload_size = payload.size();
    head.type = brpc::policy::H2_FRAME_HEADERS;
    head.flags = 0x4;  // H2_FLAGS_END_HEADERS
    head.stream_id = 1;
    const brpc::policy::H2ParseResult res =
        sctx->OnHeaders(it, head, payload.size(), 0);
    ASSERT_FALSE(res.is_ok());
    delete sctx;
}

void AppendH2Frame(butil::IOBuf* out, brpc::policy::H2FrameType type,
                   uint8_t flags, int stream_id, const butil::IOBuf& payload) {
    char headbuf[brpc::policy::FRAME_HEAD_SIZE];
    brpc::policy::SerializeFrameHead(headbuf, payload.size(), type, flags,
                                     stream_id);
    out->append(headbuf, sizeof(headbuf));
    out->append(payload);
}

// HEADERS without END_STREAM, then DATA, then the trailer section in a
// HEADERS frame with END_STREAM.
void MakeH2RequestWithTrailers(butil::IOBuf* out, int stream_id,
                               const butil::IOBuf& trailers) {
    const uint8_t END_STREAM = 0x1;
    const uint8_t END_HEADERS = 0x4;
    butil::IOBuf headers;
    AppendLiteralHeader(&headers, ":method", "POST");
    AppendLiteralHeader(&headers, ":scheme", "http");
    AppendLiteralHeader(&headers, ":path", "/EchoService/Echo");
    AppendLiteralHeader(&headers, ":authority", "127.0.0.1");
    AppendLiteralHeader(&headers, "content-type", "application/json");
    AppendLiteralHeader(&headers, "x-forwarded-for", "10.0.0.1");
    AppendH2Frame(out, brpc::policy::H2_FRAME_HEADERS, END_HEADERS,
                  stream_id, headers);
    butil::IOBuf body;
    body.append("{\"message\":\"hello\"}");
    AppendH2Frame(out, brpc::policy::H2_FRAME_DATA, 0, stream_id, body);
    AppendH2Frame(out, brpc::policy::H2_FRAME_HEADERS,
                  END_HEADERS | END_STREAM, stream_id, trailers);
}

// RFC 9110 section 6.5.1: a trailer field must not be merged into the header
// section. A front-end only rewrites the header section of a request, so a
// field taken from the trailers would be smuggled past it, the same way as
// HTTP/1 chunked trailers before they were dropped. RFC 9113 section 8.1:
// trailers must not carry pseudo-header fields.
TEST_F(HttpTest, h2_request_trailers_not_merged_into_header) {
    brpc::policy::H2Context* ctx =
        new brpc::policy::H2Context(_socket.get(), &_server);
    ASSERT_EQ(0, ctx->Init());
    _socket->initialize_parsing_context(&ctx);
    ASSERT_TRUE(ctx->is_server_side());
    ctx->_conn_state = brpc::policy::H2_CONNECTION_READY;

    butil::IOBuf trailers;
    AppendLiteralHeader(&trailers, "x-forwarded-for", "6.6.6.6");
    AppendLiteralHeader(&trailers, "authorization", "Bearer smuggled");
    butil::IOBuf frames;
    MakeH2RequestWithTrailers(&frames, 1, trailers);
    brpc::ParseResult pr = brpc::policy::ParseH2Message(
        &frames, _socket.get(), false, &_server);
    ASSERT_TRUE(pr.is_ok());
    ASSERT_TRUE(frames.empty());
    brpc::policy::H2StreamContext* msg =
        static_cast<brpc::policy::H2StreamContext*>(pr.message());
    ASSERT_TRUE(msg != nullptr);
    const std::string* xff = msg->header().GetHeader("x-forwarded-for");
    ASSERT_TRUE(xff != nullptr);
    EXPECT_EQ("10.0.0.1", *xff);
    EXPECT_TRUE(msg->header().GetHeader("authorization") == nullptr);
    EXPECT_EQ("/EchoService/Echo", msg->header().uri().path());
    EXPECT_EQ("{\"message\":\"hello\"}", msg->body().to_string());
    msg->Destroy();

    // A pseudo-header in the trailers makes the request malformed. It must
    // not be applied to the request either.
    trailers.clear();
    AppendLiteralHeader(&trailers, ":path", "/status");
    frames.clear();
    MakeH2RequestWithTrailers(&frames, 3, trailers);
    pr = brpc::policy::ParseH2Message(&frames, _socket.get(), false, &_server);
    ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
    ASSERT_TRUE(frames.empty());
    ASSERT_TRUE(ctx->FindStream(3) == nullptr);
}

// RFC 9113 section 6.10: a HEADERS frame that does not carry END_HEADERS must
// be followed by a CONTINUATION frame for the same stream, and a CONTINUATION
// frame is only meaningful inside a header block. A CONTINUATION arriving
// after END_HEADERS is decoded into the request header section, which is the
// smuggling primitive that dropping request trailers closed off, so it has to
// be refused as a connection error.
TEST_F(HttpTest, h2_continuation_must_continue_a_header_block) {
    const uint8_t END_STREAM = 0x1;
    const uint8_t END_HEADERS = 0x4;

    brpc::policy::H2Context* ctx =
        new brpc::policy::H2Context(_socket.get(), &_server);
    ASSERT_EQ(0, ctx->Init());
    _socket->initialize_parsing_context(&ctx);
    ASSERT_TRUE(ctx->is_server_side());
    ctx->_conn_state = brpc::policy::H2_CONNECTION_READY;

    butil::IOBuf body;
    body.append("{\"message\":\"hello\"}");

    // A header block legitimately split over HEADERS + CONTINUATION keeps
    // working and both parts land in the header section.
    butil::IOBuf part1;
    AppendLiteralHeader(&part1, ":method", "POST");
    AppendLiteralHeader(&part1, ":scheme", "http");
    AppendLiteralHeader(&part1, ":path", "/EchoService/Echo");
    butil::IOBuf part2;
    AppendLiteralHeader(&part2, ":authority", "127.0.0.1");
    AppendLiteralHeader(&part2, "content-type", "application/json");
    AppendLiteralHeader(&part2, "x-forwarded-for", "10.0.0.1");
    butil::IOBuf frames;
    AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, 0, 1, part1);
    AppendH2Frame(&frames, brpc::policy::H2_FRAME_CONTINUATION, END_HEADERS,
                  1, part2);
    AppendH2Frame(&frames, brpc::policy::H2_FRAME_DATA, END_STREAM, 1, body);
    brpc::ParseResult pr = brpc::policy::ParseH2Message(
        &frames, _socket.get(), false, &_server);
    ASSERT_TRUE(pr.is_ok());
    ASSERT_TRUE(frames.empty());
    brpc::policy::H2StreamContext* msg =
        static_cast<brpc::policy::H2StreamContext*>(pr.message());
    ASSERT_TRUE(msg != nullptr);
    EXPECT_EQ("/EchoService/Echo", msg->header().uri().path());
    const std::string* xff = msg->header().GetHeader("x-forwarded-for");
    ASSERT_TRUE(xff != nullptr);
    EXPECT_EQ("10.0.0.1", *xff);
    msg->Destroy();

    // A CONTINUATION after END_HEADERS must close the connection instead of
    // adding `authorization' to a header section that was already complete.
    butil::IOBuf headers;
    AppendLiteralHeader(&headers, ":method", "POST");
    AppendLiteralHeader(&headers, ":scheme", "http");
    AppendLiteralHeader(&headers, ":path", "/EchoService/Echo");
    AppendLiteralHeader(&headers, ":authority", "127.0.0.1");
    AppendLiteralHeader(&headers, "content-type", "application/json");
    butil::IOBuf smuggled;
    AppendLiteralHeader(&smuggled, "authorization", "Bearer smuggled");
    frames.clear();
    AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, END_HEADERS, 3,
                  headers);
    AppendH2Frame(&frames, brpc::policy::H2_FRAME_CONTINUATION, END_HEADERS,
                  3, smuggled);
    AppendH2Frame(&frames, brpc::policy::H2_FRAME_DATA, END_STREAM, 3, body);
    pr = brpc::policy::ParseH2Message(&frames, _socket.get(), false, &_server);
    ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
    brpc::policy::H2StreamContext* sctx = ctx->FindStream(3);
    ASSERT_TRUE(sctx != nullptr);
    EXPECT_TRUE(sctx->header().GetHeader("authorization") == nullptr);

    // A frame of another type inside an open header block is a connection
    // error too, the header block of a stream cannot be interleaved.
    frames.clear();
    AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, 0, 5, part1);
    AppendH2Frame(&frames, brpc::policy::H2_FRAME_DATA, END_STREAM, 5, body);
    pr = brpc::policy::ParseH2Message(&frames, _socket.get(), false, &_server);
    ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());

    // Same for a frame type this side does not know: it has no handler, so
    // the continuity check has to run before the handler is looked up for
    // the connection to be closed with GOAWAY(PROTOCOL_ERROR) rather than
    // by the unknown-type path. The case above left stream 5's header block
    // open on a connection that a real peer would have seen closed, start
    // from no open block so the GOAWAY below can only come from stream 7.
    ctx->_expect_continuation_stream_id = 0;
    int bytes_in_pipe = 0;
    ASSERT_EQ(0, ioctl(_pipe_fds[0], FIONREAD, &bytes_in_pipe));
    if (bytes_in_pipe > 0) {
        butil::IOPortal drained;
        ASSERT_EQ((ssize_t)bytes_in_pipe,
                  drained.append_from_file_descriptor(_pipe_fds[0],
                                                      bytes_in_pipe));
    }
    frames.clear();
    AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, 0, 7, part1);
    AppendH2Frame(&frames, static_cast<brpc::policy::H2FrameType>(0x0a), 0,
                  7, body);
    pr = brpc::policy::ParseH2Message(&frames, _socket.get(), false, &_server);
    ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
    ASSERT_EQ(0, ioctl(_pipe_fds[0], FIONREAD, &bytes_in_pipe));
    ASSERT_EQ((int)(brpc::policy::FRAME_HEAD_SIZE + 8), bytes_in_pipe);
    butil::IOPortal goaway_buf;
    ASSERT_EQ((ssize_t)bytes_in_pipe,
              goaway_buf.append_from_file_descriptor(_pipe_fds[0],
                                                     bytes_in_pipe));
    // Frame head is payload_size(3) | type(1) | flags(1) | stream_id(4),
    // the GOAWAY payload is last-stream-id(4) | error code(4).
    char goawaybuf[brpc::policy::FRAME_HEAD_SIZE + 8];
    ASSERT_EQ(sizeof(goawaybuf), goaway_buf.copy_to(goawaybuf,
                                                    sizeof(goawaybuf)));
    ASSERT_EQ(brpc::policy::H2_FRAME_GOAWAY,
              (brpc::policy::H2FrameType)goawaybuf[3]);
    uint32_t error_code = 0;
    memcpy(&error_code, goawaybuf + brpc::policy::FRAME_HEAD_SIZE + 4,
           sizeof(error_code));
    ASSERT_EQ((uint32_t)brpc::H2_PROTOCOL_ERROR,
              butil::NetToHost32(error_code));
}

struct ScopedPipeH2Context {
    butil::fd_guard read_fd;
    brpc::SocketUniquePtr sock;
    brpc::policy::H2Context* ctx = nullptr;

    ~ScopedPipeH2Context() {
        if (sock) {
            sock->SetFailed();
        }
    }

    void Init(brpc::Server* server, bool client_side = false) {
        int fds[2];
        ASSERT_EQ(0, pipe(fds));
        read_fd.reset(fds[0]);
        butil::fd_guard write_guard(fds[1]);
        brpc::SocketOptions options;
        options.fd = write_guard.release();
        if (client_side) {
            options.user = brpc::get_client_side_messenger();
        }
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        ASSERT_EQ(0, brpc::Socket::Address(id, &sock));
        sock->ReleaseAdditionalReference();
        ctx = new brpc::policy::H2Context(sock.get(), server);
        ASSERT_EQ(0, ctx->Init());
        sock->initialize_parsing_context(&ctx);
        ctx->_conn_state = brpc::policy::H2_CONNECTION_READY;
    }

    brpc::ParseResult Receive(brpc::policy::H2FrameType type, uint8_t flags,
                              int stream_id, const butil::IOBuf& payload) {
        butil::IOBuf frame;
        AppendH2Frame(&frame, type, flags, stream_id, payload);
        return brpc::policy::ParseH2Message(&frame, sock.get(), false, nullptr);
    }
};

struct ParsedH2Frame {
    brpc::policy::H2FrameType type;
    uint8_t flags;
    uint32_t stream_id;
    std::string payload;
};

static void ParseH2Frames(const std::string& raw,
                          std::vector<ParsedH2Frame>* out) {
    out->clear();
    size_t pos = 0;
    while (pos < raw.size()) {
        ASSERT_LE(pos + brpc::policy::FRAME_HEAD_SIZE, raw.size());
        const uint8_t* p = reinterpret_cast<const uint8_t*>(raw.data() + pos);
        const uint32_t len = ((uint32_t)p[0] << 16) |
                             ((uint32_t)p[1] << 8) | p[2];
        ParsedH2Frame f;
        f.type = static_cast<brpc::policy::H2FrameType>(p[3]);
        f.flags = p[4];
        uint32_t sid = 0;
        memcpy(&sid, p + 5, sizeof(sid));
        f.stream_id = butil::NetToHost32(sid) & 0x7FFFFFFF;
        pos += brpc::policy::FRAME_HEAD_SIZE;
        ASSERT_LE(pos + len, raw.size());
        f.payload.assign(raw.data() + pos, len);
        pos += len;
        out->push_back(std::move(f));
    }
}

static void ReadFramesFromPipe(int read_fd, std::vector<ParsedH2Frame>* out) {
    out->clear();
    int bytes_in_pipe = 0;
    ASSERT_EQ(0, ioctl(read_fd, FIONREAD, &bytes_in_pipe));
    if (bytes_in_pipe == 0) {
        return;
    }
    butil::IOPortal buf;
    ASSERT_EQ((ssize_t)bytes_in_pipe,
              buf.append_from_file_descriptor(read_fd, bytes_in_pipe));
    ParseH2Frames(buf.to_string(), out);
}

static void ExpectGoAwayFrame(const ParsedH2Frame& f,
                              brpc::H2Error expected_err) {
    ASSERT_EQ(brpc::policy::H2_FRAME_GOAWAY, f.type);
    ASSERT_EQ(0u, f.stream_id);
    ASSERT_GE(f.payload.size(), 8u);
    uint32_t error_code = 0;
    memcpy(&error_code, f.payload.data() + 4, sizeof(error_code));
    ASSERT_EQ((uint32_t)expected_err, butil::NetToHost32(error_code));
}

static void ExpectRstStreamFrame(const ParsedH2Frame& f,
                                 uint32_t expected_stream,
                                 brpc::H2Error expected_err) {
    ASSERT_EQ(brpc::policy::H2_FRAME_RST_STREAM, f.type);
    ASSERT_EQ(expected_stream, f.stream_id);
    ASSERT_EQ(4u, f.payload.size());
    uint32_t error_code = 0;
    memcpy(&error_code, f.payload.data(), sizeof(error_code));
    ASSERT_EQ((uint32_t)expected_err, butil::NetToHost32(error_code));
}

static void ExpectPingAckFrame(const ParsedH2Frame& f,
                               const std::string& expected_opaque) {
    ASSERT_EQ(brpc::policy::H2_FRAME_PING, f.type);
    ASSERT_EQ(0x1u, f.flags);
    ASSERT_EQ(0u, f.stream_id);
    ASSERT_EQ(expected_opaque, f.payload);
}

static void ExpectSettingsAckFrame(const ParsedH2Frame& f) {
    ASSERT_EQ(brpc::policy::H2_FRAME_SETTINGS, f.type);
    ASSERT_EQ(0x1u, f.flags);
    ASSERT_EQ(0u, f.stream_id);
    ASSERT_TRUE(f.payload.empty());
}

static void ExpectOnlyGoAway(int read_fd, brpc::H2Error expected_err) {
    std::vector<ParsedH2Frame> sent;
    ReadFramesFromPipe(read_fd, &sent);
    ASSERT_EQ(1u, sent.size());
    ExpectGoAwayFrame(sent[0], expected_err);
}

TEST_F(HttpTest, h2_continuation_frame_count_flood_rejected) {
    const uint8_t END_STREAM = 0x1;
    const uint8_t END_HEADERS = 0x4;

    butil::IOBuf headers;
    AppendLiteralHeader(&headers, ":method", "GET");
    AppendLiteralHeader(&headers, ":scheme", "http");
    AppendLiteralHeader(&headers, ":path", "/EchoService/Echo");
    AppendLiteralHeader(&headers, ":authority", "127.0.0.1");
    butil::IOBuf empty;

    {
        ScopedPipeH2Context h2;
        h2.Init(&_server);

        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, END_STREAM, 1,
                      headers);
        for (int i = 0; i < 127; ++i) {
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_CONTINUATION, 0, 1,
                          empty);
        }
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_CONTINUATION, END_HEADERS,
                      1, empty);
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_TRUE(pr.is_ok());
        ASSERT_NE(nullptr, pr.message());
        pr.message()->Destroy();
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_TRUE(sent.empty());
    }

    {
        ScopedPipeH2Context h2;
        h2.Init(&_server);

        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, 0, 1, headers);
        for (int i = 0; i < 129; ++i) {
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_CONTINUATION, 0, 1,
                          empty);
        }
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ExpectOnlyGoAway(h2.read_fd, brpc::H2_ENHANCE_YOUR_CALM);
    }

    {
        ScopedPipeH2Context h2;
        h2.Init(nullptr, /*client_side=*/true);

        butil::IOBuf resp_hdr;
        AppendLiteralHeader(&resp_hdr, ":status", "200");
        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, 0, 999,
                      resp_hdr);
        for (int i = 0; i < 129; ++i) {
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_CONTINUATION, 0, 999,
                          empty);
        }
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, nullptr);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ExpectOnlyGoAway(h2.read_fd, brpc::H2_ENHANCE_YOUR_CALM);
    }
}

TEST_F(HttpTest, h2_continuation_dynamic_table_update_flood_rejected) {
    {
        ScopedPipeH2Context h2;
        h2.Init(&_server);
        h2.ctx->_unack_local_settings.max_header_list_size = 64;

        butil::IOBuf chunk;
        chunk.append(std::string(60, '\x20'));
        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, 0, 1, chunk);
        for (int i = 0; i < 6; ++i) {
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_CONTINUATION, 0, 1,
                          chunk);
        }
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ExpectOnlyGoAway(h2.read_fd, brpc::H2_ENHANCE_YOUR_CALM);
    }

    for (bool client_side : { false, true }) {
        ScopedPipeH2Context h2;
        h2.Init(client_side ? nullptr : &_server, client_side);
        h2.ctx->_unack_local_settings.max_header_list_size = 64;

        butil::IOBuf payload;
        payload.append(std::string(330, '\x20'));
        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, 0x4,
                      client_side ? 999 : 1, payload);
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, client_side ? nullptr : &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ExpectOnlyGoAway(h2.read_fd, brpc::H2_ENHANCE_YOUR_CALM);
    }

    {
        ScopedPipeH2Context h2;
        h2.Init(&_server);
        h2.ctx->_unack_local_settings.max_header_list_size =
            std::numeric_limits<uint32_t>::max();

        butil::IOBuf payload;
        payload.append(std::string(400, '\x20'));
        AppendLiteralHeader(&payload, ":method", "GET");
        AppendLiteralHeader(&payload, ":scheme", "http");
        AppendLiteralHeader(&payload, ":path", "/EchoService/Echo");
        AppendLiteralHeader(&payload, ":authority", "127.0.0.1");
        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, 0x5, 1, payload);
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_TRUE(pr.is_ok());
        ASSERT_NE(nullptr, pr.message());
        pr.message()->Destroy();
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_TRUE(sent.empty());
    }
}

TEST_F(HttpTest, h2_repeated_headers_flood_rejected) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::policy::FLAGS_h2_max_control_frames_per_sec = 1;
    const uint8_t END_STREAM = 0x1;
    const uint8_t END_HEADERS = 0x4;

    {
        ScopedPipeH2Context h2;
        h2.Init(&_server);

        butil::IOBuf headers;
        AppendLiteralHeader(&headers, ":method", "POST");
        AppendLiteralHeader(&headers, ":scheme", "http");
        AppendLiteralHeader(&headers, ":path", "/EchoService/Echo");
        AppendLiteralHeader(&headers, ":authority", "127.0.0.1");

        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, END_HEADERS, 1,
                      headers);
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, END_HEADERS, 1,
                      butil::IOBuf());
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
        ASSERT_EQ(nullptr, h2.ctx->FindStream(1));
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_EQ(1u, sent.size());
        ExpectRstStreamFrame(sent[0], 1, brpc::H2_PROTOCOL_ERROR);
    }

    {
        ScopedPipeH2Context h2;
        h2.Init(nullptr, /*client_side=*/true);

        butil::IOBuf resp_hdr;
        AppendLiteralHeader(&resp_hdr, ":status", "200");
        butil::IOBuf frames;
        for (int i = 0; i < 200; ++i) {
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, END_HEADERS,
                          999, resp_hdr);
        }
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, nullptr);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_TRUE(sent.empty());

        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, END_HEADERS,
                      999, resp_hdr);
        pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, nullptr);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ExpectOnlyGoAway(h2.read_fd, brpc::H2_ENHANCE_YOUR_CALM);
    }

    // Repeated non-END_STREAM HEADERS after a final 200 response on one open
    // client stream still consume the shared control-frame budget.
    {
        ScopedPipeH2Context h2;
        h2.Init(nullptr, /*client_side=*/true);

        brpc::policy::H2StreamContext* sctx =
            new brpc::policy::H2StreamContext(false);
        sctx->Init(h2.ctx, 1);
        ASSERT_EQ(0, h2.ctx->TryToInsertStream(1, sctx));

        butil::IOBuf ok_hdr;
        AppendLiteralHeader(&ok_hdr, ":status", "200");
        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, END_HEADERS, 1,
                      ok_hdr);
        for (int i = 0; i < 200; ++i) {
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, END_HEADERS,
                          1, butil::IOBuf());
        }
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, nullptr);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_TRUE(sent.empty());

        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, END_HEADERS, 1,
                      butil::IOBuf());
        pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, nullptr);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ExpectOnlyGoAway(h2.read_fd, brpc::H2_ENHANCE_YOUR_CALM);
    }
    (void)END_STREAM;
}

TEST_F(HttpTest, h2_client_interim_and_final_responses) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::policy::FLAGS_h2_max_control_frames_per_sec = 1;
    const uint8_t END_STREAM = 0x1;
    const uint8_t END_HEADERS = 0x4;

    butil::IOBuf hdr_100;
    AppendLiteralHeader(&hdr_100, ":status", "100");
    butil::IOBuf hdr_200;
    AppendLiteralHeader(&hdr_200, ":status", "200");
    butil::IOBuf body;
    body.append("ok");

    // 205 streams on one connection each receiving 100 Continue + 200 OK +
    // DATA(END_STREAM) must all succeed without charging the control budget.
    {
        ScopedPipeH2Context h2;
        h2.Init(nullptr, /*client_side=*/true);

        for (int i = 0; i < 205; ++i) {
            const int sid = 2 * i + 1;
            brpc::policy::H2StreamContext* sctx =
                new brpc::policy::H2StreamContext(false);
            sctx->Init(h2.ctx, sid);
            ASSERT_EQ(0, h2.ctx->TryToInsertStream(sid, sctx));

            butil::IOBuf frames;
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, END_HEADERS,
                          sid, hdr_100);
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, END_HEADERS,
                          sid, hdr_200);
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_DATA, END_STREAM,
                          sid, body);
            brpc::ParseResult pr = brpc::policy::ParseH2Message(
                &frames, h2.sock.get(), false, nullptr);
            ASSERT_TRUE(pr.is_ok()) << "failed at stream " << i;
            ASSERT_NE(nullptr, pr.message());
            auto* resp =
                static_cast<brpc::policy::H2StreamContext*>(pr.message());
            EXPECT_EQ(200, resp->header().status_code());
            EXPECT_EQ("ok", resp->body().to_string());
            resp->Destroy();
        }
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_TRUE(sent.empty());
    }

    // Excessive 1xx interim responses on a single stream are refused.
    {
        ScopedPipeH2Context h2;
        h2.Init(nullptr, /*client_side=*/true);

        brpc::policy::H2StreamContext* sctx =
            new brpc::policy::H2StreamContext(false);
        sctx->Init(h2.ctx, 1);
        ASSERT_EQ(0, h2.ctx->TryToInsertStream(1, sctx));

        butil::IOBuf frames;
        for (int i = 0; i < 16; ++i) {
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, END_HEADERS,
                          1, hdr_100);
        }
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, nullptr);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_TRUE(sent.empty());

        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, END_HEADERS, 1,
                      hdr_100);
        pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, nullptr);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ExpectOnlyGoAway(h2.read_fd, brpc::H2_ENHANCE_YOUR_CALM);
    }
}

struct PipeH2Request {
    brpc::Controller cntl;
    brpc::policy::H2UnsentRequest* request = nullptr;
    int stream_id = 0;

    ~PipeH2Request() {
        if (request) {
            request->RemoveRefManually();
        }
    }

    void Start(ScopedPipeH2Context& h2) {
        request = brpc::policy::H2UnsentRequest::New(&cntl);
        request->AddRefManually();  // consumed by AppendAndDestroySelf
        butil::IOBuf out;
        ASSERT_TRUE(request->AppendAndDestroySelf(&out, h2.sock.get()).ok());
        stream_id = request->_stream_id;
    }

    void Timeout(ScopedPipeH2Context& h2) {
        request->DestroyStreamUserData(h2.sock, &cntl, brpc::ERPCTIMEDOUT, true);
        request = nullptr;
    }
};

TEST_F(HttpTest, h2_late_responses_preserve_active_request) {
    ScopedPipeH2Context h2;
    h2.Init(nullptr, true);
    std::vector<PipeH2Request> requests(202);
    for (auto& request : requests) {
        ASSERT_NO_FATAL_FAILURE(request.Start(h2));
    }
    butil::IOBuf ok;
    AppendLiteralHeader(&ok, ":status", "200");
    const int64_t budget = h2.ctx->_control_frame_tokens;
    for (size_t i = 0; i + 1 < requests.size(); ++i) {
        requests[i].Timeout(h2);
    }
    for (size_t i = 0; i + 1 < requests.size(); ++i) {
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
                  h2.Receive(brpc::policy::H2_FRAME_HEADERS, 0x5,
                             requests[i].stream_id, ok).error());
        ASSERT_EQ(budget, h2.ctx->_control_frame_tokens);
    }
    auto result = h2.Receive(brpc::policy::H2_FRAME_HEADERS, 0x5,
                             requests.back().stream_id, ok);
    ASSERT_TRUE(result.is_ok());
    auto* response = static_cast<brpc::policy::H2StreamContext*>(result.message());
    ASSERT_NE(nullptr, response);
    EXPECT_EQ(requests.back().stream_id, response->stream_id());
    EXPECT_EQ(200, response->header().status_code());
    response->Destroy();
}

TEST_F(HttpTest, h2_late_grpc_responses_preserve_active_request) {
    ScopedPipeH2Context h2;
    h2.Init(nullptr, true);
    std::vector<PipeH2Request> requests(202);
    for (auto& request : requests) {
        ASSERT_NO_FATAL_FAILURE(request.Start(h2));
    }
    for (size_t i = 0; i + 1 < requests.size(); ++i) {
        requests[i].Timeout(h2);
    }

    butil::IOBuf headers, data, trailers;
    AppendLiteralHeader(&headers, ":status", "200");
    AppendLiteralHeader(&headers, "content-type", "application/grpc");
    data.resize(5, 0);  // One uncompressed, zero-length gRPC message.
    AppendLiteralHeader(&trailers, "grpc-status", "0");
    const int64_t budget = h2.ctx->_control_frame_tokens;
    for (const auto& request : requests) {
        const int id = request.stream_id;
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
                  h2.Receive(brpc::policy::H2_FRAME_HEADERS, 0x4, id, headers).error());
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
                  h2.Receive(brpc::policy::H2_FRAME_DATA, 0, id, data).error());
        auto result = h2.Receive(brpc::policy::H2_FRAME_HEADERS, 0x5, id, trailers);
        ASSERT_EQ(budget, h2.ctx->_control_frame_tokens) << id;
        if (id != requests.back().stream_id) {
            ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, result.error());
            continue;
        }
        ASSERT_TRUE(result.is_ok());
        auto* response = static_cast<brpc::policy::H2StreamContext*>(result.message());
        ASSERT_NE(nullptr, response);
        EXPECT_EQ(id, response->stream_id());
        EXPECT_EQ(200, response->header().status_code());
        EXPECT_EQ(data.to_string(), response->body().to_string());
        const std::string* status = response->header().GetHeader("grpc-status");
        ASSERT_NE(nullptr, status);
        EXPECT_EQ("0", *status);
        response->Destroy();
    }
}

TEST_F(HttpTest, h2_cancel_during_initial_headers_allows_trailers) {
    ScopedPipeH2Context h2;
    h2.Init(nullptr, true);
    PipeH2Request request;
    ASSERT_NO_FATAL_FAILURE(request.Start(h2));
    const int id = request.stream_id;
    const int64_t budget = h2.ctx->_control_frame_tokens;
    butil::IOBuf first, rest, trailers;
    AppendLiteralHeader(&first, ":status", "200");
    AppendLiteralHeader(&rest, "content-type", "application/grpc");
    AppendLiteralHeader(&trailers, "grpc-status", "0");
    ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
              h2.Receive(brpc::policy::H2_FRAME_HEADERS, 0, id, first).error());
    request.Timeout(h2);
    ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
              h2.Receive(brpc::policy::H2_FRAME_CONTINUATION, 0x4, id, rest).error());
    ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
              h2.Receive(brpc::policy::H2_FRAME_HEADERS, 0x5, id, trailers).error());
    EXPECT_EQ(budget, h2.ctx->_control_frame_tokens);
}

TEST_F(HttpTest, h2_late_data_end_consumes_allowance_once) {
    for (bool empty : {true, false}) {
        ScopedPipeH2Context h2;
        h2.Init(nullptr, true);
        PipeH2Request request;
        ASSERT_NO_FATAL_FAILURE(request.Start(h2));
        request.Timeout(h2);
        const int id = request.stream_id;
        const int64_t budget = h2.ctx->_control_frame_tokens;
        butil::IOBuf headers, data;
        AppendLiteralHeader(&headers, ":status", "200");
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
                  h2.Receive(brpc::policy::H2_FRAME_HEADERS, 0x4, id, headers).error());
        if (!empty) {
            data.append("ok");
        }
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
                  h2.Receive(brpc::policy::H2_FRAME_DATA, 0x1, id, data).error());
        EXPECT_EQ(budget, h2.ctx->_control_frame_tokens);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
                  h2.Receive(brpc::policy::H2_FRAME_DATA, 0x1, id, butil::IOBuf()).error());
        EXPECT_EQ((brpc::policy::FLAGS_h2_max_control_frames_burst - 1) * 1000000LL,
                  h2.ctx->_control_frame_tokens);
    }
}

TEST_F(HttpTest, h2_repeated_late_nonfinal_headers_use_budget) {
    ScopedPipeH2Context h2;
    h2.Init(nullptr, true);
    PipeH2Request request;
    ASSERT_NO_FATAL_FAILURE(request.Start(h2));
    request.Timeout(h2);
    const int64_t budget = h2.ctx->_control_frame_tokens;
    butil::IOBuf headers;
    AppendLiteralHeader(&headers, ":status", "200");
    for (int i = 0; i < 2; ++i) {
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
                  h2.Receive(brpc::policy::H2_FRAME_HEADERS, 0x4,
                             request.stream_id, headers).error());
        EXPECT_EQ(i == 0, h2.ctx->_control_frame_tokens == budget);
    }
}

TEST_F(HttpTest, h2_only_first_late_headers_are_free) {
    ScopedPipeH2Context h2;
    h2.Init(nullptr, true);
    PipeH2Request request;
    ASSERT_NO_FATAL_FAILURE(request.Start(h2));
    request.Timeout(h2);
    butil::IOBuf ok;
    AppendLiteralHeader(&ok, ":status", "200");
    const int64_t budget = h2.ctx->_control_frame_tokens;
    for (int i = 0; i < 2; ++i) {
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
                  h2.Receive(brpc::policy::H2_FRAME_HEADERS, 0x5,
                             request.stream_id, ok).error());
        EXPECT_EQ(i == 0, h2.ctx->_control_frame_tokens == budget);
    }
}

TEST_F(HttpTest, h2_oldest_cancel_loses_late_headers_allowance) {
    ScopedPipeH2Context h2;
    h2.Init(nullptr, true);
    int first = 0;
    int last = 0;
    for (size_t i = 0; i <= 256; ++i) {
        PipeH2Request request;
        ASSERT_NO_FATAL_FAILURE(request.Start(h2));
        if (i == 0) {
            first = request.stream_id;
        }
        last = request.stream_id;
        request.Timeout(h2);
    }
    butil::IOBuf ok;
    AppendLiteralHeader(&ok, ":status", "200");
    const int64_t budget = h2.ctx->_control_frame_tokens;
    for (const int sid : {last, first}) {
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
                  h2.Receive(brpc::policy::H2_FRAME_HEADERS, 0x5, sid, ok).error());
        EXPECT_EQ(sid == last, h2.ctx->_control_frame_tokens == budget);
    }
}

TEST_F(HttpTest, h2_cancel_releases_pending_upload) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::policy::FLAGS_h2_max_pending_data_bytes = 4096;
    ScopedPipeH2Context h2;
    h2.Init(nullptr, true);
    h2.ctx->_remote_settings.stream_window_size = 0;
    PipeH2Request first;
    auto upload = std::make_shared<std::string>(4096, 'a');
    std::weak_ptr<std::string> retained = upload;
    ASSERT_EQ(0, first.cntl.request_attachment().append_user_data(
        &(*upload)[0], upload->size(), [upload](void*) {}));
    upload.reset();
    ASSERT_NO_FATAL_FAILURE(first.Start(h2));
    first.cntl.request_attachment().clear();
    ASSERT_FALSE(retained.expired());

    butil::IOBuf ok;
    AppendLiteralHeader(&ok, ":status", "200");
    ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
              h2.Receive(brpc::policy::H2_FRAME_HEADERS, 0, first.stream_id, ok).error());
    first.Timeout(h2);
    PipeH2Request next;
    next.cntl.request_attachment().append(std::string(4096, 'b'));
    ASSERT_NO_FATAL_FAILURE(next.Start(h2));
    EXPECT_EQ(4096u, h2.ctx->_pending_data_size.load());
    EXPECT_TRUE(retained.expired());
}

TEST_F(HttpTest, h2_cancel_during_headers_sends_one_reset) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_http_max_header_count = 1;
    ScopedPipeH2Context h2;
    h2.Init(nullptr, true);
    PipeH2Request request;
    ASSERT_NO_FATAL_FAILURE(request.Start(h2));
    butil::IOBuf head;
    AppendLiteralHeader(&head, ":status", "200");
    AppendLiteralHeader(&head, "a", "1");
    ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
              h2.Receive(brpc::policy::H2_FRAME_HEADERS, 0x1,
                         request.stream_id, head).error());
    request.Timeout(h2);
    butil::IOBuf tail;
    AppendLiteralHeader(&tail, "b", "2", 0x40);
    ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
              h2.Receive(brpc::policy::H2_FRAME_CONTINUATION, 0x4,
                         request.stream_id, tail).error());
    std::vector<ParsedH2Frame> sent;
    ReadFramesFromPipe(h2.read_fd, &sent);
    ASSERT_EQ(1u, sent.size());
    ExpectRstStreamFrame(sent[0], request.stream_id, brpc::H2_CANCEL);

    const int64_t budget = h2.ctx->_control_frame_tokens;
    ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
              h2.Receive(brpc::policy::H2_FRAME_HEADERS, 0x5,
                         request.stream_id, head).error());
    EXPECT_NE(budget, h2.ctx->_control_frame_tokens);

    PipeH2Request next;
    ASSERT_NO_FATAL_FAILURE(next.Start(h2));
    butil::IOBuf indexed;
    const uint8_t fields[] = { 0x88, 0xbe };  // :status=200 and the canceled block's entry
    indexed.append(fields, sizeof(fields));
    auto result = h2.Receive(brpc::policy::H2_FRAME_HEADERS, 0x5, next.stream_id, indexed);
    ASSERT_TRUE(result.is_ok());
    auto* response = static_cast<brpc::policy::H2StreamContext*>(result.message());
    ASSERT_NE(nullptr, response);
    const std::string* value = response->header().GetHeader("b");
    ASSERT_NE(nullptr, value);
    EXPECT_EQ("2", *value);
    response->Destroy();
}

TEST_F(HttpTest, h2_discarded_headers_continuation_reassembled) {
    const uint8_t END_STREAM = 0x1;
    const uint8_t END_HEADERS = 0x4;

    // A late response on a canceled stream whose field "x: ab" spans two
    // CONTINUATION frames is reassembled and decoded to keep HPACK in sync,
    // and the next active stream succeeds using the indexed entry.
    {
        ScopedPipeH2Context h2;
        h2.Init(nullptr, /*client_side=*/true);

        brpc::policy::H2StreamContext* sctx =
            new brpc::policy::H2StreamContext(false);
        sctx->Init(h2.ctx, 3);
        ASSERT_EQ(0, h2.ctx->TryToInsertStream(3, sctx));

        butil::IOBuf status_200;
        const uint8_t s200[] = { 0x88 };
        status_200.append(s200, sizeof(s200));

        // Literal Header Field with Incremental Indexing: "x": "ab", split
        // between 'a' and 'b'.
        butil::IOBuf part1;
        const uint8_t p1[] = { 0x40, 0x01, 'x', 0x02, 'a' };
        part1.append(p1, sizeof(p1));
        butil::IOBuf part2;
        part2.append("b", 1);

        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, 0, 1,
                      status_200);
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_CONTINUATION, 0, 1,
                      part1);
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_CONTINUATION, END_HEADERS,
                      1, part2);
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, nullptr);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
        ASSERT_TRUE(frames.empty());
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_TRUE(sent.empty());

        // Stream 3 references dynamic-table index 62 (0xbe) inserted by
        // canceled stream 1.
        butil::IOBuf next_hdr;
        const uint8_t s3_hdr[] = { 0x88, 0xbe };
        next_hdr.append(s3_hdr, sizeof(s3_hdr));
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS,
                      END_HEADERS | END_STREAM, 3, next_hdr);
        pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, nullptr);
        ASSERT_TRUE(pr.is_ok());
        ASSERT_NE(nullptr, pr.message());
        auto* resp = static_cast<brpc::policy::H2StreamContext*>(pr.message());
        EXPECT_EQ(200, resp->header().status_code());
        const std::string* x = resp->header().GetHeader("x");
        ASSERT_NE(nullptr, x);
        EXPECT_EQ("ab", *x);
        resp->Destroy();
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_TRUE(sent.empty());
    }

    // Real HPACK decoding error in discarded CONTINUATION still sends
    // GOAWAY(PROTOCOL_ERROR).
    {
        ScopedPipeH2Context h2;
        h2.Init(nullptr, /*client_side=*/true);

        butil::IOBuf status_200;
        const uint8_t s200[] = { 0x88 };
        status_200.append(s200, sizeof(s200));
        butil::IOBuf bad_idx;
        const uint8_t idx0[] = { 0x80 };
        bad_idx.append(idx0, sizeof(idx0));

        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, 0, 1,
                      status_200);
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_CONTINUATION, END_HEADERS,
                      1, bad_idx);
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, nullptr);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ExpectOnlyGoAway(h2.read_fd, brpc::H2_PROTOCOL_ERROR);
    }

    // Truncated field when END_HEADERS arrives on discarded stream still sends
    // GOAWAY(PROTOCOL_ERROR).
    {
        ScopedPipeH2Context h2;
        h2.Init(nullptr, /*client_side=*/true);

        butil::IOBuf status_200;
        const uint8_t s200[] = { 0x88 };
        status_200.append(s200, sizeof(s200));
        butil::IOBuf trunc;
        const uint8_t p1[] = { 0x40, 0x01, 'x', 0x02, 'a' };
        trunc.append(p1, sizeof(p1));

        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, 0, 1,
                      status_200);
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_CONTINUATION, END_HEADERS,
                      1, trunc);
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, nullptr);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ExpectOnlyGoAway(h2.read_fd, brpc::H2_PROTOCOL_ERROR);
    }

    // Cumulative decoded header list size across HEADERS + CONTINUATION on a
    // discarded stream enforces max_header_list_size.
    {
        ScopedPipeH2Context h2;
        h2.Init(nullptr, /*client_side=*/true);
        h2.ctx->_unack_local_settings.max_header_list_size = 64;

        butil::IOBuf h1;
        AppendLiteralHeader(&h1, ":status", "200");  // 7+3+32 = 42
        butil::IOBuf h2_frag;
        AppendLiteralHeader(&h2_frag, "x-a", "12345");  // 3+5+32 = 40 (total 82)

        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, 0, 1, h1);
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_CONTINUATION, END_HEADERS,
                      1, h2_frag);
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, nullptr);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ExpectOnlyGoAway(h2.read_fd, brpc::H2_PROTOCOL_ERROR);
    }

    // Incomplete fragment accumulated across HEADERS + CONTINUATION on a
    // discarded stream enforces max_header_list_size -> ENHANCE_YOUR_CALM.
    {
        ScopedPipeH2Context h2;
        h2.Init(nullptr, /*client_side=*/true);
        h2.ctx->_unack_local_settings.max_header_list_size = 64;

        butil::IOBuf p1;
        const uint8_t hdr_start[] = { 0x00, 0x01, 'x', 0x7f, 0x01 };
        p1.append(hdr_start, sizeof(hdr_start));
        p1.append(std::string(35, 'a'));
        butil::IOBuf p2;
        p2.append(std::string(35, 'b'));

        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, 0, 1, p1);
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_CONTINUATION, 0, 1, p2);
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, nullptr);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ExpectOnlyGoAway(h2.read_fd, brpc::H2_ENHANCE_YOUR_CALM);
    }

    // Stream canceled mid-header-block still reassembles its split CONTINUATION
    // and keeps HPACK in sync for the next stream.
    {
        ScopedPipeH2Context h2;
        h2.Init(nullptr, /*client_side=*/true);

        brpc::policy::H2StreamContext* s1 =
            new brpc::policy::H2StreamContext(false);
        s1->Init(h2.ctx, 1);
        ASSERT_EQ(0, h2.ctx->TryToInsertStream(1, s1));
        brpc::policy::H2StreamContext* s3 =
            new brpc::policy::H2StreamContext(false);
        s3->Init(h2.ctx, 3);
        ASSERT_EQ(0, h2.ctx->TryToInsertStream(3, s3));

        butil::IOBuf h1;
        const uint8_t p1[] = { 0x88, 0x40, 0x01, 'y', 0x02, 'c' };
        h1.append(p1, sizeof(p1));
        butil::IOBuf f1;
        AppendH2Frame(&f1, brpc::policy::H2_FRAME_HEADERS, 0, 1, h1);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
                  brpc::policy::ParseH2Message(
                      &f1, h2.sock.get(), false, nullptr).error());

        // Cancel stream 1 before its CONTINUATION arrives.
        brpc::policy::H2StreamContext* removed =
            h2.ctx->RemoveStreamAndDeferWU(1);
        ASSERT_NE(nullptr, removed);
        removed->RemoveOneRefForStage2();

        butil::IOBuf p2;
        p2.append("d", 1);
        butil::IOBuf f2;
        AppendH2Frame(&f2, brpc::policy::H2_FRAME_CONTINUATION, END_HEADERS, 1,
                      p2);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
                  brpc::policy::ParseH2Message(
                      &f2, h2.sock.get(), false, nullptr).error());
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_TRUE(sent.empty());

        butil::IOBuf next_hdr;
        const uint8_t s3_hdr[] = { 0x88, 0xbe };
        next_hdr.append(s3_hdr, sizeof(s3_hdr));
        AppendH2Frame(&f2, brpc::policy::H2_FRAME_HEADERS,
                      END_HEADERS | END_STREAM, 3, next_hdr);
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &f2, h2.sock.get(), false, nullptr);
        ASSERT_TRUE(pr.is_ok());
        ASSERT_NE(nullptr, pr.message());
        auto* resp = static_cast<brpc::policy::H2StreamContext*>(pr.message());
        EXPECT_EQ(200, resp->header().status_code());
        const std::string* y = resp->header().GetHeader("y");
        ASSERT_NE(nullptr, y);
        EXPECT_EQ("cd", *y);
        resp->Destroy();
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_TRUE(sent.empty());
    }
}

TEST_F(HttpTest, h2_settings_parameter_count_limit) {
    auto make_settings_payload = [](int count) {
        butil::IOBuf payload;
        char entry[6] = { 0x00, 0x03, 0x00, 0x00, 0x04, 0x00 };
        for (int i = 0; i < count; ++i) {
            payload.append(entry, sizeof(entry));
        }
        return payload;
    };

    {
        ScopedPipeH2Context h2;
        h2.Init(&_server);

        butil::IOBuf ok_frame;
        AppendH2Frame(&ok_frame, brpc::policy::H2_FRAME_SETTINGS, 0, 0,
                      make_settings_payload(64));
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &ok_frame, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
        ASSERT_TRUE(ok_frame.empty());
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_EQ(1u, sent.size());
        ExpectSettingsAckFrame(sent[0]);

        butil::IOBuf bad_frame;
        AppendH2Frame(&bad_frame, brpc::policy::H2_FRAME_SETTINGS, 0, 0,
                      make_settings_payload(65));
        pr = brpc::policy::ParseH2Message(
            &bad_frame, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ExpectOnlyGoAway(h2.read_fd, brpc::H2_ENHANCE_YOUR_CALM);
    }

    {
        ScopedPipeH2Context h2;
        h2.Init(&_server);

        butil::IOBuf bad_len;
        bad_len.append(std::string(65 * 6 + 1, '\0'));
        butil::IOBuf frame;
        AppendH2Frame(&frame, brpc::policy::H2_FRAME_SETTINGS, 0, 0, bad_len);
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frame, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ExpectOnlyGoAway(h2.read_fd, brpc::H2_PROTOCOL_ERROR);
    }
}

TEST_F(HttpTest, h2_ping_flood_rejected_and_ping_ack_consumed) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::policy::FLAGS_h2_max_control_frames_per_sec = 1;
    const uint8_t END_STREAM = 0x1;
    const uint8_t ACK = 0x1;
    const uint8_t END_HEADERS = 0x4;
    const std::string opaque_str("12345678", 8);
    butil::IOBuf opaque;
    opaque.append(opaque_str);

    {
        ScopedPipeH2Context h2;
        h2.Init(&_server);

        butil::IOBuf headers;
        AppendLiteralHeader(&headers, ":method", "GET");
        AppendLiteralHeader(&headers, ":scheme", "http");
        AppendLiteralHeader(&headers, ":path", "/EchoService/Echo");
        AppendLiteralHeader(&headers, ":authority", "127.0.0.1");

        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_PING, ACK, 0, opaque);
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS,
                      END_HEADERS | END_STREAM, 1, headers);
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_TRUE(pr.is_ok());
        ASSERT_NE(nullptr, pr.message());
        pr.message()->Destroy();
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_TRUE(sent.empty());
    }

    {
        ScopedPipeH2Context h2;
        h2.Init(&_server);

        butil::IOBuf frames;
        for (int i = 0; i < 201; ++i) {
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_PING, 0, 0, opaque);
        }
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_EQ(201u, sent.size());
        for (size_t i = 0; i < 200; ++i) {
            ExpectPingAckFrame(sent[i], opaque_str);
        }
        ExpectGoAwayFrame(sent[200], brpc::H2_ENHANCE_YOUR_CALM);
    }

    {
        ScopedPipeH2Context h2;
        h2.Init(&_server);

        butil::IOBuf frames;
        for (int i = 0; i < 200; ++i) {
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_PING, ACK, 0, opaque);
        }
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_TRUE(sent.empty());

        AppendH2Frame(&frames, brpc::policy::H2_FRAME_PING, ACK, 0, opaque);
        pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ExpectOnlyGoAway(h2.read_fd, brpc::H2_ENHANCE_YOUR_CALM);
    }
}

TEST_F(HttpTest, h2_settings_flood_rejected) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::policy::FLAGS_h2_max_control_frames_per_sec = 1;
    const uint8_t ACK = 0x1;
    butil::IOBuf empty;

    {
        ScopedPipeH2Context h2;
        h2.Init(&_server);

        butil::IOBuf frames;
        for (int i = 0; i < 201; ++i) {
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_SETTINGS, 0, 0,
                          empty);
        }
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_EQ(201u, sent.size());
        for (size_t i = 0; i < 200; ++i) {
            ExpectSettingsAckFrame(sent[i]);
        }
        ExpectGoAwayFrame(sent[200], brpc::H2_ENHANCE_YOUR_CALM);
    }

    {
        ScopedPipeH2Context h2;
        h2.Init(&_server);

        butil::IOBuf frames;
        for (int i = 0; i < 200; ++i) {
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_SETTINGS, ACK, 0,
                          empty);
        }
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_TRUE(sent.empty());

        AppendH2Frame(&frames, brpc::policy::H2_FRAME_SETTINGS, ACK, 0, empty);
        pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ExpectOnlyGoAway(h2.read_fd, brpc::H2_ENHANCE_YOUR_CALM);
    }
}

TEST_F(HttpTest, h2_empty_data_flood_rejected) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::policy::FLAGS_h2_max_control_frames_per_sec = 1;
    const uint8_t END_STREAM = 0x1;
    const uint8_t END_HEADERS = 0x4;
    const uint8_t PADDED = 0x8;
    butil::IOBuf headers;
    AppendLiteralHeader(&headers, ":method", "POST");
    AppendLiteralHeader(&headers, ":scheme", "http");
    AppendLiteralHeader(&headers, ":path", "/EchoService/Echo");
    AppendLiteralHeader(&headers, ":authority", "127.0.0.1");
    butil::IOBuf empty;

    {
        ScopedPipeH2Context h2;
        h2.Init(&_server);

        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, END_HEADERS, 1,
                      headers);
        for (int i = 0; i < 200; ++i) {
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_DATA, 0, 1, empty);
        }
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_TRUE(sent.empty());

        AppendH2Frame(&frames, brpc::policy::H2_FRAME_DATA, 0, 1, empty);
        pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ExpectOnlyGoAway(h2.read_fd, brpc::H2_ENHANCE_YOUR_CALM);
    }

    {
        ScopedPipeH2Context h2;
        h2.Init(&_server);

        butil::IOBuf padded_empty;
        const uint8_t pad[] = { 0x04, 0, 0, 0, 0 };
        padded_empty.append(pad, sizeof(pad));

        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, END_HEADERS, 1,
                      headers);
        for (int i = 0; i < 200; ++i) {
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_DATA, PADDED, 1,
                          padded_empty);
        }
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_TRUE(sent.empty());

        AppendH2Frame(&frames, brpc::policy::H2_FRAME_DATA, PADDED, 1,
                      padded_empty);
        pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ExpectOnlyGoAway(h2.read_fd, brpc::H2_ENHANCE_YOUR_CALM);
    }

    {
        ScopedPipeH2Context h2;
        h2.Init(&_server);

        butil::IOBuf frames;
        for (int i = 0; i < 201; ++i) {
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_DATA, END_STREAM, 999,
                          empty);
        }
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_EQ(201u, sent.size());
        for (size_t i = 0; i < 200; ++i) {
            ExpectRstStreamFrame(sent[i], 999, brpc::H2_STREAM_CLOSED_ERROR);
        }
        ExpectGoAwayFrame(sent[200], brpc::H2_ENHANCE_YOUR_CALM);
    }

    {
        ScopedPipeH2Context h2;
        h2.Init(&_server);

        butil::IOBuf padded_one_byte;
        const uint8_t pdata[] = { 0x02, 'a', 0, 0 };
        padded_one_byte.append(pdata, sizeof(pdata));

        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, END_HEADERS, 1,
                      headers);
        for (int i = 0; i < 250; ++i) {
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_DATA, PADDED, 1,
                          padded_one_byte);
        }
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_DATA, END_STREAM, 1,
                      empty);
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_TRUE(pr.is_ok());
        ASSERT_NE(nullptr, pr.message());
        EXPECT_EQ(250u,
                  static_cast<brpc::policy::H2StreamContext*>(pr.message())
                      ->body()
                      .size());
        pr.message()->Destroy();
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_TRUE(sent.empty());
    }
}

TEST_F(HttpTest, h2_flood_limits_configurable_and_refill) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    const std::string opaque_str("12345678", 8);
    butil::IOBuf opaque;
    opaque.append(opaque_str);
    butil::IOBuf empty;

    {
        brpc::policy::FLAGS_h2_max_control_frames_burst = 2;
        brpc::policy::FLAGS_h2_max_control_frames_per_sec = 10;

        ScopedPipeH2Context h2;
        h2.Init(&_server);

        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_PING, 0, 0, opaque);
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_PING, 0, 0, opaque);
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
        ASSERT_TRUE(frames.empty());
        ASSERT_LT(h2.ctx->_control_frame_tokens, 1000000LL);
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_EQ(2u, sent.size());
        ExpectPingAckFrame(sent[0], opaque_str);
        ExpectPingAckFrame(sent[1], opaque_str);

        h2.ctx->_control_frame_last_us -= 1000000LL;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_PING, 0, 0, opaque);
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_PING, 0, 0, opaque);
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_PING, 0, 0, opaque);
        pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_EQ(3u, sent.size());
        ExpectPingAckFrame(sent[0], opaque_str);
        ExpectPingAckFrame(sent[1], opaque_str);
        ExpectGoAwayFrame(sent[2], brpc::H2_ENHANCE_YOUR_CALM);
    }

    // Max uint32 burst/rate after a long idle interval saturates cleanly to a
    // full bucket without overflow.
    {
        const uint32_t max_u32 = std::numeric_limits<uint32_t>::max();
        brpc::policy::FLAGS_h2_max_control_frames_burst = max_u32;
        brpc::policy::FLAGS_h2_max_control_frames_per_sec = max_u32;

        ScopedPipeH2Context h2;
        h2.Init(&_server);

        butil::IOBuf f1;
        AppendH2Frame(&f1, brpc::policy::H2_FRAME_PING, 0, 0, opaque);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
                  brpc::policy::ParseH2Message(
                      &f1, h2.sock.get(), false, &_server).error());
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_EQ(1u, sent.size());
        ExpectPingAckFrame(sent[0], opaque_str);

        h2.ctx->_control_frame_last_us -= 3600LL * 1000000LL;
        butil::IOBuf f2;
        AppendH2Frame(&f2, brpc::policy::H2_FRAME_PING, 0, 0, opaque);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
                  brpc::policy::ParseH2Message(
                      &f2, h2.sock.get(), false, &_server).error());
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_EQ(1u, sent.size());
        ExpectPingAckFrame(sent[0], opaque_str);
        ASSERT_EQ((static_cast<int64_t>(max_u32) - 1) * 1000000LL,
                  h2.ctx->_control_frame_tokens);
    }

    {
        brpc::policy::FLAGS_h2_max_control_frames_burst = 100;
        brpc::policy::FLAGS_h2_max_control_frames_per_sec = 1;

        ScopedPipeH2Context h2;
        h2.Init(&_server);

        butil::IOBuf f1;
        AppendH2Frame(&f1, brpc::policy::H2_FRAME_PING, 0, 0, opaque);
        ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA,
                  brpc::policy::ParseH2Message(
                      &f1, h2.sock.get(), false, &_server).error());
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_EQ(1u, sent.size());
        ExpectPingAckFrame(sent[0], opaque_str);

        brpc::policy::FLAGS_h2_max_control_frames_burst = 2;
        butil::IOBuf f2;
        AppendH2Frame(&f2, brpc::policy::H2_FRAME_SETTINGS, 0, 0, empty);
        AppendH2Frame(&f2, brpc::policy::H2_FRAME_PING, 0, 0, opaque);
        AppendH2Frame(&f2, brpc::policy::H2_FRAME_SETTINGS, 0x1, 0, empty);
        ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG,
                  brpc::policy::ParseH2Message(
                      &f2, h2.sock.get(), false, &_server).error());
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_EQ(3u, sent.size());
        ExpectSettingsAckFrame(sent[0]);
        ExpectPingAckFrame(sent[1], opaque_str);
        ExpectGoAwayFrame(sent[2], brpc::H2_ENHANCE_YOUR_CALM);
    }

    {
        brpc::policy::FLAGS_h2_max_continuation_frames = 0;
        brpc::policy::FLAGS_h2_max_settings_per_frame = 0;
        brpc::policy::FLAGS_h2_max_control_frames_burst = 0;
        brpc::policy::FLAGS_h2_max_control_frames_per_sec = 0;
        brpc::policy::FLAGS_h2_max_interim_responses = 0;

        ScopedPipeH2Context h2;
        h2.Init(&_server);

        butil::IOBuf settings_payload;
        char entry[6] = { 0x00, 0x03, 0x00, 0x00, 0x04, 0x00 };
        for (int i = 0; i < 100; ++i) {
            settings_payload.append(entry, sizeof(entry));
        }
        butil::IOBuf headers;
        AppendLiteralHeader(&headers, ":method", "GET");
        AppendLiteralHeader(&headers, ":scheme", "http");
        AppendLiteralHeader(&headers, ":path", "/EchoService/Echo");
        AppendLiteralHeader(&headers, ":authority", "127.0.0.1");

        butil::IOBuf frames;
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_SETTINGS, 0, 0,
                      settings_payload);
        for (int i = 0; i < 250; ++i) {
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_PING, 0x1, 0, opaque);
        }
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, 0x1, 1, headers);
        for (int i = 0; i < 149; ++i) {
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_CONTINUATION, 0, 1,
                          empty);
        }
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_CONTINUATION, 0x4, 1,
                      empty);
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, &_server);
        ASSERT_TRUE(pr.is_ok());
        ASSERT_NE(nullptr, pr.message());
        pr.message()->Destroy();
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_EQ(1u, sent.size());
        ExpectSettingsAckFrame(sent[0]);
    }

    {
        brpc::policy::FLAGS_h2_max_interim_responses = 0;
        ScopedPipeH2Context h2;
        h2.Init(nullptr, /*client_side=*/true);

        brpc::policy::H2StreamContext* sctx =
            new brpc::policy::H2StreamContext(false);
        sctx->Init(h2.ctx, 1);
        ASSERT_EQ(0, h2.ctx->TryToInsertStream(1, sctx));

        butil::IOBuf hdr_100;
        AppendLiteralHeader(&hdr_100, ":status", "100");
        butil::IOBuf hdr_200;
        AppendLiteralHeader(&hdr_200, ":status", "200");
        butil::IOBuf frames;
        for (int i = 0; i < 20; ++i) {
            AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, 0x4, 1,
                          hdr_100);
        }
        AppendH2Frame(&frames, brpc::policy::H2_FRAME_HEADERS, 0x5, 1, hdr_200);
        brpc::ParseResult pr = brpc::policy::ParseH2Message(
            &frames, h2.sock.get(), false, nullptr);
        ASSERT_TRUE(pr.is_ok());
        ASSERT_NE(nullptr, pr.message());
        EXPECT_EQ(200,
                  static_cast<brpc::policy::H2StreamContext*>(pr.message())
                      ->header()
                      .status_code());
        pr.message()->Destroy();
        std::vector<ParsedH2Frame> sent;
        ReadFramesFromPipe(h2.read_fd, &sent);
        ASSERT_TRUE(sent.empty());
    }
}

TEST_F(HttpTest, h2_server_closes_flooding_peer_over_tcp) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::policy::FLAGS_h2_max_control_frames_per_sec = 1;

    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start("127.0.0.1:0", nullptr));
    const int port = server.listen_address().port;
    butil::ip_t loopback_ip;
    ASSERT_EQ(0, butil::str2ip("127.0.0.1", &loopback_ip));
    const butil::EndPoint ep(loopback_ip, port);

    auto send_and_read_frames = [&](const butil::IOBuf& wire,
                                    std::vector<ParsedH2Frame>* frames_out) {
        butil::fd_guard fd(butil::tcp_connect(ep, nullptr));
        ASSERT_GE((int)fd, 0);
        const std::string data = wire.to_string();
        ASSERT_TRUE(WriteAll(fd, data));

        std::string recv_buf;
        char tmp[4096];
        bool closed = false;
        while (WaitReadable(fd, 2000)) {
            ssize_t n;
            do {
                n = ::read(fd, tmp, sizeof(tmp));
            } while (n < 0 && errno == EINTR);
            if (n == 0) {
                closed = true;
                break;
            }
            if (n < 0 && errno == ECONNRESET) {
                closed = true;
                break;
            }
            ASSERT_GT(n, 0);
            recv_buf.append(tmp, n);
        }
        ASSERT_TRUE(closed);
        ParseH2Frames(recv_buf, frames_out);
    };

    const std::string preface("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n", 24);
    butil::IOBuf empty;
    const std::string opaque_str("12345678", 8);
    butil::IOBuf opaque;
    opaque.append(opaque_str);

    // 1 initial SETTINGS + 199 PINGs succeed (1 SETTINGS ACK + 199 PING ACKs),
    // and the 200th PING (201st control frame) closes with GOAWAY.
    {
        butil::IOBuf wire;
        wire.append(preface);
        AppendH2Frame(&wire, brpc::policy::H2_FRAME_SETTINGS, 0, 0, empty);
        for (int i = 0; i < 200; ++i) {
            AppendH2Frame(&wire, brpc::policy::H2_FRAME_PING, 0, 0, opaque);
        }
        std::vector<ParsedH2Frame> recvd;
        send_and_read_frames(wire, &recvd);
        int settings_acks = 0;
        int ping_acks = 0;
        for (const auto& f : recvd) {
            if (f.type == brpc::policy::H2_FRAME_SETTINGS && (f.flags & 0x1)) {
                ++settings_acks;
            } else if (f.type == brpc::policy::H2_FRAME_PING &&
                       (f.flags & 0x1) && f.payload == opaque_str) {
                ++ping_acks;
            }
        }
        ASSERT_EQ(1, settings_acks);
        ASSERT_EQ(199, ping_acks);
        ASSERT_FALSE(recvd.empty());
        ExpectGoAwayFrame(recvd.back(), brpc::H2_ENHANCE_YOUR_CALM);
    }

    {
        butil::IOBuf headers;
        AppendLiteralHeader(&headers, ":method", "GET");
        AppendLiteralHeader(&headers, ":scheme", "http");
        AppendLiteralHeader(&headers, ":path", "/EchoService/Echo");
        AppendLiteralHeader(&headers, ":authority", "127.0.0.1");

        butil::IOBuf wire;
        wire.append(preface);
        AppendH2Frame(&wire, brpc::policy::H2_FRAME_SETTINGS, 0, 0, empty);
        AppendH2Frame(&wire, brpc::policy::H2_FRAME_HEADERS, 0, 1, headers);
        for (int i = 0; i < 129; ++i) {
            AppendH2Frame(&wire, brpc::policy::H2_FRAME_CONTINUATION, 0, 1,
                          empty);
        }
        std::vector<ParsedH2Frame> recvd;
        send_and_read_frames(wire, &recvd);
        int settings_acks = 0;
        for (const auto& f : recvd) {
            if (f.type == brpc::policy::H2_FRAME_SETTINGS && (f.flags & 0x1)) {
                ++settings_acks;
            }
        }
        ASSERT_EQ(1, settings_acks);
        ASSERT_FALSE(recvd.empty());
        ExpectGoAwayFrame(recvd.back(), brpc::H2_ENHANCE_YOUR_CALM);
    }

    // 3. Normal h2 RPC still succeeds on the same server.
    brpc::Channel channel;
    brpc::ChannelOptions opts;
    opts.protocol = "h2";
    ASSERT_EQ(0, channel.Init(ep, &opts));
    brpc::Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(EXP_REQUEST);
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.http_request().uri() = "/EchoService/Echo";
    channel.CallMethod(nullptr, &cntl, &req, &res, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(EXP_RESPONSE, res.message());

    server.Stop(0);
    server.Join();
}

TEST_F(HttpTest, http2_server_enforces_max_concurrent_streams) {
    // The server advertises SETTINGS_MAX_CONCURRENT_STREAMS but never
    // enforced it: every odd stream id was accepted, so a peer could pin an
    // unbounded number of streams per connection. Pending streams beyond the
    // limit must be refused.
    // The default must be bounded, not unlimited.
    brpc::H2Settings default_settings;
    ASSERT_EQ(brpc::H2Settings::DEFAULT_MAX_CONCURRENT_STREAMS,
              default_settings.max_concurrent_streams);

    brpc::policy::H2Context* ctx =
        new brpc::policy::H2Context(_socket.get(), nullptr);
    CHECK_EQ(ctx->Init(), 0);
    _socket->initialize_parsing_context(&ctx);
    ASSERT_TRUE(ctx->is_server_side());
    ctx->_unack_local_settings.max_concurrent_streams = 2;

    brpc::policy::H2StreamContext* s1 = new brpc::policy::H2StreamContext(false);
    s1->Init(ctx, 1);
    ASSERT_EQ(0, ctx->TryToInsertStream(1, s1));
    brpc::policy::H2StreamContext* s3 = new brpc::policy::H2StreamContext(false);
    s3->Init(ctx, 3);
    ASSERT_EQ(0, ctx->TryToInsertStream(3, s3));

    // The third concurrent stream must be refused (rc=2 -> REFUSED_STREAM)
    // instead of inserted.
    brpc::policy::H2StreamContext s5(false);
    s5.Init(ctx, 5);
    ASSERT_EQ(2, ctx->TryToInsertStream(5, &s5));
    ASSERT_EQ(2u, ctx->VolatilePendingStreamSize());

    // Closing a stream frees a slot again.
    delete ctx->RemoveStreamAndDeferWU(1);
    brpc::policy::H2StreamContext* s7 = new brpc::policy::H2StreamContext(false);
    s7->Init(ctx, 7);
    ASSERT_EQ(0, ctx->TryToInsertStream(7, s7));
}

TEST_F(HttpTest, h2_ping_ack_respects_socket_write_cap) {
    // A peer flooding PING frames while withholding TCP reads must not make
    // this side queue PONGs past -socket_max_unwritten_bytes. Use a dedicated
    // pipe so the fixture pipe stays readable for other tests.
    int fds[2];
    ASSERT_EQ(0, pipe(fds));
    brpc::SocketOptions options;
    options.fd = fds[1];
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr sock;
    ASSERT_EQ(0, brpc::Socket::Address(id, &sock));

    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_socket_max_unwritten_bytes = 64;

    // Write far more than the pipe capacity (nobody reads the other end), so
    // bytes stay queued well past the cap and the socket is overcrowded.
    butil::IOBuf big;
    big.append(std::string(1024 * 1024, 'x'));
    brpc::Socket::WriteOptions wopt;
    wopt.ignore_eovercrowded = false;
    ASSERT_EQ(0, sock->Write(&big, &wopt));
    ASSERT_TRUE(sock->is_overcrowded());

    brpc::policy::H2Context* ctx =
        new brpc::policy::H2Context(sock.get(), nullptr);
    CHECK_EQ(ctx->Init(), 0);
    sock->initialize_parsing_context(&ctx);
    ctx->_conn_state = brpc::policy::H2_CONNECTION_READY;

    // The PING must not be answered by bypassing the write cap: when the
    // connection is overcrowded the ack write fails, the connection errors
    // out (RFC 7540 5.4.1) and no PONG is queued. Before the fix the ack
    // write always succeeded (ignore_eovercrowded) and the connection kept
    // asking for more data, so this parse ended with NOT_ENOUGH_DATA.
    butil::IOBuf ping;
    char pingbuf[brpc::policy::FRAME_HEAD_SIZE + 8];
    brpc::policy::SerializeFrameHead(
        pingbuf, 8, brpc::policy::H2_FRAME_PING, 0, 0);
    ping.append(pingbuf, sizeof(pingbuf));
    ping.append(std::string(8, '\0'));  // opaque payload
    const int64_t before =
        sock->_unwritten_bytes.load(butil::memory_order_relaxed);
    const brpc::ParseResult pr =
        brpc::policy::ParseH2Message(&ping, sock.get(), false, nullptr);
    ASSERT_EQ(before,
              sock->_unwritten_bytes.load(butil::memory_order_relaxed));
    // The overcrowded connection must terminate parsing instead of accepting
    // the PING and queueing a PONG past the socket write cap.
    ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
}

TEST_F(HttpTest, socket_overcrowded_state_tracks_pending_writes) {
    int fds[2];
    ASSERT_EQ(0, pipe(fds));
    butil::fd_guard read_fd(fds[0]);
    ASSERT_EQ(0, butil::make_non_blocking(read_fd));
    brpc::SocketOptions options;
    options.fd = fds[1];
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr sock;
    ASSERT_EQ(0, brpc::Socket::Address(id, &sock));

    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_socket_max_unwritten_bytes = 64;

    butil::IOBuf data;
    data.append(std::string(1024 * 1024, 'x'));
    ASSERT_EQ(0, sock->Write(&data));
    ASSERT_TRUE(sock->is_overcrowded());

    brpc::FLAGS_socket_max_unwritten_bytes = 0;
    ASSERT_FALSE(sock->is_overcrowded());
    brpc::FLAGS_socket_max_unwritten_bytes = 64;

    char buf[8192];
    const int max_wait_iterations = 1000;
    for (int i = 0;
         i < max_wait_iterations && sock->is_overcrowded(); ++i) {
        ssize_t nread;
        while ((nread = read(read_fd, buf, sizeof(buf))) > 0) {}
        ASSERT_EQ(-1, nread);
        ASSERT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK);
        bthread_usleep(1000);
    }
    ASSERT_FALSE(sock->is_overcrowded());
}

TEST_F(HttpTest, http2_goaway_with_debug_data) {
    // GOAWAY payload is Last-Stream-ID(4) | Error Code(4) | Debug Data(*).
    const uint32_t payload_size = 16;
    char goawaybuf[brpc::policy::FRAME_HEAD_SIZE + payload_size];
    brpc::policy::SerializeFrameHead(goawaybuf, payload_size,
                                     brpc::policy::H2_FRAME_GOAWAY, 0, 0);
    char* p = goawaybuf + brpc::policy::FRAME_HEAD_SIZE;
    // Last-Stream-ID=1, with the reserved bit set so it must be masked off.
    p[0] = (char)0x80; p[1] = 0; p[2] = 0; p[3] = 1;
    // Error Code = H2_NO_ERROR
    p[4] = 0; p[5] = 0; p[6] = 0; p[7] = 0;
    // Debug Data whose last 8 bytes would be read as the two fields above.
    p[8] = (char)0xff; p[9] = (char)0xff; p[10] = (char)0xff; p[11] = (char)0xff;
    p[12] = 0; p[13] = 0; p[14] = 0; p[15] = 0;

    butil::IOBuf buf;
    buf.append(goawaybuf, brpc::policy::FRAME_HEAD_SIZE + payload_size);

    brpc::policy::H2Context* ctx =
        new brpc::policy::H2Context(_h2_client_sock.get(), nullptr);
    CHECK_EQ(ctx->Init(), 0);
    _h2_client_sock->initialize_parsing_context(&ctx);
    ctx->_conn_state = brpc::policy::H2_CONNECTION_READY;
    brpc::policy::ParseH2Message(&buf, _h2_client_sock.get(), false, nullptr);

    // Reading the debug data instead would leave -1 here, which disables the
    // `_goaway_stream_id >= 0' check in TryToInsertStream.
    ASSERT_EQ(1, ctx->_goaway_stream_id);
}

TEST_F(HttpTest, http2_invalid_settings) {
    {
        brpc::Server server;
        brpc::ServerOptions options;
        options.h2_settings.stream_window_size = brpc::H2Settings::MAX_WINDOW_SIZE + 1;
        ASSERT_EQ(-1, server.Start("127.0.0.1:0", &options));
    }
    {
        brpc::Server server;
        brpc::ServerOptions options;
        options.h2_settings.max_frame_size =
            brpc::H2Settings::DEFAULT_MAX_FRAME_SIZE - 1;
        ASSERT_EQ(-1, server.Start("127.0.0.1:0", &options));
    }
    {
        brpc::Server server;
        brpc::ServerOptions options;
        options.h2_settings.max_frame_size =
            brpc::H2Settings::MAX_OF_MAX_FRAME_SIZE + 1;
        ASSERT_EQ(-1, server.Start("127.0.0.1:0", &options));
    }
}

TEST_F(HttpTest, http2_not_closing_socket_when_rpc_timeout) {
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;
    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = "h2";
    ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));

    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(EXP_REQUEST);
    {
        // make a successful call to create the connection first
        brpc::Controller cntl;
        cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
        cntl.http_request().uri() = "/EchoService/Echo";
        channel.CallMethod(nullptr, &cntl, &req, &res, nullptr);
        ASSERT_FALSE(cntl.Failed());
        ASSERT_EQ(EXP_RESPONSE, res.message());
    }

    brpc::SocketUniquePtr main_ptr;
    EXPECT_EQ(brpc::Socket::Address(channel._server_id, &main_ptr), 0);
    brpc::SocketId agent_id = main_ptr->_agent_socket_id.load(butil::memory_order_relaxed);

    for (int i = 0; i < 4; i++) {
        brpc::Controller cntl;
        cntl.set_timeout_ms(50);
        cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
        cntl.http_request().uri() = "/EchoService/Echo?sleep_ms=300";
        channel.CallMethod(nullptr, &cntl, &req, &res, nullptr);
        ASSERT_TRUE(cntl.Failed());

        brpc::SocketUniquePtr ptr;
        brpc::SocketId id = main_ptr->_agent_socket_id.load(butil::memory_order_relaxed);
        EXPECT_EQ(id, agent_id);
    }

    {
        // make a successful call again to make sure agent_socket not changing
        brpc::Controller cntl;
        cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
        cntl.http_request().uri() = "/EchoService/Echo";
        channel.CallMethod(nullptr, &cntl, &req, &res, nullptr);
        ASSERT_FALSE(cntl.Failed());
        ASSERT_EQ(EXP_RESPONSE, res.message());
        brpc::SocketUniquePtr ptr;
        brpc::SocketId id = main_ptr->_agent_socket_id.load(butil::memory_order_relaxed);
        EXPECT_EQ(id, agent_id);
    }
}

TEST_F(HttpTest, http2_header_after_data) {
    brpc::Controller cntl;

    // Prepare request
    butil::IOBuf req_out;
    int h2_stream_id = 0;
    MakeH2EchoRequestBuf(&req_out, &cntl, &h2_stream_id);

    // Prepare response to res_out
    butil::IOBuf res_out;
    {
        butil::IOBuf data_buf;
        test::EchoResponse res;
        res.set_message(EXP_RESPONSE);
        {
            butil::IOBufAsZeroCopyOutputStream wrapper(&data_buf);
            EXPECT_TRUE(res.SerializeToZeroCopyStream(&wrapper));
        }
        brpc::policy::H2Context* ctx =
            static_cast<brpc::policy::H2Context*>(_h2_client_sock->parsing_context());
        brpc::HPacker& hpacker = ctx->hpacker();
        butil::IOBufAppender header1_appender;
        brpc::HPackOptions options;
        options.encode_name = false;    /* disable huffman encoding */
        options.encode_value = false;
        {
            brpc::HPacker::Header header(":status", "200");
            hpacker.Encode(&header1_appender, header, options);
        }
        {
            brpc::HPacker::Header header("content-length",
                    butil::string_printf("%llu", (unsigned long long)data_buf.size()));
            hpacker.Encode(&header1_appender, header, options);
        }
        {
            brpc::HPacker::Header header("content-type", "application/proto");
            hpacker.Encode(&header1_appender, header, options);
        }
        {
            brpc::HPacker::Header header("user-defined1", "a");
            hpacker.Encode(&header1_appender, header, options);
        }
        butil::IOBuf header1;
        header1_appender.move_to(header1);

        char headbuf[brpc::policy::FRAME_HEAD_SIZE];
        // 0x4 is END_HEADERS: this is a complete header section, the second
        // HEADERS frame below is the trailer section. Leaving it unset made
        // the frame sequence invalid (RFC 9113 section 6.10) while still
        // exercising the merging this test is about.
        brpc::policy::SerializeFrameHead(headbuf, header1.size(),
                brpc::policy::H2_FRAME_HEADERS, 0x4, h2_stream_id);
        // append header1
        res_out.append(headbuf, sizeof(headbuf));
        res_out.append(butil::IOBuf::Movable(header1));

        brpc::policy::SerializeFrameHead(headbuf, data_buf.size(),
            brpc::policy::H2_FRAME_DATA, 0, h2_stream_id);
        // append data
        res_out.append(headbuf, sizeof(headbuf));
        res_out.append(butil::IOBuf::Movable(data_buf));

        butil::IOBufAppender header2_appender;
        {
            brpc::HPacker::Header header("user-defined1", "overwrite-a");
            hpacker.Encode(&header2_appender, header, options);
        }
        {
            brpc::HPacker::Header header("user-defined2", "b");
            hpacker.Encode(&header2_appender, header, options);
        }
        butil::IOBuf header2;
        header2_appender.move_to(header2);

        brpc::policy::SerializeFrameHead(headbuf, header2.size(),
                brpc::policy::H2_FRAME_HEADERS, 0x05/* end header and stream */,
                h2_stream_id);
        // append header2
        res_out.append(headbuf, sizeof(headbuf));
        res_out.append(butil::IOBuf::Movable(header2));
    }
    // parse response
    brpc::ParseResult res_pr =
            brpc::policy::ParseH2Message(&res_out, _h2_client_sock.get(), false, nullptr);
    ASSERT_TRUE(res_pr.is_ok());
    // process response
    ProcessMessage(brpc::policy::ProcessHttpResponse, res_pr.message(), false);
    ASSERT_FALSE(cntl.Failed());

    brpc::HttpHeader& res_header = cntl.http_response();
    ASSERT_EQ(res_header.content_type(), "application/proto");
    // Check overlapped header is overwritten by the latter.
    const std::string* user_defined1 = res_header.GetHeader("user-defined1");
    ASSERT_EQ(*user_defined1, "a,overwrite-a");
    const std::string* user_defined2 = res_header.GetHeader("user-defined2");
    ASSERT_EQ(*user_defined2, "b");
}

TEST_F(HttpTest, http2_goaway_sanity) {
    brpc::Controller cntl;
    // Prepare request
    butil::IOBuf req_out;
    int h2_stream_id = 0;
    MakeH2EchoRequestBuf(&req_out, &cntl, &h2_stream_id);
    // Prepare response
    butil::IOBuf res_out;
    MakeH2EchoResponseBuf(&res_out, h2_stream_id);
    // append goaway
    char goawaybuf[9 /*FRAME_HEAD_SIZE*/ + 8];
    brpc::policy::SerializeFrameHead(goawaybuf, 8, brpc::policy::H2_FRAME_GOAWAY, 0, 0);
    SaveUint32(goawaybuf + 9, 0x7fffd8ef /*last stream id*/);
    SaveUint32(goawaybuf + 13, brpc::H2_NO_ERROR);
    res_out.append(goawaybuf, sizeof(goawaybuf));
    // parse response
    brpc::ParseResult res_pr =
            brpc::policy::ParseH2Message(&res_out, _h2_client_sock.get(), false, nullptr);
    ASSERT_TRUE(res_pr.is_ok());
    // process response
    ProcessMessage(brpc::policy::ProcessHttpResponse, res_pr.message(), false);
    ASSERT_TRUE(!cntl.Failed());

    // parse GOAWAY
    res_pr = brpc::policy::ParseH2Message(&res_out, _h2_client_sock.get(), false, nullptr);
    ASSERT_EQ(res_pr.error(), brpc::PARSE_ERROR_NOT_ENOUGH_DATA);

    // Since GOAWAY has been received, the next request should fail
    brpc::policy::H2UnsentRequest* h2_req = brpc::policy::H2UnsentRequest::New(&cntl);
    cntl._current_call.stream_user_data = h2_req;
    brpc::SocketMessage* socket_message = nullptr;
    brpc::policy::PackH2Request(nullptr, &socket_message, cntl.call_id().value,
                                nullptr, &cntl, butil::IOBuf(), nullptr);
    butil::IOBuf dummy;
    butil::Status st = socket_message->AppendAndDestroySelf(&dummy, _h2_client_sock.get());
    ASSERT_EQ(st.error_code(), brpc::ELOGOFF);
    ASSERT_TRUE(st.error_data().ends_with("the connection just issued GOAWAY"));
    // Release the reference held by stream_user_data (which is normally released
    // by Controller::Call::OnComplete) to avoid leaking the H2UnsentRequest.
    h2_req->DestroyStreamUserData(_h2_client_sock, &cntl, 0, false);
}

class AfterRecevingGoAway : public ::google::protobuf::Closure {
public:
    void Run() {
        ASSERT_EQ(brpc::EHTTP, cntl.ErrorCode());
        delete this;
    }
    brpc::Controller cntl;
};

TEST_F(HttpTest, http2_handle_goaway_streams) {
    const butil::EndPoint ep(butil::IP_ANY, 5961);
    butil::fd_guard listenfd(butil::tcp_listen(ep));
    ASSERT_GT(listenfd, 0);

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_H2;
    ASSERT_EQ(0, channel.Init(ep, &options));

    int req_size = 10;
    std::vector<brpc::CallId> ids(req_size);
    for (int i = 0; i < req_size; i++) {
        AfterRecevingGoAway* done = new AfterRecevingGoAway;
        brpc::Controller& cntl = done->cntl;
        ids.push_back(cntl.call_id());
        cntl.set_timeout_ms(-1);
        cntl.http_request().uri() = "/it-doesnt-matter";
        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, done);
    }

    int servfd = accept(listenfd, nullptr, nullptr);
    ASSERT_GT(servfd, 0);
    // Sleep for a while to make sure that server has received all data.
    bthread_usleep(2000);
    char goawaybuf[brpc::policy::FRAME_HEAD_SIZE + 8];
    SerializeFrameHead(goawaybuf, 8, brpc::policy::H2_FRAME_GOAWAY, 0, 0);
    SaveUint32(goawaybuf + brpc::policy::FRAME_HEAD_SIZE, 0);
    SaveUint32(goawaybuf + brpc::policy::FRAME_HEAD_SIZE + 4, 0);
    ASSERT_EQ((ssize_t)brpc::policy::FRAME_HEAD_SIZE + 8, ::write(servfd, goawaybuf, brpc::policy::FRAME_HEAD_SIZE + 8));

    // After receving GOAWAY, the callbacks in client should be run correctly.
    for (int i = 0; i < req_size; i++) {
        brpc::Join(ids[i]);
    }
}

// RFC 9113 8.3.1: :path MUST NOT be empty and MUST begin with '/', the only
// exception being the asterisk-form that OPTIONS uses. Violating that makes
// the request malformed, which 8.1.1 turns into a stream error.
TEST_F(HttpTest, http2_reject_path_not_starting_with_slash) {
    brpc::policy::H2Context* h2_ctx =
        new brpc::policy::H2Context(_socket.get(), &_server);
    ASSERT_EQ(0, h2_ctx->Init());
    _socket->initialize_parsing_context(&h2_ctx);

    // Encoding and decoding go through the same HPacker here, which is fine:
    // it keeps the encoding and decoding tables apart and the header below is
    // indexed into neither.
    brpc::HPackOptions options;
    options.index_policy = brpc::HPACK_NOT_INDEX_HEADER;

    struct PathCase {
        const char* path;
        bool accepted;
    };
    const PathCase kCases[] = {
        { "/flags", true },
        { "/", true },
        { "/flags?setvalue=1", true },
        // Asterisk-form. Only OPTIONS may use it, but it is taken from any
        // method here, see the comment on the check.
        { "*", true },
        { "flags", false },
        { "", false },
        { "flags/port", false },
        { "*/flags", false },
        { "http://somewhere/flags", false },  // absolute-form
    };
    int stream_id = 1;
    for (const PathCase& c : kCases) {
        butil::IOBufAppender appender;
        brpc::HPacker::Header header(":path", c.path);
        h2_ctx->hpacker().Encode(&appender, header, options);
        butil::IOBuf buf;
        appender.move_to(buf);

        brpc::policy::H2StreamContext* h2_msg =
            new brpc::policy::H2StreamContext(false);
        h2_msg->Init(h2_ctx, stream_id);
        brpc::policy::H2ParseResult res =
            ConsumeHeadersBlock(h2_msg, buf, stream_id);
        if (c.accepted) {
            ASSERT_TRUE(res.is_ok()) << "path=`" << c.path << "': "
                                     << brpc::H2ErrorToString(res.error());
        } else {
            // A bad :path makes the request malformed, not the connection
            // unusable, so only this stream is reset.
            ASSERT_EQ(brpc::H2_PROTOCOL_ERROR, res.error())
                << "path=`" << c.path << '\'';
            ASSERT_EQ(stream_id, res.stream_id()) << "path=`" << c.path << '\'';
        }
        stream_id += 2;
        h2_msg->Destroy();
    }
}

TEST_F(HttpTest, spring_protobuf_content_type) {
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = "http";
    ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));

    brpc::Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(EXP_REQUEST);
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.http_request().uri() = "/EchoService/Echo";
    cntl.http_request().set_content_type("application/x-protobuf");
    cntl.request_attachment().append(req.SerializeAsString());
    channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed());
    ASSERT_EQ("application/x-protobuf", cntl.http_response().content_type());
    ASSERT_TRUE(res.ParseFromString(cntl.response_attachment().to_string()));
    ASSERT_EQ(EXP_RESPONSE, res.message());

    brpc::Controller cntl2;
    test::EchoService_Stub stub(&channel);
    res.Clear();
    cntl2.http_request().set_content_type("application/x-protobuf");
    stub.Echo(&cntl2, &req, &res, nullptr);
    ASSERT_FALSE(cntl2.Failed());
    ASSERT_EQ(EXP_RESPONSE, res.message());
    ASSERT_EQ("application/x-protobuf", cntl2.http_response().content_type());
}

TEST_F(HttpTest, dump_http_request) {
    // save origin value of gflag
    auto rpc_dump_dir = brpc::FLAGS_rpc_dump_dir;
    auto rpc_dump_max_requests_in_one_file = brpc::FLAGS_rpc_dump_max_requests_in_one_file;

    // set gflag and global variable in order to be sure to dump request
    brpc::FLAGS_rpc_dump = true;
    brpc::FLAGS_rpc_dump_dir = "dump_http_request";
    brpc::FLAGS_rpc_dump_max_requests_in_one_file = 1;
    brpc::g_rpc_dump_sl.ever_grabbed = true;
    brpc::g_rpc_dump_sl.sampling_range = bvar::COLLECTOR_SAMPLING_BASE;

    // init channel
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = "http";
    ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));

    // send request and dump it to file
    {
        test::EchoRequest req;
        req.set_message(EXP_REQUEST);
        std::string req_json;
        ASSERT_TRUE(json2pb::ProtoMessageToJson(req, &req_json));

        brpc::Controller cntl;
        cntl.http_request().uri() = "/EchoService/Echo";
        cntl.http_request().set_content_type("application/json");
        cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
        cntl.request_attachment() = req_json;
        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_FALSE(cntl.Failed());

        // sleep 1s, because rpc_dump doesn't run immediately
        sleep(1);
    }

    // replay request from dump file
    {
        brpc::SampleIterator it(brpc::FLAGS_rpc_dump_dir);
        brpc::SampledRequest* sample = it.Next();
        ASSERT_NE(nullptr, sample);

        std::unique_ptr<brpc::SampledRequest> sample_guard(sample);

        // the logic of next code is same as that in rpc_replay.cpp
        ASSERT_EQ(sample->meta.protocol_type(), brpc::PROTOCOL_HTTP);
        brpc::Controller cntl;
        cntl.reset_sampled_request(sample_guard.release());
        brpc::HttpMessage http_message;
        http_message.ParseFromIOBuf(sample->request);
        cntl.http_request().Swap(http_message.header());
        // clear origin Host in header
        cntl.http_request().RemoveHeader("Host");
        cntl.http_request().uri().set_host("");
        cntl.request_attachment() = http_message.body().movable();

        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_FALSE(cntl.Failed());
        ASSERT_EQ("application/json", cntl.http_response().content_type());

        std::string res_json = cntl.response_attachment().to_string();
        test::EchoResponse res;
        json2pb::Json2PbOptions options;
        ASSERT_TRUE(json2pb::JsonToProtoMessage(res_json, &res, options));
        ASSERT_EQ(EXP_RESPONSE, res.message());
    }

    // delete dump directory
    butil::DeleteFile(butil::FilePath(brpc::FLAGS_rpc_dump_dir), true);

    // restore gflag and global variable
    brpc::FLAGS_rpc_dump = false;
    brpc::FLAGS_rpc_dump_dir = rpc_dump_dir;
    brpc::FLAGS_rpc_dump_max_requests_in_one_file = rpc_dump_max_requests_in_one_file;
    brpc::g_rpc_dump_sl.ever_grabbed = false;
    brpc::g_rpc_dump_sl.sampling_range = 0;
}

TEST_F(HttpTest, proto_text_content_type) {
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = "http";
    ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));

    brpc::Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(EXP_REQUEST);
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.http_request().uri() = "/EchoService/Echo";
    cntl.http_request().set_content_type("application/proto-text");
    std::string req_text;
    ASSERT_TRUE(google::protobuf::TextFormat::PrintToString(req, &req_text));
    cntl.request_attachment().append(req_text);
    channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << req_text;
    ASSERT_EQ("application/proto-text", cntl.http_response().content_type());
    ASSERT_TRUE(google::protobuf::TextFormat::ParseFromString(
            cntl.response_attachment().to_string(), &res));
    ASSERT_EQ(EXP_RESPONSE, res.message());

    test::EchoService_Stub stub(&channel);
    cntl.Reset();
    cntl.http_request().set_content_type("application/proto-text");
    res.Clear();
    stub.Echo(&cntl, &req, &res, nullptr);
    ASSERT_FALSE(cntl.Failed());
    ASSERT_EQ(EXP_RESPONSE, res.message());
    ASSERT_EQ("application/proto-text", cntl.http_response().content_type());
}

TEST_F(HttpTest, proto_json_content_type) {
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = "http";
    ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));

    brpc::Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(EXP_REQUEST);
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.http_request().uri() = "/EchoService/Echo";
    cntl.http_request().set_content_type("application/proto-json");
    json2pb::Pb2ProtoJsonOptions json_options;
    butil::IOBufAsZeroCopyOutputStream output_stream(&cntl.request_attachment());
    ASSERT_TRUE(json2pb::ProtoMessageToProtoJson(req, &output_stream, json_options));
    channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ("application/proto-json", cntl.http_response().content_type());
    json2pb::ProtoJson2PbOptions parse_options;
    parse_options.ignore_unknown_fields = true;
    butil::IOBufAsZeroCopyInputStream input_stream(cntl.response_attachment());
    ASSERT_TRUE(json2pb::ProtoJsonToProtoMessage(&input_stream, &res, parse_options));
    ASSERT_EQ(EXP_RESPONSE, res.message());

    test::EchoService_Stub stub(&channel);
    cntl.Reset();
    cntl.http_request().set_content_type("application/proto-json");
    res.Clear();
    stub.Echo(&cntl, &req, &res, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(EXP_RESPONSE, res.message());
    ASSERT_EQ("application/proto-json", cntl.http_response().content_type());
}

class HttpServiceImpl : public ::test::HttpService {
    public:
    void Head(::google::protobuf::RpcController* cntl_base,
        const ::test::HttpRequest*,
        ::test::HttpResponse*,
        ::google::protobuf::Closure* done) override {
        brpc::ClosureGuard done_guard(done);
        brpc::Controller* cntl = static_cast<brpc::Controller*>(cntl_base);
        ASSERT_EQ(cntl->http_request().method(), brpc::HTTP_METHOD_HEAD);
        const std::string* index = cntl->http_request().GetHeader("x-db-index");
        ASSERT_NE(nullptr, index);
        int i;
        ASSERT_TRUE(butil::StringToInt(*index, &i));
        cntl->http_response().set_content_type("text/plain");
        if (i % 2 == 0) {
            cntl->http_response().SetHeader("Content-Length",
                EXP_RESPONSE_CONTENT_LENGTH);
        } else {
            cntl->http_response().SetHeader("Transfer-Encoding",
                EXP_RESPONSE_TRANSFER_ENCODING);
        }
    }

    void Expect(::google::protobuf::RpcController* cntl_base,
        const ::test::HttpRequest*,
        ::test::HttpResponse*,
        ::google::protobuf::Closure* done) override {
        brpc::ClosureGuard done_guard(done);
        brpc::Controller* cntl = static_cast<brpc::Controller*>(cntl_base);
        const std::string* expect = cntl->http_request().GetHeader("Expect");
        ASSERT_TRUE(expect != nullptr);
        ASSERT_EQ("100-continue", *expect);
        ASSERT_EQ(cntl->http_request().method(), brpc::HTTP_METHOD_POST);
        cntl->response_attachment().append("world");
    }
};

TEST_F(HttpTest, http_head) {
    brpc::Server server;
    HttpServiceImpl svc;
    ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));
    int port = server.listen_address().port;

    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_HTTP;
    ASSERT_EQ(0, channel.Init(butil::EndPoint(butil::my_ip(), port), &options));
    for (int i = 0; i < 100; ++i) {
        brpc::Controller cntl;
        cntl.http_request().set_method(brpc::HTTP_METHOD_HEAD);
        cntl.http_request().uri().set_path("/HttpService/Head");
        cntl.http_request().SetHeader("x-db-index", butil::IntToString(i));
        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);

        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        if (i % 2 == 0) {
            const std::string* content_length
                = cntl.http_response().GetHeader("content-length");
            ASSERT_NE(nullptr, content_length);
            ASSERT_EQ(EXP_RESPONSE_CONTENT_LENGTH, *content_length);
        } else {
            const std::string* transfer_encoding
                = cntl.http_response().GetHeader("Transfer-Encoding");
            ASSERT_NE(nullptr, transfer_encoding);
            ASSERT_EQ(EXP_RESPONSE_TRANSFER_ENCODING, *transfer_encoding);
        }
    }
}

#define BRPC_CRLF "\r\n"

void MakeHttpRequestHeaders(butil::IOBuf* out,
                            brpc::HttpHeader* h,
                            const butil::EndPoint& remote_side) {
    butil::IOBufBuilder os;
    os << HttpMethod2Str(h->method()) << ' ';
    const brpc::URI& uri = h->uri();
    uri.PrintWithoutHost(os); // host is sent by "Host" header.
    os << " HTTP/" << h->major_version() << '.'
       << h->minor_version() << BRPC_CRLF;
    //rfc 7230#section-5.4:
    //A client MUST send a Host header field in all HTTP/1.1 request
    //messages. If the authority component is missing or undefined for
    //the target URI, then a client MUST send a Host header field with an
    //empty field-value.
    //rfc 7231#sec4.3:
    //the request-target consists of only the host name and port number of
    //the tunnel destination, seperated by a colon. For example,
    //Host: server.example.com:80
    if (h->GetHeader("host") == nullptr) {
        os << "Host: ";
        if (!uri.host().empty()) {
            os << uri.host();
            if (uri.port() >= 0) {
                os << ':' << uri.port();
            }
        } else if (remote_side.port != 0) {
            os << remote_side;
        }
        os << BRPC_CRLF;
    }
    if (!h->content_type().empty()) {
        os << "Content-Type: " << h->content_type()
           << BRPC_CRLF;
    }
    for (brpc::HttpHeader::HeaderIterator it = h->HeaderBegin();
         it != h->HeaderEnd(); ++it) {
        os << it->first << ": " << it->second << BRPC_CRLF;
    }
    if (h->GetHeader("Accept") == nullptr) {
        os << "Accept: */*" BRPC_CRLF;
    }
    // The fake "curl" user-agent may let servers return plain-text results.
    if (h->GetHeader("User-Agent") == nullptr) {
        os << "User-Agent: brpc/1.0 curl/7.0" BRPC_CRLF;
    }
    const std::string& user_info = h->uri().user_info();
    if (!user_info.empty() && h->GetHeader("Authorization") == nullptr) {
        // NOTE: just assume user_info is well formatted, namely
        // "<user_name>:<password>". Users are very unlikely to add extra
        // characters in this part and even if users did, most of them are
        // invalid and rejected by http_parser_parse_url().
        std::string encoded_user_info;
        butil::Base64Encode(user_info, &encoded_user_info);
        os << "Authorization: Basic " << encoded_user_info << BRPC_CRLF;
    }
    os << BRPC_CRLF;  // CRLF before content
    os.move_to(*out);
}

#undef BRPC_CRLF

void ReadOneResponse(brpc::SocketUniquePtr& sock,
    brpc::DestroyingPtr<brpc::policy::HttpContext>& imsg_guard) {
#if defined(OS_LINUX)
    ASSERT_EQ(0, bthread_fd_wait(sock->fd(), EPOLLIN));
#elif defined(OS_MACOSX)
    ASSERT_EQ(0, bthread_fd_wait(sock->fd(), EVFILT_READ));
#endif

    butil::IOPortal read_buf;
    int64_t start_time = butil::cpuwide_time_us();
    while (true) {
        const ssize_t nr = read_buf.append_from_file_descriptor(sock->fd(), 4096);
        LOG(INFO) << "nr=" << nr;
        LOG(INFO) << butil::ToPrintableString(read_buf);
        ASSERT_TRUE(nr > 0 || (nr < 0 && errno == EAGAIN));
        if (errno == EAGAIN) {
            ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L) << "Too long!";
            bthread_usleep(1000);
            continue;
        }
        brpc::ParseResult pr = brpc::policy::ParseHttpMessage(&read_buf, sock.get(), false, nullptr);
        ASSERT_TRUE(pr.error() == brpc::PARSE_ERROR_NOT_ENOUGH_DATA || pr.is_ok());
        if (pr.is_ok()) {
            imsg_guard.reset(static_cast<brpc::policy::HttpContext*>(pr.message()));
            break;
        }
    }
    ASSERT_TRUE(read_buf.empty());
}

TEST_F(HttpTest, reject_connect_request_with_body_framing) {
    // A CONNECT request carrying Content-Length whose body is a second
    // request must be rejected with 400 instead of parsing the body as the
    // next request on the connection.
    butil::IOBuf buf;
    buf.append("CONNECT a.com:443 HTTP/1.1\r\n"
               "Host: a.com:443\r\n"
               "Content-Length: 25\r\n\r\n"
               "GET /health HTTP/1.1\r\n\r\n");
    brpc::ParseResult result =
        brpc::policy::ParseHttpMessage(&buf, _socket.get(), false, nullptr);
    EXPECT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, result.error());
    int bytes_in_pipe = 0;
    ASSERT_EQ(0, ioctl(_pipe_fds[0], FIONREAD, &bytes_in_pipe));
    ASSERT_GT(bytes_in_pipe, 0);
    butil::IOPortal response;
    ASSERT_EQ(bytes_in_pipe,
              response.append_from_file_descriptor(_pipe_fds[0], bytes_in_pipe));
    EXPECT_NE(std::string::npos, response.to_string().find(" 400 "));

    // The body bytes are never parsed as a request.
    const size_t old_size = buf.size();
    result = brpc::policy::ParseHttpMessage(&buf, _socket.get(), false, nullptr);
    EXPECT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, result.error());
    EXPECT_EQ(old_size, buf.size());
    ASSERT_EQ(0, ioctl(_pipe_fds[0], FIONREAD, &bytes_in_pipe));
    EXPECT_EQ(0, bytes_in_pipe);
}

TEST_F(HttpTest, http_expect) {
    brpc::Server server;
    HttpServiceImpl svc;
    ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));

    const butil::EndPoint ep = server.listen_address();
    brpc::SocketOptions options;
    options.remote_side = ep;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr sock;
    ASSERT_EQ(0, brpc::Socket::Address(id, &sock));

    butil::IOBuf content;
    content.append("hello");
    brpc::HttpHeader header;
    header.set_method(brpc::HTTP_METHOD_POST);
    header.uri().set_path("/HttpService/Expect");
    header.SetHeader("Expect", "100-continue");
    header.SetHeader("Content-Length", std::to_string(content.size()));
    butil::IOBuf header_buf;
    MakeHttpRequestHeaders(&header_buf, &header, ep);
    LOG(INFO) << butil::ToPrintableString(header_buf);
    butil::IOBuf request_buf(header_buf);
    request_buf.append(content);

    ASSERT_EQ(0, sock->Write(&header_buf));
    int64_t start_time = butil::cpuwide_time_us();
    while (sock->fd() < 0) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L) << "Too long!";
    }
    // 100 Continue
    brpc::DestroyingPtr<brpc::policy::HttpContext> imsg_guard;
    ReadOneResponse(sock, imsg_guard);
    ASSERT_EQ(imsg_guard->header().status_code(), brpc::HTTP_STATUS_CONTINUE);

    ASSERT_EQ(0, sock->Write(&content));
    // 200 Ok
    ReadOneResponse(sock, imsg_guard);
    ASSERT_EQ(imsg_guard->header().status_code(), brpc::HTTP_STATUS_OK);

    ASSERT_EQ(0, sock->Write(&request_buf));
    // 200 Ok
    ReadOneResponse(sock, imsg_guard);
    ASSERT_EQ(imsg_guard->header().status_code(), brpc::HTTP_STATUS_OK);
}

TEST_F(HttpTest, http_expect_answered_once) {
    brpc::Server server;
    HttpServiceImpl svc;
    ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));

    const butil::EndPoint ep = server.listen_address();
    brpc::SocketOptions options;
    options.remote_side = ep;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr sock;
    ASSERT_EQ(0, brpc::Socket::Address(id, &sock));

    butil::IOBuf content;
    content.append("hello world");
    brpc::HttpHeader header;
    header.set_method(brpc::HTTP_METHOD_POST);
    header.uri().set_path("/HttpService/Expect");
    header.SetHeader("Expect", "100-continue");
    header.SetHeader("Content-Length", std::to_string(content.size()));
    butil::IOBuf header_buf;
    MakeHttpRequestHeaders(&header_buf, &header, ep);

    ASSERT_EQ(0, sock->Write(&header_buf));
    int64_t start_time = butil::cpuwide_time_us();
    while (sock->fd() < 0) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L) << "Too long!";
    }
    // 100 Continue
    brpc::DestroyingPtr<brpc::policy::HttpContext> imsg_guard;
    ReadOneResponse(sock, imsg_guard);
    ASSERT_EQ(imsg_guard->header().status_code(), brpc::HTTP_STATUS_CONTINUE);

    // Send the body in pieces with a pause in between, so that the server
    // gets each piece in a separate read. The expectation was already
    // answered above, so no piece may be answered with another 100 Continue.
    while (content.size() > 1) {
        butil::IOBuf piece;
        content.cutn(&piece, content.size() / 2);
        ASSERT_EQ(0, sock->Write(&piece));
        bthread_usleep(50 * 1000);
    }
    ASSERT_EQ(0, sock->Write(&content));
    // 200 Ok
    ReadOneResponse(sock, imsg_guard);
    ASSERT_EQ(imsg_guard->header().status_code(), brpc::HTTP_STATUS_OK);
}

TEST_F(HttpTest, pipelined_requests_get_one_response_each) {
    brpc::Server server;
    server.set_version("pipelined");
    ASSERT_EQ(0, server.Start(0, nullptr));

    const butil::EndPoint ep = server.listen_address();
    brpc::SocketOptions options;
    options.remote_side = ep;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr sock;
    ASSERT_EQ(0, brpc::Socket::Address(id, &sock));

    // Both requests in one write, so that the server reads them together.
    butil::IOBuf request_buf;
    request_buf.append("GET /health HTTP/1.1\r\nHost: a.com\r\n\r\n"
                       "GET /version HTTP/1.1\r\nHost: a.com\r\n\r\n");
    ASSERT_EQ(0, sock->Write(&request_buf));
    int64_t start_time = butil::cpuwide_time_us();
    while (sock->fd() < 0) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L) << "Too long!";
    }

    // The server may answer in any order.
    std::multiset<std::string> bodies;
    butil::IOPortal read_buf;
    start_time = butil::cpuwide_time_us();
    while (bodies.size() < 2) {
        const ssize_t nr = read_buf.append_from_file_descriptor(sock->fd(), 4096);
        if (nr < 0 && (errno == EAGAIN || errno == EINTR)) {
            ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L)
                << "Too long! bodies.size()=" << bodies.size();
            bthread_usleep(1000);
            continue;
        }
        ASSERT_GT(nr, 0);
        while (true) {
            brpc::ParseResult pr = brpc::policy::ParseHttpMessage(
                &read_buf, sock.get(), false, nullptr);
            if (!pr.is_ok()) {
                ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
                break;
            }
            brpc::DestroyingPtr<brpc::policy::HttpContext> imsg_guard(
                static_cast<brpc::policy::HttpContext*>(pr.message()));
            ASSERT_EQ(brpc::HTTP_STATUS_OK, imsg_guard->header().status_code());
            bodies.insert(imsg_guard->body().to_string());
        }
    }
    ASSERT_TRUE(read_buf.empty());
    const std::multiset<std::string> expected = {"OK", "pipelined"};
    ASSERT_EQ(expected, bodies);
}

// Test gRPC authentication failure response format
TEST_F(HttpTest, grpc_auth_failed_response) {
  // Set up an authenticator that returns authentication failure
  class FailingAuthenticator : public brpc::Authenticator {
  public:
    int GenerateCredential(std::string*) const override { return 0; }
    int VerifyCredential(const std::string&, const butil::EndPoint&, brpc::AuthContext*) const override {
      return -1;  // Simulate authentication failure
    }
    std::string GetUnauthorizedErrorText() const override {
      return "Authentication failed for gRPC";
    }
  };

  FailingAuthenticator failing_auth;
  const brpc::Authenticator* original_auth = _server._options.auth;
  _server._options.auth = &failing_auth;

  // Test HTTP/2.0 gRPC request authentication failure using H2StreamContext
  {
    // Create H2Context for the connection
    brpc::policy::H2Context* h2_ctx = new brpc::policy::H2Context(_socket.get(), &_server);
    ASSERT_EQ(0, h2_ctx->Init());
    _socket->initialize_parsing_context(&h2_ctx);

    // Create H2StreamContext representing a gRPC request
    brpc::policy::H2StreamContext* h2_msg = new brpc::policy::H2StreamContext(false);
    h2_msg->header().set_content_type("application/grpc");  // gRPC content type
    h2_msg->header().uri().set_path("/EchoService/Echo");
    h2_msg->header().set_method(brpc::HTTP_METHOD_POST);

    // Initialize the stream context with connection context and stream ID
    h2_msg->Init(h2_ctx, 1); // stream_id = 1
    h2_msg->_remote_ended = true;
    h2_msg->AddOneRefForStage2();
    ASSERT_EQ(0, h2_ctx->TryToInsertStream(1, h2_msg));

    // Set socket and arg using existing test pattern
    if (h2_msg->_socket == nullptr) {
      _socket->ReAddress(&h2_msg->_socket);
    }
    h2_msg->_arg = &_server;

    // Verify that authentication should fail for HTTP/2 gRPC request
    bool verify_result = brpc::policy::VerifyHttpRequest(h2_msg);
    EXPECT_FALSE(verify_result);

    // Check if response has been written to pipe for HTTP/2
    int bytes_in_pipe = 0;
    ioctl(_pipe_fds[0], FIONREAD, &bytes_in_pipe);
    EXPECT_GT(bytes_in_pipe, 0);

    // Read and verify HTTP/2 response content
    butil::IOPortal buf;
    EXPECT_EQ((ssize_t)bytes_in_pipe, buf.append_from_file_descriptor(_pipe_fds[0], 1024));

    // For HTTP/2, the response format should be different from HTTP/1.1
    // Let's check if it contains HTTP/2 frame data
    std::string response_str = buf.to_string();
    EXPECT_GT(response_str.length(), 0);

    // HTTP/2 gRPC response should contain:
    // 1. grpc-status header (error code)
    // 2. grpc-message header (error message)
    // 3. Our authentication failure text (might be URL encoded)
    EXPECT_TRUE(response_str.find("grpc-status") != std::string::npos);
    EXPECT_TRUE(response_str.find("grpc-message") != std::string::npos);
    EXPECT_TRUE(response_str.find("Authentication") != std::string::npos);
    EXPECT_TRUE(response_str.find("failed") != std::string::npos);
    EXPECT_TRUE(response_str.find("gRPC") != std::string::npos);

    h2_msg->Destroy();
  }

  // Restore original auth settings
  _server._options.auth = original_auth;
}

// Test HTTP/1.0 authentication failure response format
TEST_F(HttpTest, http10_auth_failed_response) {
  // Set up an authenticator that returns authentication failure
  class FailingAuthenticator : public brpc::Authenticator {
  public:
    int GenerateCredential(std::string*) const override { return 0; }
    int VerifyCredential(const std::string&, const butil::EndPoint&, brpc::AuthContext*) const override {
      return -1;  // Simulate authentication failure
    }
    std::string GetUnauthorizedErrorText() const override {
      return "Authentication failed for HTTP/1.0";
    }
  };

  FailingAuthenticator failing_auth;
  const brpc::Authenticator* original_auth = _server._options.auth;
  _server._options.auth = &failing_auth;

  // Test HTTP/1.0 request authentication failure (should return HTTP 403)
  {
    brpc::policy::HttpContext* http_msg = MakePostRequestMessage("/EchoService/Echo");
    http_msg->header().set_version(1, 0);  // Set to HTTP/1.0
    http_msg->header().set_content_type("application/json");  // Regular HTTP request

    // Use VerifyMessage to properly set up socket and arg (like other tests)
    VerifyMessage(http_msg, false);

    // Verify that authentication should fail for HTTP/1.0 request
    bool verify_result = brpc::policy::VerifyHttpRequest(http_msg);
    EXPECT_FALSE(verify_result);

    // Check HTTP/1.0 response format
    int bytes_in_pipe = 0;
    ioctl(_pipe_fds[0], FIONREAD, &bytes_in_pipe);
    EXPECT_GT(bytes_in_pipe, 0);

    butil::IOPortal buf;
    EXPECT_EQ((ssize_t)bytes_in_pipe, buf.append_from_file_descriptor(_pipe_fds[0], 1024));

    // Parse HTTP/1.0 response and verify format
    brpc::ParseResult pr = brpc::policy::ParseHttpMessage(&buf, _socket.get(), false, nullptr);
    EXPECT_EQ(brpc::PARSE_OK, pr.error());
    brpc::policy::HttpContext* response_msg = static_cast<brpc::policy::HttpContext*>(pr.message());

    // Verify HTTP/1.x response format (server may respond with 1.1 even for 1.0 requests)
    EXPECT_EQ(1, response_msg->header().major_version());
    EXPECT_TRUE(response_msg->header().minor_version() >= 0);
    EXPECT_EQ(brpc::HTTP_STATUS_FORBIDDEN, response_msg->header().status_code());

    // Check response body content
    std::string body_content = response_msg->body().to_string();
    EXPECT_TRUE(body_content.find("Authentication failed") != std::string::npos);
    EXPECT_TRUE(body_content.find("1004") != std::string::npos);  // brpc error code

    // Verify HTTP headers for HTTP/1.0
    const std::string* content_length = response_msg->header().GetHeader("Content-Length");
    EXPECT_TRUE(content_length != nullptr);
    EXPECT_GT(std::stoi(*content_length), 0);

    // Content-Type may not always be set for error responses, check if present
    const std::string* content_type = response_msg->header().GetHeader("Content-Type");
    if (content_type != nullptr) {
      // If present, should contain text
      EXPECT_TRUE(content_type->find("text") != std::string::npos);
    }

    response_msg->Destroy();
    http_msg->Destroy();
  }

  // Restore original auth settings
  _server._options.auth = original_auth;
}

} //namespace
