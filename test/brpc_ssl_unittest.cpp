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

// Baidu RPC - A framework to host and access services throughout Baidu.

// Date: Sun Jul 13 15:04:18 CST 2014

#include <netinet/in.h>
#include <sys/socket.h>
#include <fstream>
#include <memory>
#include <sstream>
#include <gtest/gtest.h>
#include <google/protobuf/descriptor.h>
#include <butil/time.h>
#include <butil/macros.h>
#include <butil/fd_guard.h>
#include <butil/files/scoped_file.h>
#include <butil/files/temp_file.h>
#ifndef USE_MESALINK
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#endif
#include <brpc/policy/baidu_rpc_meta.pb.h>
#include <brpc/policy/baidu_rpc_protocol.h>
#include <brpc/policy/most_common_message.h>
#include "brpc/global.h"
#include "brpc/socket.h"
#include "brpc/server.h"
#include "brpc/channel.h"
#include "brpc/socket_map.h"
#include "brpc/controller.h"
#include "brpc/details/ssl_helper.h"
#include "echo.pb.h"

namespace brpc {

void ExtractHostnames(X509* x, std::vector<std::string>* hostnames);
} // namespace brpc


int main(int argc, char* argv[]) {
    testing::InitGoogleTest(&argc, argv);
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true);
    brpc::GlobalInitializeOrDie();
    return RUN_ALL_TESTS();
}

bool g_delete = false;
const std::string EXP_REQUEST = "hello";
const std::string EXP_RESPONSE = "world";

class EchoServiceImpl : public test::EchoService {
public:
    EchoServiceImpl() : count(0) {}
    ~EchoServiceImpl() override { g_delete = true; }
    void Echo(google::protobuf::RpcController* cntl_base,
              const test::EchoRequest* request,
              test::EchoResponse* response,
              google::protobuf::Closure* done) override {
        brpc::ClosureGuard done_guard(done);
        brpc::Controller* cntl = (brpc::Controller*)cntl_base;
        count.fetch_add(1, butil::memory_order_relaxed);
        EXPECT_EQ(EXP_REQUEST, request->message());
        EXPECT_TRUE(cntl->is_ssl());

        response->set_message(EXP_RESPONSE);
        if (request->sleep_us() > 0) {
            LOG(INFO) << "Sleep " << request->sleep_us() << " us, protocol="
                      << cntl->request_protocol();
            bthread_usleep(request->sleep_us());
        }
    }

    butil::atomic<int64_t> count;
};

class SSLTest : public ::testing::Test{
protected:
    SSLTest() {};
    virtual ~SSLTest(){};
    virtual void SetUp() {};
    virtual void TearDown() {};
};

#ifndef USE_MESALINK
static void MarkCertificateFreed(void*, void* ptr, CRYPTO_EX_DATA*,
                                 int, long, void*) {
    if (ptr != nullptr) {
        *static_cast<bool*>(ptr) = true;
    }
}

TEST_F(SSLTest, diagnostic_print_releases_peer_certificate) {
    bool certificate_freed = false;
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> server_ctx(
        SSL_CTX_new(SSLv23_method()), SSL_CTX_free);
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> client_ctx(
        SSL_CTX_new(SSLv23_method()), SSL_CTX_free);
    ASSERT_TRUE(server_ctx);
    ASSERT_TRUE(client_ctx);
    ASSERT_EQ(1, SSL_CTX_use_certificate_chain_file(server_ctx.get(), "cert1.crt"));
    ASSERT_EQ(1, SSL_CTX_use_PrivateKey_file(
        server_ctx.get(), "cert1.key", SSL_FILETYPE_PEM));
    SSL_CTX_set_session_cache_mode(server_ctx.get(), SSL_SESS_CACHE_OFF);
    SSL_CTX_set_session_cache_mode(client_ctx.get(), SSL_SESS_CACHE_OFF);
    std::unique_ptr<SSL, decltype(&SSL_free)> server(
        SSL_new(server_ctx.get()), SSL_free);
    std::unique_ptr<SSL, decltype(&SSL_free)> client(
        SSL_new(client_ctx.get()), SSL_free);
    ASSERT_TRUE(server);
    ASSERT_TRUE(client);
    BIO* server_bio = nullptr;
    BIO* client_bio = nullptr;
    ASSERT_EQ(1, BIO_new_bio_pair(&server_bio, 0, &client_bio, 0));
    SSL_set_bio(server.get(), server_bio, server_bio);
    SSL_set_bio(client.get(), client_bio, client_bio);
    SSL_set_accept_state(server.get());
    SSL_set_connect_state(client.get());
    for (int i = 0; i < 100 &&
         (!SSL_is_init_finished(client.get()) ||
          !SSL_is_init_finished(server.get())); ++i) {
        for (SSL* ssl : {client.get(), server.get()}) {
            const int rc = SSL_do_handshake(ssl);
            if (rc != 1) {
                const int error = SSL_get_error(ssl, rc);
                ASSERT_TRUE(error == SSL_ERROR_WANT_READ ||
                            error == SSL_ERROR_WANT_WRITE) << error;
            }
        }
    }
    ASSERT_TRUE(SSL_is_init_finished(client.get()));
    ASSERT_TRUE(SSL_is_init_finished(server.get()));
    std::unique_ptr<X509, decltype(&X509_free)> peer(
        SSL_get_peer_certificate(client.get()), X509_free);
    ASSERT_TRUE(peer);
    static const int index = X509_get_ex_new_index(
        0, nullptr, nullptr, nullptr, MarkCertificateFreed);
    ASSERT_GE(index, 0);
    ASSERT_EQ(1, X509_set_ex_data(peer.get(), index, &certificate_freed));
    for (int i = 0; i < 10; ++i) {
        std::ostringstream os;
        brpc::Print(os, client.get(), "\n");
        EXPECT_NE(std::string::npos, os.str().find("peer_certificate={"));
        EXPECT_NE(std::string::npos, os.str().find("subject="));
    }
    EXPECT_FALSE(certificate_freed);
    peer.reset();
    client.reset();
    client_ctx.reset();
    EXPECT_TRUE(certificate_freed);
}
#endif  // USE_MESALINK

void* RunClosure(void* arg) {
    google::protobuf::Closure* done = (google::protobuf::Closure*)arg;
    done->Run();
    return nullptr;
}

void SendMultipleRPC(brpc::Channel* channel, int count) {
    for (int i = 0; i < count; ++i) {
        brpc::Controller cntl;
        test::EchoRequest req;
        test::EchoResponse res;
        req.set_message(EXP_REQUEST);
        test::EchoService_Stub stub(channel);
        stub.Echo(&cntl, &req, &res, nullptr);

        EXPECT_EQ(EXP_RESPONSE, res.message()) << cntl.ErrorText();
    }
}

TEST_F(SSLTest, sanity) {
    // Test RPC based on SSL + brpc protocol
    const int port = 8613;
    brpc::Server server;
    brpc::ServerOptions options;

    brpc::CertInfo cert;
    cert.certificate = "cert1.crt";
    cert.private_key = "cert1.key";
    options.mutable_ssl_options()->default_cert = cert;

    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(
        &echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(port, &options));

    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(EXP_REQUEST);
    {
        brpc::Channel channel;
        brpc::ChannelOptions coptions;
        coptions.mutable_ssl_options();
        coptions.mutable_ssl_options()->sni_name = "localhost";
        ASSERT_EQ(0, channel.Init("localhost", port, &coptions));

        brpc::Controller cntl;
        test::EchoService_Stub stub(&channel);
        stub.Echo(&cntl, &req, &res, nullptr);
        EXPECT_EQ(EXP_RESPONSE, res.message()) << cntl.ErrorText();
    }

    // stress test
    const int NUM = 5;
    const int COUNT = 3000;
    pthread_t tids[NUM];
    {
        brpc::Channel channel;
        brpc::ChannelOptions coptions;
        coptions.mutable_ssl_options();
        coptions.mutable_ssl_options()->sni_name = "localhost";
        ASSERT_EQ(0, channel.Init("127.0.0.1", port, &coptions));
        for (int i = 0; i < NUM; ++i) {
            google::protobuf::Closure* thrd_func =
                    brpc::NewCallback(SendMultipleRPC, &channel, COUNT);
            EXPECT_EQ(0, pthread_create(&tids[i], nullptr, RunClosure, thrd_func));
        }
        for (int i = 0; i < NUM; ++i) {
            pthread_join(tids[i], nullptr);
        }
    }
    {
        // Use HTTP
        brpc::Channel channel;
        brpc::ChannelOptions coptions;
        coptions.protocol = "http";
        coptions.mutable_ssl_options();
        coptions.mutable_ssl_options()->sni_name = "localhost";
        ASSERT_EQ(0, channel.Init("127.0.0.1", port, &coptions));
        for (int i = 0; i < NUM; ++i) {
            google::protobuf::Closure* thrd_func =
                    brpc::NewCallback(SendMultipleRPC, &channel, COUNT);
            EXPECT_EQ(0, pthread_create(&tids[i], nullptr, RunClosure, thrd_func));
        }
        for (int i = 0; i < NUM; ++i) {
            pthread_join(tids[i], nullptr);
        }
    }

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

TEST_F(SSLTest, force_ssl) {
    const int port = 8613;
    brpc::Server server;
    brpc::ServerOptions options;
    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(
        &echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));

    options.force_ssl = true;
    ASSERT_EQ(-1, server.Start(port, &options));

    brpc::CertInfo cert;
    cert.certificate = "cert1.crt";
    cert.private_key = "cert1.key";
    options.mutable_ssl_options()->default_cert = cert;

    ASSERT_EQ(0, server.Start(port, &options));

    test::EchoRequest req;
    req.set_message(EXP_REQUEST);
    {
        brpc::Channel channel;
        brpc::ChannelOptions coptions;
        coptions.mutable_ssl_options();
        coptions.mutable_ssl_options()->sni_name = "localhost";
        ASSERT_EQ(0, channel.Init("localhost", port, &coptions));

        brpc::Controller cntl;
        test::EchoService_Stub stub(&channel);
        test::EchoResponse res;
        stub.Echo(&cntl, &req, &res, nullptr);
        ASSERT_EQ(EXP_RESPONSE, res.message()) << cntl.ErrorText();
    }

    {
        brpc::Channel channel;
        ASSERT_EQ(0, channel.Init("localhost", port, nullptr));

        brpc::Controller cntl;
        test::EchoService_Stub stub(&channel);
        test::EchoResponse res;
        stub.Echo(&cntl, &req, &res, nullptr);
        ASSERT_TRUE(cntl.Failed());
    }

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

void CallServerWithExpectedPeerName(int port, const char* server_address,
                                    const char* expected_peer_name,
                                    bool expect_success) {
    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_HTTP;
    options.mutable_ssl_options()->verify.verify_mode =
        brpc::VerifyMode::VERIFY_PEER;
    options.mutable_ssl_options()->verify.verify_depth = 1;
    options.mutable_ssl_options()->verify.ca_file_path = "cert1.crt";
    if (expected_peer_name != nullptr) {
        options.mutable_ssl_options()->verify.expected_peer_name = expected_peer_name;
    }
    std::string url = server_address;
    url.append(":").append(std::to_string(port));
    ASSERT_EQ(0, channel.Init(url.c_str(), &options));

    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(EXP_REQUEST);
    brpc::Controller cntl;
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &req, &res, nullptr);
    if (expect_success) {
        EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
        EXPECT_EQ(EXP_RESPONSE, res.message());
    } else {
        EXPECT_TRUE(cntl.Failed());
    }
}

TEST_F(SSLTest, verify_peer_name) {
    const int port = 8613;
    brpc::Server server;
    brpc::ServerOptions server_options;
    brpc::CertInfo cert;
    cert.certificate = "cert1.crt";
    cert.private_key = "cert1.key";
    server_options.mutable_ssl_options()->default_cert = cert;

    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(
        &echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(port, &server_options));

    CallServerWithExpectedPeerName(port, "https://localhost", nullptr, true);
    CallServerWithExpectedPeerName(port, "https://127.0.0.1", nullptr, false);
    CallServerWithExpectedPeerName(
        port, "https://localhost", "wrong.local", false);

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

#ifndef USE_MESALINK
static void CreateIPv6Certificate(butil::TempFile* cert_file) {
    std::unique_ptr<BIO, decltype(&BIO_free)> cert_bio(
        BIO_new_file("cert1.crt", "r"), BIO_free);
    std::unique_ptr<BIO, decltype(&BIO_free)> key_bio(
        BIO_new_file("cert1.key", "r"), BIO_free);
    ASSERT_TRUE(cert_bio);
    ASSERT_TRUE(key_bio);
    std::unique_ptr<X509, decltype(&X509_free)> cert(
        PEM_read_bio_X509(cert_bio.get(), nullptr, nullptr, nullptr), X509_free);
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
        PEM_read_bio_PrivateKey(key_bio.get(), nullptr, nullptr, nullptr), EVP_PKEY_free);
    ASSERT_TRUE(cert);
    ASSERT_TRUE(key);
    // Besides the SAN, remove the key usage: it lacks keyCertSign, which
    // BoringSSL requires of a self-signed certificate.
    for (int nid : {NID_subject_alt_name, NID_key_usage}) {
        const int index = X509_get_ext_by_NID(cert.get(), nid, -1);
        ASSERT_GE(index, 0);
        X509_EXTENSION_free(X509_delete_ext(cert.get(), index));
    }
    char ip_san[] = "IP:::1";
    std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> san(
        X509V3_EXT_nconf_nid(nullptr, nullptr, NID_subject_alt_name, ip_san),
        X509_EXTENSION_free);
    ASSERT_TRUE(san);
    ASSERT_EQ(1, X509_add_ext(cert.get(), san.get(), -1));
    ASSERT_GT(X509_sign(cert.get(), key.get(), EVP_sha256()), 0);

    std::unique_ptr<BIO, decltype(&BIO_free)> pem(BIO_new(BIO_s_mem()), BIO_free);
    ASSERT_TRUE(pem);
    ASSERT_EQ(1, PEM_write_bio_X509(pem.get(), cert.get()));
    char* data = nullptr;
    const long size = BIO_get_mem_data(pem.get(), &data);
    ASSERT_GT(size, 0);
    ASSERT_EQ(0, cert_file->save_bin(data, static_cast<size_t>(size)));
}

// Returns false only if IPv6 or its loopback address is unavailable. Other
// errors are left to the server to report.
static bool HasIPv6Loopback() {
    butil::fd_guard fd(socket(AF_INET6, SOCK_STREAM, 0));
    if (fd < 0) {
        return errno != EAFNOSUPPORT;
    }
    struct sockaddr_in6 addr = {};
    addr.sin6_family = AF_INET6;
    addr.sin6_addr = in6addr_loopback;
    return bind(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0 ||
           errno != EADDRNOTAVAIL;
}

TEST_F(SSLTest, verify_ipv6_peer_name_with_load_balancer) {
    if (!brpc::SupportsPeerNameVerification()) {
        return;
    }
    if (!HasIPv6Loopback()) {
        GTEST_SKIP() << "IPv6 loopback is unavailable";
    }
    butil::TempFile cert_file;
    ASSERT_NO_FATAL_FAILURE(CreateIPv6Certificate(&cert_file));

    EchoServiceImpl echo_svc;
    brpc::Server server;
    brpc::ServerOptions server_options;
    server_options.mutable_ssl_options()->default_cert.certificate = cert_file.fname();
    server_options.mutable_ssl_options()->default_cert.private_key = "cert1.key";
    ASSERT_EQ(0, server.AddService(&echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start("[::1]:8613", &server_options));

    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_HTTP;
    options.succeed_without_server = false;
    options.mutable_ssl_options()->verify.verify_mode = brpc::VerifyMode::VERIFY_PEER;
    options.mutable_ssl_options()->verify.verify_depth = 1;
    options.mutable_ssl_options()->verify.ca_file_path = cert_file.fname();

    {
        brpc::Channel channel;
        ASSERT_EQ(0, channel.Init("https://[::1]:8613", "rr", &options));
        EXPECT_EQ("::1", channel.options().ssl_options().verify.expected_peer_name);
        EXPECT_TRUE(channel.options().ssl_options().sni_name.empty());

        test::EchoRequest req;
        test::EchoResponse res;
        req.set_message(EXP_REQUEST);
        brpc::Controller cntl;
        test::EchoService_Stub stub(&channel);
        stub.Echo(&cntl, &req, &res, nullptr);
        EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
        EXPECT_EQ(EXP_RESPONSE, res.message());
    }
    {
        // An explicit TLS identity and SNI must not be overwritten.
        options.mutable_ssl_options()->verify.expected_peer_name = "::2";
        options.mutable_ssl_options()->sni_name = "localhost";
        brpc::Channel channel;
        ASSERT_EQ(0, channel.Init("https://[::1]:8613", "rr", &options));
        EXPECT_EQ("::2", channel.options().ssl_options().verify.expected_peer_name);
        EXPECT_EQ("localhost", channel.options().ssl_options().sni_name);

        test::EchoRequest req;
        test::EchoResponse res;
        req.set_message(EXP_REQUEST);
        brpc::Controller cntl;
        test::EchoService_Stub stub(&channel);
        stub.Echo(&cntl, &req, &res, nullptr);
        EXPECT_TRUE(cntl.Failed());
    }

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}
#endif  // USE_MESALINK

TEST_F(SSLTest, h2_with_https_url) {
    const int port = 8613;
    brpc::Server server;
    brpc::ServerOptions server_options;
    server_options.mutable_ssl_options()->default_cert.certificate = "cert1.crt";
    server_options.mutable_ssl_options()->default_cert.private_key = "cert1.key";
    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(&echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(port, &server_options));

    // The URL alone enables TLS, with or without a load balancer.
    // EchoServiceImpl asserts that the request it gets uses TLS.
    brpc::ChannelOptions options;
    options.protocol = brpc::PROTOCOL_H2;
    const std::string url = "https://localhost:" + std::to_string(port);
    for (const char* lb_name : {"rr", ""}) {
        brpc::Channel channel;
        ASSERT_EQ(0, channel.Init(url.c_str(), lb_name, &options));
        SendMultipleRPC(&channel, 1);
    }
    EXPECT_EQ(2, echo_svc.count.load());

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

TEST_F(SSLTest, https_url_with_invalid_host) {
    for (brpc::ProtocolType protocol : {brpc::PROTOCOL_HTTP, brpc::PROTOCOL_H2}) {
        brpc::Channel channel;
        // succeed_without_server is on by default, so it's the URL that fails
        // the initialization rather than the lack of servers.
        brpc::ChannelOptions options;
        options.protocol = protocol;
        EXPECT_EQ(-1, channel.Init("https://[::1]: 8613", "rr", &options));
    }
}

TEST_F(SSLTest, expected_peer_name_requires_peer_verification) {
    brpc::ChannelSSLOptions options;
    options.verify.expected_peer_name = "localhost";
    EXPECT_EQ(nullptr, brpc::CreateClientSSLContext(options));

    options.verify.verify_depth = 1;
    options.verify.verify_mode = brpc::VerifyMode::VERIFY_NONE;
    EXPECT_EQ(nullptr, brpc::CreateClientSSLContext(options));
}

TEST_F(SSLTest, peer_name_verification_capability) {
#if defined(USE_MESALINK) || \
    (!defined(OPENSSL_IS_BORINGSSL) && OPENSSL_VERSION_NUMBER < 0x10002000L)
    EXPECT_FALSE(brpc::SupportsPeerNameVerification());
#else
    EXPECT_TRUE(brpc::SupportsPeerNameVerification());
#endif
}

void ProcessResponse(brpc::InputMessageBase* msg_base) {
    brpc::DestroyingPtr<brpc::policy::MostCommonMessage> msg(
        static_cast<brpc::policy::MostCommonMessage*>(msg_base));
    brpc::policy::RpcMeta meta;
    ASSERT_TRUE(brpc::ParsePbFromIOBuf(&meta, msg->meta));
    const brpc::policy::RpcResponseMeta &response_meta = meta.response();
    ASSERT_EQ(0, response_meta.error_code()) << response_meta.error_text();

    const brpc::CallId cid = { static_cast<uint64_t>(meta.correlation_id()) };
    brpc::Controller* cntl = nullptr;
    ASSERT_EQ(0, bthread_id_lock(cid, (void**)&cntl));
    ASSERT_NE(nullptr, cntl);
    ASSERT_TRUE(brpc::ParsePbFromIOBuf(cntl->response(), msg->payload));
    ASSERT_EQ(0, bthread_id_unlock_and_destroy(cid));
}

TEST_F(SSLTest, connect_on_create) {
    brpc::Protocol dummy_protocol = {
        brpc::policy::ParseRpcMessage, brpc::SerializeRequestDefault,
        brpc::policy::PackRpcRequest,nullptr, ProcessResponse,
        nullptr, nullptr, nullptr, brpc::CONNECTION_TYPE_ALL, "ssl_ut_baidu"
    };
    // Private protocols must not reuse builtin IDs (30 is fb_rpc); use the
    // last slot of the protocol table.
    ASSERT_EQ(0, RegisterProtocol((brpc::ProtocolType)127, dummy_protocol));

    brpc::InputMessageHandler dummy_handler ={
        dummy_protocol.parse, dummy_protocol.process_response,
        nullptr, nullptr, dummy_protocol.name
    };
    brpc::InputMessenger messenger;
    ASSERT_EQ(0, messenger.AddHandler(dummy_handler));

    const int port = 8613;
    brpc::Server server;
    brpc::ServerOptions server_options;
    server_options.force_ssl = true;

    brpc::CertInfo cert;
    cert.certificate = "cert1.crt";
    cert.private_key = "cert1.key";
    server_options.mutable_ssl_options()->default_cert = cert;

    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(
        &echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(port, &server_options));

    // Create client socket.
    brpc::SocketOptions socket_options;
    butil::EndPoint ep(butil::IP_ANY, port);
    socket_options.remote_side = ep;
    socket_options.connect_on_create = true;
    socket_options.on_edge_triggered_events = brpc::InputMessenger::OnNewMessages;
    socket_options.user = &messenger;
    brpc::ChannelSSLOptions ssl_options;
    SSL_CTX* raw_ctx = brpc::CreateClientSSLContext(ssl_options);
    ASSERT_NE(nullptr, raw_ctx);
    std::shared_ptr<brpc::SocketSSLContext> ssl_ctx
        = std::make_shared<brpc::SocketSSLContext>();
    ssl_ctx->raw_ctx = raw_ctx;
    socket_options.initial_ssl_ctx = ssl_ctx;

    brpc::SocketId socket_id;
    ASSERT_EQ(0, brpc::Socket::Create(socket_options, &socket_id));
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(0, brpc::Socket::Address(socket_id, &ptr));

    test::EchoRequest req;
    req.set_message(EXP_REQUEST);
    for (int i = 0; i < 100; ++i) {
        test::EchoResponse res;
        butil::IOBuf request_buf;
        butil::IOBuf request_body;
        brpc::Controller cntl;
        cntl._response = &res;
        const brpc::CallId correlation_id = cntl.call_id();
        brpc::SerializeRequestDefault(&request_body, &cntl, &req);
        brpc::policy::PackRpcRequest(&request_buf, nullptr, correlation_id.value,
                                     test::EchoService_Stub::descriptor()->method(0),
                                     &cntl, request_body, nullptr);
        ASSERT_EQ(0, ptr->Write(&request_buf));
        brpc::Join(correlation_id);
        ASSERT_EQ(EXP_RESPONSE, res.message());
    }

    ptr->SetFailed();
    ptr.reset();
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

void CheckCert(const char* cname, const char* cert) {
    const int port = 8613;
    brpc::Channel channel;
    brpc::ChannelOptions coptions;
    coptions.mutable_ssl_options()->sni_name = cname;
    ASSERT_EQ(0, channel.Init("127.0.0.1", port, &coptions));

    SendMultipleRPC(&channel, 1);
    // client has no access to the sending socket
    std::vector<brpc::SocketId> ids;
    brpc::SocketMapList(&ids);
    ASSERT_EQ(1u, ids.size());
    brpc::SocketUniquePtr sock;
    ASSERT_EQ(0, brpc::Socket::Address(ids[0], &sock));

    X509* x509 = sock->GetPeerCertificate();
    ASSERT_TRUE(x509 != nullptr);
    std::vector<std::string> cnames;
    brpc::ExtractHostnames(x509, &cnames);
    ASSERT_EQ(cert, cnames[0]) << x509;
    X509_free(x509);
}

std::string GetRawPemString(const char* fname) {
    butil::ScopedFILE fp(fname, "r");
    char buf[4096];
    int size = read(fileno(fp), buf, sizeof(buf));
    std::string raw;
    raw.append(buf, size);
    return raw;
}

#ifdef SSL_CTRL_SET_TLSEXT_HOSTNAME

TEST_F(SSLTest, ssl_sni) {
    const int port = 8613;
    brpc::Server server;
    brpc::ServerOptions options;
    {
        brpc::CertInfo cert;
        cert.certificate = "cert1.crt";
        cert.private_key = "cert1.key";
        cert.sni_filters.push_back("cert1.com");
        options.mutable_ssl_options()->default_cert = cert;
    }
    {
        brpc::CertInfo cert;
        cert.certificate = GetRawPemString("cert2.crt");
        cert.private_key = GetRawPemString("cert2.key");
        cert.sni_filters.push_back("*.cert2.com");
        options.mutable_ssl_options()->certs.push_back(cert);
    }
    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(
        &echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(port, &options));

    CheckCert("cert1.com", "cert1");
    CheckCert("www.cert2.com", "cert2");
    CheckCert("noexist", "cert1");    // default cert

    server.Stop(0);
    server.Join();
}

TEST_F(SSLTest, ssl_reload) {
    const int port = 8613;
    brpc::Server server;
    brpc::ServerOptions options;
    {
        brpc::CertInfo cert;
        cert.certificate = "cert1.crt";
        cert.private_key = "cert1.key";
        cert.sni_filters.push_back("cert1.com");
        options.mutable_ssl_options()->default_cert = cert;
    }
    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(
        &echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(port, &options));

    CheckCert("cert2.com", "cert1");    // default cert
    {
        brpc::CertInfo cert;
        cert.certificate = GetRawPemString("cert2.crt");
        cert.private_key = GetRawPemString("cert2.key");
        cert.sni_filters.push_back("cert2.com");
        ASSERT_EQ(0, server.AddCertificate(cert));
    }
    CheckCert("cert2.com", "cert2");

    {
        brpc::CertInfo cert;
        cert.certificate = GetRawPemString("cert2.crt");
        cert.private_key = GetRawPemString("cert2.key");
        ASSERT_EQ(0, server.RemoveCertificate(cert));
    }
    CheckCert("cert2.com", "cert1");    // default cert after remove cert2

    {
        brpc::CertInfo cert;
        cert.certificate = GetRawPemString("cert2.crt");
        cert.private_key = GetRawPemString("cert2.key");
        cert.sni_filters.push_back("cert2.com");
        std::vector<brpc::CertInfo> certs;
        certs.push_back(cert);
        ASSERT_EQ(0, server.ResetCertificates(certs));
    }
    CheckCert("cert2.com", "cert2");

    server.Stop(0);
    server.Join();
}

#endif  // SSL_CTRL_SET_TLSEXT_HOSTNAME

const int BUFSIZE[] = {64, 128, 256, 1024, 4096};
const int REP = 100000;

void* ssl_perf_client(void* arg) {
    SSL* ssl = (SSL*)arg;
    EXPECT_EQ(1, SSL_do_handshake(ssl));

    char buf[4096];
    butil::Timer tm;
    for (size_t i = 0; i < ARRAY_SIZE(BUFSIZE); ++i) {
        int size = BUFSIZE[i];
        tm.start();
        for (int j = 0; j < REP; ++j) {
            SSL_write(ssl, buf, size);
        }
        tm.stop();
        LOG(INFO) << "SSL_write(" << size << ") tp="
                  << size * REP / tm.u_elapsed() << "M/s"
                  << ", latency=" << tm.u_elapsed() / REP << "us";
    }
    return nullptr;
}

void* ssl_perf_server(void* arg) {
    SSL* ssl = (SSL*)arg;
    EXPECT_EQ(1, SSL_do_handshake(ssl));
    char buf[4096];
    for (size_t i = 0; i < ARRAY_SIZE(BUFSIZE); ++i) {
        int size = BUFSIZE[i];
        for (int j = 0; j < REP; ++j) {
            SSL_read(ssl, buf, size);
        }
    }
    return nullptr;
}

TEST_F(SSLTest, ssl_perf) {
    const butil::EndPoint ep(butil::IP_ANY, 5961);
    butil::fd_guard listenfd(butil::tcp_listen(ep));
    ASSERT_GT(listenfd, 0);
    int clifd = tcp_connect(ep, nullptr);
    ASSERT_GT(clifd, 0);
    int servfd = accept(listenfd, nullptr, nullptr);
    ASSERT_GT(servfd, 0);

    brpc::ChannelSSLOptions opt;
    SSL_CTX* cli_ctx = brpc::CreateClientSSLContext(opt);
    SSL_CTX* serv_ctx =
            brpc::CreateServerSSLContext("cert1.crt", "cert1.key",
                                         brpc::SSLOptions(), nullptr, nullptr);
    SSL* cli_ssl = brpc::CreateSSLSession(cli_ctx, 0, clifd, false);
#if defined(SSL_CTRL_SET_TLSEXT_HOSTNAME) || defined(USE_MESALINK)
    SSL_set_tlsext_host_name(cli_ssl, "localhost");
#endif
    SSL* serv_ssl = brpc::CreateSSLSession(serv_ctx, 0, servfd, true);
    pthread_t cpid;
    pthread_t spid;
    ASSERT_EQ(0, pthread_create(&cpid, nullptr, ssl_perf_client, cli_ssl));
    ASSERT_EQ(0, pthread_create(&spid, nullptr, ssl_perf_server , serv_ssl));
    ASSERT_EQ(0, pthread_join(cpid, nullptr));
    ASSERT_EQ(0, pthread_join(spid, nullptr));

    SSL_free(cli_ssl);
    SSL_free(serv_ssl);
    SSL_CTX_free(cli_ctx);
    SSL_CTX_free(serv_ctx);
    close(clifd);
    close(servfd);
}


#ifdef TLS1_3_VERSION

void* tls13_do_handshake(void* arg) {
    SSL* ssl = (SSL*)arg;
    EXPECT_EQ(1, SSL_do_handshake(ssl));
    return nullptr;
}

TEST_F(SSLTest, tls13_protocol_string) {
    // Same style as ssl_perf: direct SSL handshake, no SocketMap / socket internals.
    const butil::EndPoint ep(butil::IP_ANY, 8613);
    butil::fd_guard listenfd(butil::tcp_listen(ep));
    ASSERT_GT(listenfd, 0);
    int clifd = tcp_connect(ep, nullptr);
    ASSERT_GT(clifd, 0);
    int servfd = accept(listenfd, nullptr, nullptr);
    ASSERT_GT(servfd, 0);

    brpc::ChannelSSLOptions opt;
    opt.protocols = "TLSv1.3";
    SSL_CTX* cli_ctx = brpc::CreateClientSSLContext(opt);
    ASSERT_NE(nullptr, cli_ctx);
    SSL_CTX* serv_ctx =
            brpc::CreateServerSSLContext("cert1.crt", "cert1.key",
                                         brpc::SSLOptions(), nullptr, nullptr);
    ASSERT_NE(nullptr, serv_ctx);
    SSL* cli_ssl = brpc::CreateSSLSession(cli_ctx, 0, clifd, false);
#if defined(SSL_CTRL_SET_TLSEXT_HOSTNAME) || defined(USE_MESALINK)
    SSL_set_tlsext_host_name(cli_ssl, "localhost");
#endif
    SSL* serv_ssl = brpc::CreateSSLSession(serv_ctx, 0, servfd, true);
    ASSERT_NE(nullptr, cli_ssl);
    ASSERT_NE(nullptr, serv_ssl);
    pthread_t cpid;
    pthread_t spid;
    ASSERT_EQ(0, pthread_create(&cpid, nullptr, tls13_do_handshake, cli_ssl));
    ASSERT_EQ(0, pthread_create(&spid, nullptr, tls13_do_handshake, serv_ssl));
    ASSERT_EQ(0, pthread_join(cpid, nullptr));
    ASSERT_EQ(0, pthread_join(spid, nullptr));

    const char* version = SSL_get_version(cli_ssl);
    ASSERT_TRUE(version != nullptr);
    EXPECT_STREQ("TLSv1.3", version) << "negotiated protocol=" << version;

    SSL_free(cli_ssl);
    SSL_free(serv_ssl);
    SSL_CTX_free(cli_ctx);
    SSL_CTX_free(serv_ctx);
    close(clifd);
    close(servfd);
}

#else  // TLS1_3_VERSION

TEST_F(SSLTest, tls13_protocol_string) {
    brpc::ChannelSSLOptions opt;
    opt.protocols = "TLSv1.3";
    SSL_CTX* ctx = brpc::CreateClientSSLContext(opt);
    ASSERT_TRUE(ctx != nullptr);
    SSL_CTX_free(ctx);
}

#endif  // TLS1_3_VERSION
