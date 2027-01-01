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

#include <stdlib.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <fstream>
#include <sstream>
#include <gtest/gtest.h>
#include <gflags/gflags.h>
#include <google/protobuf/descriptor.h>
#include "gperftools_helper.h"
#include "butil/file_util.h"
#include "butil/files/scoped_temp_dir.h"
#include "butil/time.h"
#include "butil/macros.h"
#include "brpc/socket.h"
#include "brpc/server.h"
#include "brpc/channel.h"
#include "brpc/controller.h"
#include "brpc/span.h"
#include "brpc/reloadable_flags.h"
#include "brpc/builtin/version_service.h"
#include "brpc/builtin/health_service.h"
#include "brpc/builtin/list_service.h"
#include "brpc/builtin/status_service.h"
#include "brpc/builtin/threads_service.h"
#include "brpc/builtin/vlog_service.h"
#include "brpc/builtin/index_service.h"        // IndexService
#include "brpc/builtin/connections_service.h"  // ConnectionsService
#include "brpc/builtin/flags_service.h"        // FlagsService
#include "brpc/builtin/vars_service.h"         // VarsService
#include "brpc/builtin/rpcz_service.h"         // RpczService
#include "brpc/builtin/dir_service.h"          // DirService
#include "brpc/builtin/pprof_service.h"        // PProfService
#include "brpc/builtin/hotspots_service.h"     // HotspotsService
#include "brpc/builtin/bthreads_service.h"     // BthreadsService
#include "brpc/builtin/ids_service.h"          // IdsService
#include "brpc/builtin/sockets_service.h"      // SocketsService
#include "brpc/builtin/memory_service.h"
#include "brpc/builtin/common.h"
#include "brpc/builtin/bad_method_service.h"
#include "echo.pb.h"
#include "brpc/grpc_health_check.pb.h"
#include "json2pb/pb_to_json.h"

DEFINE_bool(foo, false, "Flags for UT");
BRPC_VALIDATE_GFLAG(foo, brpc::PassValidate);

// A reloadable string gflag so that FlagsService is able to modify its
// value via ?setvalue=. String flags must register the validator manually,
// see comments in butil/reloadable_flags.h.
DEFINE_string(reloadable_string_flag_for_ut, "", "Flags for UT");
static bool PassValidateStringFlag(const char*, const std::string&) {
    return true;
}
const bool ALLOW_UNUSED dummy_validate_reloadable_string_flag_for_ut =
    GFLAGS_NAMESPACE::RegisterFlagValidator(
        &FLAGS_reloadable_string_flag_for_ut, PassValidateStringFlag);

#if !BRPC_WITH_GLOG
namespace logging {
DECLARE_bool(crash_on_fatal_log);
}
#endif

namespace brpc {
DECLARE_bool(enable_rpcz);
DECLARE_bool(show_hostname_instead_of_ip);
DECLARE_bool(rpcz_hex_log_id);
DECLARE_int32(idle_timeout_second);
} // namespace rpc

#ifdef BRPC_BTHREAD_TRACER
namespace bthread {
DECLARE_int32(signal_number_for_trace);
}
#endif

int main(int argc, char* argv[]) {
    brpc::FLAGS_idle_timeout_second = 0;
    testing::InitGoogleTest(&argc, argv);
#ifdef BRPC_BTHREAD_TRACER
    // test using signal number other than SIGURG
    bthread::FLAGS_signal_number_for_trace = SIGUSR2;
#endif
    return RUN_ALL_TESTS();
}

class EchoServiceImpl : public test::EchoService {
public:
    EchoServiceImpl() {}
    virtual ~EchoServiceImpl() {}
    virtual void Echo(google::protobuf::RpcController* cntl_base,
                      const test::EchoRequest* req,
                      test::EchoResponse* res,
                      google::protobuf::Closure* done) {
        brpc::Controller* cntl =
                static_cast<brpc::Controller*>(cntl_base);
        brpc::ClosureGuard done_guard(done);
        TRACEPRINTF("MyAnnotation: %ld", cntl->log_id());
        if (req->sleep_us() > 0) {
            bthread_usleep(req->sleep_us());
        }
        char buf[32];
        snprintf(buf, sizeof(buf), "%" PRIu64, cntl->trace_id());
        res->set_message(buf);
    }
};

class ClosureChecker : public google::protobuf::Closure {
public:
    ClosureChecker() : _count(1) {}
    ~ClosureChecker() { EXPECT_EQ(0, _count); }
    
    void Run() {
        --_count;
    }
    
private:
    int _count;
};

void MyVLogSite() {
    VLOG(3) << "This is a VLOG!";
}

void CheckContent(const brpc::Controller& cntl, const char* name) {
    const std::string& content = cntl.response_attachment().to_string();
    std::size_t pos = content.find(name);
    ASSERT_TRUE(pos != std::string::npos) << "name=" << name << " content=" << content;
}

void CheckErrorText(const brpc::Controller& cntl, const char* error) {
    std::size_t pos = cntl.ErrorText().find(error);
    ASSERT_TRUE(pos != std::string::npos) << "error=" << error;
}

void CheckFieldInContent(const brpc::Controller& cntl,
                         const char* name, int32_t expect) {
    const std::string& content = cntl.response_attachment().to_string();
    std::size_t pos = content.find(name);
    ASSERT_TRUE(pos != std::string::npos);

    int32_t val = 0;
    ASSERT_EQ(1, sscanf(content.c_str() + pos + strlen(name), "%d", &val));
    ASSERT_EQ(expect, val) << "name=" << name;
}

void CheckAnnotation(const brpc::Controller& cntl, int64_t expect) {
    const std::string& content = cntl.response_attachment().to_string();
    std::string expect_str;
    butil::string_printf(&expect_str, "MyAnnotation: %" PRId64, expect);
    std::size_t pos = content.find(expect_str);
    ASSERT_TRUE(pos != std::string::npos) << expect;
}

void CheckTraceId(const brpc::Controller& cntl,
                  const std::string& expect_id_str) {
    const std::string& content = cntl.response_attachment().to_string();
    std::string expect_str = std::string(brpc::TRACE_ID_STR) + "=" + expect_id_str;
    std::size_t pos = content.find(expect_str);
    ASSERT_TRUE(pos != std::string::npos) << expect_str;
}

std::string LocalDate(int64_t now_us) {
    const time_t now_s = now_us / 1000000L;
    struct tm now_tm;
    memset(&now_tm, 0, sizeof(now_tm));
    localtime_r(&now_s, &now_tm);
    char buf[16];
    strftime(buf, sizeof(buf), "%Y/%m/%d", &now_tm);
    return std::string(buf);
}

void CheckCreatedTimeNearNow(const brpc::Controller& cntl,
                             const std::string& begin_date,
                             const std::string& end_date) {
    const std::string& content = cntl.response_attachment().to_string();
    const std::size_t header = content.find("CreatedTime");
    ASSERT_NE(std::string::npos, header) << content;
    const std::size_t header_end = content.find('\n', header);
    ASSERT_NE(std::string::npos, header_end) << content;
    const std::size_t col_end = content.find('|', header_end);
    ASSERT_NE(std::string::npos, col_end) << content;
    const std::string created =
        content.substr(header_end + 1, col_end - header_end - 1);

    ASSERT_TRUE(created.compare(0, begin_date.size(), begin_date) == 0 ||
                created.compare(0, end_date.size(), end_date) == 0)
        << "CreatedTime=" << created;
}

class BuiltinServiceTest : public ::testing::Test{
protected:
    BuiltinServiceTest(){};
    virtual ~BuiltinServiceTest(){};
    virtual void SetUp() { EXPECT_EQ(0, _server.AddBuiltinServices()); }
    virtual void TearDown() { StopAndJoin(); }

    void StopAndJoin() {
        _server.Stop(0);
        _server.Join();
        _server.ClearServices();
    }

    void SetUpController(brpc::Controller* cntl, bool use_html) const {
        cntl->_server = &_server;
        if (use_html) {
            cntl->http_request().SetHeader(
                brpc::USER_AGENT_STR, "just keep user agent non-empty");
        }
    }

    void TestIndex(bool use_html) {
        std::string expect_type = (use_html ? "text/html" : "text/plain");
        brpc::IndexService service;
        brpc::IndexRequest req;
        brpc::IndexResponse res;
        brpc::Controller cntl;
        ClosureChecker done;
        SetUpController(&cntl, use_html);
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        EXPECT_EQ(expect_type, cntl.http_response().content_type());
    }

    void TestStatus(bool use_html) {
        std::string expect_type = (use_html ? "text/html" : "text/plain");
        brpc::StatusService service;
        brpc::StatusRequest req;
        brpc::StatusResponse res;
        brpc::Controller cntl;
        ClosureChecker done;
        SetUpController(&cntl, use_html);
        EchoServiceImpl echo_svc;
        ASSERT_EQ(0, _server.AddService(
            &echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        EXPECT_EQ(expect_type, cntl.http_response().content_type());
        ASSERT_EQ(0, _server.RemoveService(&echo_svc));
    }
    
    void TestVLog(bool use_html) {
#if !BRPC_WITH_GLOG
        std::string expect_type = (use_html ? "text/html" : "text/plain");
        brpc::VLogService service;
        brpc::VLogRequest req;
        brpc::VLogResponse res;
        brpc::Controller cntl;
        ClosureChecker done;
        SetUpController(&cntl, use_html);
        MyVLogSite();
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        EXPECT_EQ(expect_type, cntl.http_response().content_type());
        CheckContent(cntl, "brpc_builtin_service_unittest");
#endif
    }
    
    void TestConnections(bool use_html) {
        std::string expect_type = (use_html ? "text/html" : "text/plain");
        brpc::ConnectionsService service;
        brpc::ConnectionsRequest req;
        brpc::ConnectionsResponse res;
        brpc::Controller cntl;
        ClosureChecker done;
        SetUpController(&cntl, use_html);
        const std::string begin_date = LocalDate(butil::gettimeofday_us());
        ASSERT_EQ(0, _server.Start("127.0.0.1:0", nullptr));
        const butil::EndPoint ep = _server.listen_address();
        int self_port = -1;
        const int cfd = tcp_connect(ep, &self_port);
        ASSERT_GT(cfd, 0);
        char buf[64];
        snprintf(buf, sizeof(buf), "127.0.0.1:%d", self_port);
        usleep(100000);
        
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        EXPECT_EQ(expect_type, cntl.http_response().content_type());
        if (brpc::FLAGS_show_hostname_instead_of_ip) {
            // Match NameOfPoint's resolver buffer, including port truncation.
            char hostname[128];
            butil::EndPoint peer;
            ASSERT_EQ(0, str2endpoint(buf, &peer));
            if (butil::endpoint2hostname(peer, hostname, sizeof(hostname)) == 0) {
                const std::string expected = use_html
                    ? brpc::WebEscape(hostname) : std::string(hostname);
                CheckContent(cntl, expected.c_str());
            } else {
                CheckContent(cntl, buf);
            }
        } else {
            CheckContent(cntl, buf);
        }
        CheckFieldInContent(cntl, "channel_connection_count: ", 0);
        if (!use_html) {
            CheckCreatedTimeNearNow(cntl, begin_date, LocalDate(butil::gettimeofday_us()));
        }

        close(cfd);
        StopAndJoin();
    }
    
    void TestBadMethod(bool use_html) {
        std::string expect_type = (use_html ? "text/html" : "text/plain");
        brpc::BadMethodService service;
        brpc::BadMethodResponse res;
        {
            ClosureChecker done;
            brpc::Controller cntl;
            SetUpController(&cntl, use_html);
            brpc::BadMethodRequest req;
            req.set_service_name(
                brpc::PProfService::descriptor()->full_name());
            service.no_method(&cntl, &req, &res, &done);
            EXPECT_EQ(brpc::ENOMETHOD, cntl.ErrorCode());
            EXPECT_EQ(expect_type, cntl.http_response().content_type());
            CheckErrorText(cntl, "growth");
        }
    }

    void TestFlags(bool use_html) {
        std::string expect_type = (use_html ? "text/html" : "text/plain");
        brpc::FlagsService service;
        brpc::FlagsRequest req;
        brpc::FlagsResponse res;
        {
            ClosureChecker done;
            brpc::Controller cntl;
            SetUpController(&cntl, use_html);
            service.default_method(&cntl, &req, &res, &done);
            EXPECT_FALSE(cntl.Failed());
            EXPECT_EQ(expect_type, cntl.http_response().content_type());
            CheckContent(cntl, "bthread_concurrency");
        }
        {
            ClosureChecker done;
            brpc::Controller cntl;
            SetUpController(&cntl, use_html);
            cntl.http_request()._unresolved_path = "foo";
            service.default_method(&cntl, &req, &res, &done);
            EXPECT_FALSE(cntl.Failed());
            EXPECT_EQ(expect_type, cntl.http_response().content_type());
            CheckContent(cntl, "false");
        }
        {
            ClosureChecker done;
            brpc::Controller cntl;
            SetUpController(&cntl, use_html);
            cntl.http_request()._unresolved_path = "foo";
            cntl.http_request().uri()
                    .SetQuery(brpc::SETVALUE_STR, "true");
            service.default_method(&cntl, &req, &res, &done);
            EXPECT_FALSE(cntl.Failed());
            EXPECT_EQ(expect_type, cntl.http_response().content_type());
        }
        {
            ClosureChecker done;
            brpc::Controller cntl;
            SetUpController(&cntl, use_html);
            cntl.http_request()._unresolved_path = "foo";
            service.default_method(&cntl, &req, &res, &done);
            EXPECT_FALSE(cntl.Failed());
            EXPECT_EQ(expect_type, cntl.http_response().content_type());
            CheckContent(cntl, "true");
        }
    }

    void TestRpcz(bool enable, bool hex, bool use_html) {
        std::string expect_type = (use_html ? "text/html" : "text/plain");
        brpc::RpczService service;
        brpc::RpczRequest req;
        brpc::RpczResponse res;
        if (!enable) {
            {
                ClosureChecker done;
                brpc::Controller cntl;
                SetUpController(&cntl, use_html);
                service.disable(&cntl, &req, &res, &done);
                EXPECT_FALSE(cntl.Failed());
                EXPECT_FALSE(brpc::FLAGS_enable_rpcz);
            }
            {
                ClosureChecker done;
                brpc::Controller cntl;
                SetUpController(&cntl, use_html);
                service.default_method(&cntl, &req, &res, &done);
                EXPECT_FALSE(cntl.Failed());
                EXPECT_EQ(expect_type,
                          cntl.http_response().content_type());
                if (!use_html) {
                    CheckContent(cntl, "rpcz is not enabled");
                }
            }
            {
                ClosureChecker done;
                brpc::Controller cntl;
                SetUpController(&cntl, use_html);
                service.stats(&cntl, &req, &res, &done);
                EXPECT_FALSE(cntl.Failed());
                if (!use_html) {
                    CheckContent(cntl, "rpcz is not enabled");
                }
            }
            return;
        }

        {
            ClosureChecker done;
            brpc::Controller cntl;
            SetUpController(&cntl, use_html);
            service.enable(&cntl, &req, &res, &done);
            EXPECT_FALSE(cntl.Failed());
            EXPECT_EQ(expect_type, cntl.http_response().content_type());
            EXPECT_TRUE(brpc::FLAGS_enable_rpcz);
        }

        if (hex) {
            ClosureChecker done;
            brpc::Controller cntl;
            SetUpController(&cntl, use_html);
            service.hex_log_id(&cntl, &req, &res, &done);
            EXPECT_FALSE(cntl.Failed());
            EXPECT_TRUE(brpc::FLAGS_rpcz_hex_log_id);
        } else {
            ClosureChecker done;
            brpc::Controller cntl;
            SetUpController(&cntl, use_html);
            service.dec_log_id(&cntl, &req, &res, &done);
            EXPECT_FALSE(cntl.Failed());
            EXPECT_FALSE(brpc::FLAGS_rpcz_hex_log_id);
        }
        
        ASSERT_EQ(0, _server.AddService(new EchoServiceImpl(),
                                        brpc::SERVER_OWNS_SERVICE));
        butil::EndPoint ep;
        ASSERT_EQ(0, str2endpoint("127.0.0.1:9748", &ep));
        ASSERT_EQ(0, _server.Start(ep, nullptr));
        brpc::Channel channel;
        ASSERT_EQ(0, channel.Init(ep, nullptr));
        test::EchoService_Stub stub(&channel);
        int64_t log_id = 1234567890;
        char querystr_buf[128];
        // Since LevelDB is unstable on jerkins, disable all the assertions here
        {
            // Find by trace_id
            test::EchoRequest echo_req;
            test::EchoResponse echo_res;
            brpc::Controller echo_cntl;
            echo_req.set_message("hello");
            echo_cntl.set_log_id(++log_id);
            stub.Echo(&echo_cntl, &echo_req, &echo_res, nullptr);
            EXPECT_FALSE(echo_cntl.Failed());

            // Wait for level db to commit span information
            usleep(500000);
            ClosureChecker done;
            brpc::Controller cntl;
            SetUpController(&cntl, use_html);
            cntl.http_request().uri()
                    .SetQuery(brpc::TRACE_ID_STR, echo_res.message());
            service.default_method(&cntl, &req, &res, &done);
            EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
            EXPECT_EQ(expect_type, cntl.http_response().content_type());
            // CheckAnnotation(cntl, log_id);
        }

        {
            // Find by latency
            test::EchoRequest echo_req;
            test::EchoResponse echo_res;
            brpc::Controller echo_cntl;
            echo_req.set_message("hello");
            echo_req.set_sleep_us(150000);
            echo_cntl.set_log_id(++log_id);
            stub.Echo(&echo_cntl, &echo_req, &echo_res, nullptr);
            EXPECT_FALSE(echo_cntl.Failed());

            // Wait for level db to commit span information
            usleep(500000);
            ClosureChecker done;
            brpc::Controller cntl;
            SetUpController(&cntl, use_html);
            cntl.http_request().uri()
                    .SetQuery(brpc::MIN_LATENCY_STR, "100000");
            service.default_method(&cntl, &req, &res, &done);
            EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
            EXPECT_EQ(expect_type, cntl.http_response().content_type());
            // CheckTraceId(cntl, echo_res.message());
        }

        {
            // Find by request size
            test::EchoRequest echo_req;
            test::EchoResponse echo_res;
            brpc::Controller echo_cntl;
            std::string request_str(1500, 'a');
            echo_req.set_message(request_str);
            echo_cntl.set_log_id(++log_id);
            stub.Echo(&echo_cntl, &echo_req, &echo_res, nullptr);
            EXPECT_FALSE(echo_cntl.Failed());

            // Wait for level db to commit span information
            usleep(500000);
            ClosureChecker done;
            brpc::Controller cntl;
            SetUpController(&cntl, use_html);
            cntl.http_request().uri()
                    .SetQuery(brpc::MIN_REQUEST_SIZE_STR, "1024");
            service.default_method(&cntl, &req, &res, &done);
            EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
            EXPECT_EQ(expect_type, cntl.http_response().content_type());
            // CheckTraceId(cntl, echo_res.message());
        }

        {
            // Find by log id
            test::EchoRequest echo_req;
            test::EchoResponse echo_res;
            brpc::Controller echo_cntl;
            echo_req.set_message("hello");
            echo_cntl.set_log_id(++log_id);
            stub.Echo(&echo_cntl, &echo_req, &echo_res, nullptr);
            EXPECT_FALSE(echo_cntl.Failed());

            // Wait for level db to commit span information
            usleep(500000);
            ClosureChecker done;
            brpc::Controller cntl;
            SetUpController(&cntl, use_html);
            snprintf(querystr_buf, sizeof(querystr_buf), "%" PRId64, log_id);
            cntl.http_request().uri()
                    .SetQuery(brpc::LOG_ID_STR, querystr_buf);
            service.default_method(&cntl, &req, &res, &done);
            EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
            EXPECT_EQ(expect_type, cntl.http_response().content_type());
            // CheckTraceId(cntl, echo_res.message());
        }

        {
            ClosureChecker done;
            brpc::Controller cntl;
            SetUpController(&cntl, use_html);
            service.stats(&cntl, &req, &res, &done);
            EXPECT_FALSE(cntl.Failed());
            // CheckContent(cntl, "rpcz.id_db");
            // CheckContent(cntl, "rpcz.time_db");
        }
        
        StopAndJoin();
    }
    
private:
    brpc::Server _server;
};

TEST_F(BuiltinServiceTest, index) {
    TestIndex(false);
    TestIndex(true);
}

TEST_F(BuiltinServiceTest, version) {
    const std::string VERSION = "test_version";
    brpc::VersionService service(&_server);
    brpc::VersionRequest req;
    brpc::VersionResponse res;
    brpc::Controller cntl;
    ClosureChecker done;
    _server.set_version(VERSION);
    service.default_method(&cntl, &req, &res, &done);
    EXPECT_FALSE(cntl.Failed());
    EXPECT_EQ(VERSION, cntl.response_attachment().to_string());
}

TEST_F(BuiltinServiceTest, health) {
    const std::string HEALTH_STR = "OK";
    brpc::HealthService service;
    brpc::HealthRequest req;
    brpc::HealthResponse res;
    brpc::Controller cntl;
    SetUpController(&cntl, false);
    ClosureChecker done;
    service.default_method(&cntl, &req, &res, &done);
    EXPECT_FALSE(cntl.Failed());
    EXPECT_EQ(HEALTH_STR, cntl.response_attachment().to_string());
}

class MyHealthReporter : public brpc::HealthReporter {
public:
    void GenerateReport(brpc::Controller* cntl,
                        google::protobuf::Closure* done) {
        cntl->response_attachment().append("i'm ok");
        done->Run();
    }
};

TEST_F(BuiltinServiceTest, customized_health) {
    brpc::ServerOptions opt;
    MyHealthReporter hr;
    opt.health_reporter = &hr;
    ASSERT_EQ(0, _server.Start(0, &opt));
    brpc::HealthRequest req;
    brpc::HealthResponse res;
    brpc::ChannelOptions copt;
    copt.protocol = brpc::PROTOCOL_HTTP;
    brpc::Channel chan;
    ASSERT_EQ(0, chan.Init(_server.listen_address(), &copt));
    brpc::Controller cntl;
    cntl.http_request().uri() = "/health";
    chan.CallMethod(nullptr, &cntl, &req, &res, nullptr);
    EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
    EXPECT_EQ("i'm ok", cntl.response_attachment());
}

class MyGrpcHealthReporter : public brpc::HealthReporter {
public:
    void GenerateReport(brpc::Controller* cntl,
                        google::protobuf::Closure* done) {
        grpc::health::v1::HealthCheckResponse response;
        response.set_status(grpc::health::v1::HealthCheckResponse_ServingStatus_UNKNOWN);

        if (cntl->response()) {
            cntl->response()->CopyFrom(response);
        } else {
            std::string json;
            json2pb::ProtoMessageToJson(response, &json);
            cntl->http_response().set_content_type("application/json");
            cntl->response_attachment().append(json);
        }
        done->Run();
    }
};

TEST_F(BuiltinServiceTest, normal_grpc_health) {
    brpc::ServerOptions opt;
    ASSERT_EQ(0, _server.Start(0, &opt));

    grpc::health::v1::HealthCheckResponse response;
    grpc::health::v1::HealthCheckRequest request;
    request.set_service("grpc_req_from_brpc");
    brpc::Controller cntl;
    brpc::ChannelOptions copt;
    copt.protocol = "h2:grpc";
    brpc::Channel chan;
    ASSERT_EQ(0, chan.Init(_server.listen_address(), &copt));
    grpc::health::v1::Health_Stub stub(&chan);
    stub.Check(&cntl, &request, &response, nullptr);
    EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
    EXPECT_EQ(response.status(), grpc::health::v1::HealthCheckResponse_ServingStatus_SERVING);

    response.Clear();
    brpc::Controller cntl1;
    cntl1.http_request().uri() = "/grpc.health.v1.Health/Check";
    chan.CallMethod(nullptr, &cntl1, &request, &response, nullptr);
    EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
    EXPECT_EQ(response.status(), grpc::health::v1::HealthCheckResponse_ServingStatus_SERVING);
}

TEST_F(BuiltinServiceTest, customized_grpc_health) {
    brpc::ServerOptions opt;
    MyGrpcHealthReporter hr;
    opt.health_reporter = &hr;
    ASSERT_EQ(0, _server.Start(0, &opt));

    grpc::health::v1::HealthCheckResponse response;
    grpc::health::v1::HealthCheckRequest request;
    request.set_service("grpc_req_from_brpc");
    brpc::Controller cntl;

    brpc::ChannelOptions copt;
    copt.protocol = "h2:grpc";
    brpc::Channel chan;
    ASSERT_EQ(0, chan.Init(_server.listen_address(), &copt));

    grpc::health::v1::Health_Stub stub(&chan);
    stub.Check(&cntl, &request, &response, nullptr);

    EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
    EXPECT_EQ(response.status(), grpc::health::v1::HealthCheckResponse_ServingStatus_UNKNOWN);
}

TEST_F(BuiltinServiceTest, status) {
    TestStatus(false);
    TestStatus(true);
}

TEST_F(BuiltinServiceTest, list) {
    brpc::ListService service(&_server);
    brpc::ListRequest req;
    brpc::ListResponse res;
    brpc::Controller cntl;
    ClosureChecker done;
    ASSERT_EQ(0, _server.AddService(new EchoServiceImpl(),
                                    brpc::SERVER_OWNS_SERVICE));
    service.default_method(&cntl, &req, &res, &done);
    EXPECT_FALSE(cntl.Failed());
    ASSERT_EQ(1, res.service_size());
    EXPECT_EQ(test::EchoService::descriptor()->name(), res.service(0).name());
}

void* sleep_thread(void*) {
    sleep(1);
    return nullptr;
}

TEST_F(BuiltinServiceTest, threads) {
    brpc::ThreadsService service;
    brpc::ThreadsRequest req;
    brpc::ThreadsResponse res;
    brpc::Controller cntl;
    ClosureChecker done;
    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, nullptr, sleep_thread, nullptr));
    service.default_method(&cntl, &req, &res, &done);
    EXPECT_FALSE(cntl.Failed());
    // Doesn't work under gcc 4.8.2
    // CheckContent(cntl, "sleep_thread");
    pthread_join(tid, nullptr);
}

TEST_F(BuiltinServiceTest, vlog) {
    TestVLog(false);
    TestVLog(true);
}

TEST_F(BuiltinServiceTest, connections) {
    TestConnections(false);
    TestConnections(true);
}

TEST_F(BuiltinServiceTest, connections_with_hostnames) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_show_hostname_instead_of_ip = true;
    TestConnections(false);
    TestConnections(true);
}

TEST_F(BuiltinServiceTest, flags) {
    TestFlags(false);
    TestFlags(true);
}

TEST_F(BuiltinServiceTest, flags_escaping) {
    // Save all flags and restore them on any exit of this test, since the
    // /flags service below modifies `reloadable_string_flag_for_ut'.
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FlagsService service;
    const std::string payload = "<svg onload=alert(1)>&\"'";
    const std::string escaped = brpc::WebEscape(payload);

    // Reflected: the ?setvalue= value is echoed into the html page.
    {
        ClosureChecker done;
        brpc::Controller cntl;
        brpc::FlagsRequest req;
        brpc::FlagsResponse res;
        SetUpController(&cntl, true);
        cntl.http_request()._unresolved_path = "reloadable_string_flag_for_ut";
        cntl.http_request().uri().SetQuery(brpc::SETVALUE_STR, payload);
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        const std::string& body = cntl.response_attachment().to_string();
        EXPECT_EQ(std::string::npos, body.find(payload))
            << "unescaped payload in html: " << body;
        CheckContent(cntl, escaped.c_str());
    }
    // Stored: ?setvalue&withform renders the flag value stored above.
    {
        ClosureChecker done;
        brpc::Controller cntl;
        brpc::FlagsRequest req;
        brpc::FlagsResponse res;
        SetUpController(&cntl, true);
        cntl.http_request()._unresolved_path = "reloadable_string_flag_for_ut";
        cntl.http_request().uri().SetQuery(brpc::SETVALUE_STR, "");
        cntl.http_request().uri().SetQuery("withform", "");
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        const std::string& body = cntl.response_attachment().to_string();
        EXPECT_EQ(std::string::npos, body.find(payload))
            << "unescaped payload in html: " << body;
        CheckContent(cntl, escaped.c_str());
    }
    // Plain text output is not html-escaped.
    {
        ClosureChecker done;
        brpc::Controller cntl;
        brpc::FlagsRequest req;
        brpc::FlagsResponse res;
        SetUpController(&cntl, false);
        cntl.http_request()._unresolved_path = "reloadable_string_flag_for_ut";
        cntl.http_request().uri().SetQuery(brpc::SETVALUE_STR, payload);
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        CheckContent(cntl, payload.c_str());
    }
}

TEST_F(BuiltinServiceTest, hotspots_query_escaping) {
    // `view' and `base' are written into the inline script of the page and
    // are forwarded to /hotspots/*_non_responsive, which rejects them with
    // ValidProfilePath.
    const std::string payload =
        "\" + alert(1) + \"</script><script>alert(2)</script>";
    brpc::HotspotsService service;
    {
        ClosureChecker done;
        brpc::Controller cntl;
        brpc::HotspotsRequest req;
        brpc::HotspotsResponse res;
        SetUpController(&cntl, true);
        cntl.http_request().uri().SetQuery("view", payload);
        service.cpu(&cntl, &req, &res, &done);
        EXPECT_TRUE(cntl.Failed());
        EXPECT_EQ(EINVAL, cntl.ErrorCode());
        const std::string body = cntl.response_attachment().to_string();
        EXPECT_EQ(std::string::npos, body.find(payload))
            << "unescaped payload in html: " << body;
    }
    {
        ClosureChecker done;
        brpc::Controller cntl;
        brpc::HotspotsRequest req;
        brpc::HotspotsResponse res;
        SetUpController(&cntl, true);
        // A well-formed `view' so that `base' is reached.
        cntl.http_request().uri().SetQuery(
            "view", brpc::FLAGS_rpc_profiling_dir + "/0/20240101.000000.cpu");
        cntl.http_request().uri().SetQuery("base", payload);
        service.cpu(&cntl, &req, &res, &done);
        EXPECT_TRUE(cntl.Failed());
        EXPECT_EQ(EINVAL, cntl.ErrorCode());
        const std::string body = cntl.response_attachment().to_string();
        EXPECT_EQ(std::string::npos, body.find(payload))
            << "unescaped payload in html: " << body;
    }
}

#if defined(OS_LINUX)
TEST_F(BuiltinServiceTest, hotspots_flamegraph_initialization) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    butil::ScopedTempDir temp_dir;
    ASSERT_TRUE(temp_dir.CreateUniqueTempDir());
    brpc::FLAGS_rpc_profiling_dir = temp_dir.path().value();

    ClosureChecker done;
    brpc::Controller cntl;
    brpc::HotspotsRequest req;
    brpc::HotspotsResponse res;
    brpc::HotspotsService service;
    SetUpController(&cntl, true);
    cntl.http_request().uri().SetQuery("display_type", "flame");

    // Rendering the page only checks that the tool path is set.
    const bool has_path = getenv("FLAMEGRAPH_PL_PATH") != nullptr;
    ASSERT_EQ(0, setenv("FLAMEGRAPH_PL_PATH", "flamegraph.pl", 0));
    service.contention(&cntl, &req, &res, &done);
    if (!has_path) {
        EXPECT_EQ(0, unsetenv("FLAMEGRAPH_PL_PATH"));
    }
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    const std::string body = cntl.response_attachment().to_string();
    EXPECT_NE(std::string::npos, body.find("&display_type=flame"));
    EXPECT_NE(std::string::npos, body.find("result.innerHTML"));
    EXPECT_NE(std::string::npos, body.find("removeAttribute('onload')"));
    EXPECT_NE(std::string::npos, body.find("querySelectorAll('script')"));
    const size_t create = body.find("document.createElement('script')");
    ASSERT_NE(std::string::npos, create);
    const size_t copy = body.find(
        "script.textContent = node.textContent", create);
    ASSERT_NE(std::string::npos, copy);
    const size_t replace = body.find("replaceWith(script)", copy);
    ASSERT_NE(std::string::npos, replace);
    const size_t guard = body.find("typeof window.init === 'function'", replace);
    ASSERT_NE(std::string::npos, guard);
    EXPECT_NE(std::string::npos, body.find("window.init({target: svg})", guard));
}
#endif

TEST_F(BuiltinServiceTest, hotspots_profile_filename_escaping) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    butil::ScopedTempDir temp_dir;
    ASSERT_TRUE(temp_dir.CreateUniqueTempDir());
    brpc::FLAGS_rpc_profiling_dir = temp_dir.path().value();
    const butil::FilePath profile_dir = temp_dir.path().Append(
        brpc::GetProgramChecksum());
    ASSERT_TRUE(butil::CreateDirectory(profile_dir));

    const std::string filename = "profile'><img src=x onerror=alert(1)>.cpu";
    const butil::FilePath profile_path = profile_dir.Append(filename);
    ASSERT_EQ(0, butil::WriteFile(profile_path, "", 0));

    ClosureChecker done;
    brpc::Controller cntl;
    brpc::HotspotsRequest req;
    brpc::HotspotsResponse res;
    brpc::HotspotsService service;
    SetUpController(&cntl, true);
    service.cpu(&cntl, &req, &res, &done);

    const std::string& body = cntl.response_attachment().to_string();
    EXPECT_EQ(std::string::npos, body.find(filename))
        << "unescaped profile filename in html: " << body;
    EXPECT_NE(std::string::npos, body.find(brpc::WebEscape(filename)));

}

TEST_F(BuiltinServiceTest, hotspots_rejects_dot_and_dir_paths) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
#if !BRPC_WITH_GLOG
    logging::FLAGS_crash_on_fatal_log = true;
#endif
    butil::ScopedTempDir temp_dir;
    ASSERT_TRUE(temp_dir.CreateUniqueTempDir());
    brpc::FLAGS_rpc_profiling_dir = temp_dir.path().value();
    const butil::FilePath profile_dir = temp_dir.path().Append(
        brpc::GetProgramChecksum());
    ASSERT_TRUE(butil::CreateDirectory(profile_dir));
    const butil::FilePath view_path = profile_dir.Append("selected.cpu");
    ASSERT_EQ(0, butil::WriteFile(view_path, "", 0));

    // Padded directory ending in "/." longer than 255 bytes must be rejected
    // without truncating MakeCacheName or tripping CHECK(DeleteFile).
    std::string padded_dir = temp_dir.path().value();
    while (padded_dir.size() < 257) {
        padded_dir += "/.";
    }
    const std::string dot_file = temp_dir.path().value() + "/./" +
        brpc::GetProgramChecksum() + "/selected.cpu";
    // A symlink inside the profiling directory must not escape it.
    butil::ScopedTempDir outside_dir;
    ASSERT_TRUE(outside_dir.CreateUniqueTempDir());
    const butil::FilePath outside_file = outside_dir.path().Append("outside.cpu");
    ASSERT_EQ(0, butil::WriteFile(outside_file, "", 0));
    const butil::FilePath escape_link = profile_dir.Append("escape");
    ASSERT_TRUE(butil::CreateSymbolicLink(outside_dir.path(), escape_link));
    const std::string symlink_path = escape_link.Append("outside.cpu").value();
    const butil::FilePath same_dir_link = profile_dir.Append("link.cpu");
    ASSERT_TRUE(butil::CreateSymbolicLink(view_path, same_dir_link));

    const std::string bad_paths[] = {
        temp_dir.path().value(),
        profile_dir.value(),
        padded_dir,
        dot_file,
        symlink_path,
        same_dir_link.value(),
    };
    brpc::HotspotsService service;
    for (const auto& bad : bad_paths) {
        {
            ClosureChecker done;
            brpc::Controller cntl;
            brpc::HotspotsRequest req;
            brpc::HotspotsResponse res;
            SetUpController(&cntl, true);
            cntl.http_request().uri().SetQuery("view", bad);
            service.contention_non_responsive(&cntl, &req, &res, &done);
            EXPECT_TRUE(cntl.Failed()) << "expected reject for view=" << bad;
            EXPECT_EQ(EINVAL, cntl.ErrorCode());
        }
        if (bad == padded_dir || bad == dot_file) {
            ClosureChecker done;
            brpc::Controller cntl;
            brpc::HotspotsRequest req;
            brpc::HotspotsResponse res;
            SetUpController(&cntl, true);
            cntl.http_request().uri().SetQuery("view", view_path.value());
            cntl.http_request().uri().SetQuery("base", bad);
            service.cpu(&cntl, &req, &res, &done);
            EXPECT_TRUE(cntl.Failed()) << "expected reject for base=" << bad;
            EXPECT_EQ(EINVAL, cntl.ErrorCode());
        }
    }
    // Symlinks are excluded from the profile list so selecting an entry from
    // the page always matches the read rules.
    {
        ClosureChecker done;
        brpc::Controller cntl;
        brpc::HotspotsRequest req;
        brpc::HotspotsResponse res;
        SetUpController(&cntl, true);
        cntl.http_request().uri().SetQuery("view", view_path.value());
        service.cpu(&cntl, &req, &res, &done);
        const std::string body = cntl.response_attachment().to_string();
        EXPECT_NE(std::string::npos, body.find("selected.cpu"));
        EXPECT_EQ(std::string::npos, body.find("link.cpu"));
    }
    // End-to-end HTTP check so DisplayResult runs with a live peer socket
    // (direct service calls have peer_id=INVALID_SOCKET_ID -> IsCanceled()).
    brpc::Server server;
    ASSERT_EQ(0, server.Start("127.0.0.1:0", nullptr));
    brpc::Channel channel;
    brpc::ChannelOptions opt;
    opt.protocol = brpc::PROTOCOL_HTTP;
    ASSERT_EQ(0, channel.Init(server.listen_address(), &opt));
    for (const auto& bad : bad_paths) {
        brpc::Controller cntl;
        cntl.http_request().uri().set_path("/hotspots/contention_non_responsive");
        cntl.http_request().uri().SetQuery("view", view_path.value());
        cntl.http_request().uri().SetQuery("base", bad);
        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        EXPECT_TRUE(cntl.Failed()) << "HTTP expected reject for base=" << bad;
        EXPECT_EQ(brpc::HTTP_STATUS_BAD_REQUEST,
                  cntl.http_response().status_code());
    }
    for (const auto& bad : bad_paths) {
        brpc::Controller cntl;
        cntl.http_request().uri().set_path("/hotspots/contention_non_responsive");
        cntl.http_request().uri().SetQuery("view", bad);
        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        EXPECT_TRUE(cntl.Failed()) << "HTTP expected reject for view=" << bad;
        EXPECT_EQ(brpc::HTTP_STATUS_BAD_REQUEST,
                  cntl.http_response().status_code());
    }
    EXPECT_TRUE(server.IsRunning());

    // An empty profiling directory must not accept arbitrary absolute paths.
    brpc::FLAGS_rpc_profiling_dir = "";
    {
        ClosureChecker done;
        brpc::Controller cntl;
        brpc::HotspotsRequest req;
        brpc::HotspotsResponse res;
        SetUpController(&cntl, true);
        cntl.http_request().uri().SetQuery("view", outside_file.value());
        service.contention_non_responsive(&cntl, &req, &res, &done);
        EXPECT_TRUE(cntl.Failed());
        EXPECT_EQ(EINVAL, cntl.ErrorCode());
    }
}

TEST_F(BuiltinServiceTest, hotspots_non_responsive_raw_profile_paths) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    butil::ScopedTempDir temp_dir;
    ASSERT_TRUE(temp_dir.CreateUniqueTempDir());
    brpc::FLAGS_rpc_profiling_dir = temp_dir.path().value();
    const butil::FilePath profile_dir = temp_dir.path().Append(
        brpc::GetProgramChecksum());
    ASSERT_TRUE(butil::CreateDirectory(profile_dir));
    const butil::FilePath view_path = profile_dir.Append("selected.cpu");
    const butil::FilePath base_path = profile_dir.Append("base.cpu");
    ASSERT_EQ(0, butil::WriteFile(view_path, "", 0));
    ASSERT_EQ(0, butil::WriteFile(base_path, "", 0));

    ClosureChecker done;
    brpc::Controller cntl;
    brpc::HotspotsRequest req;
    brpc::HotspotsResponse res;
    brpc::HotspotsService service;
    SetUpController(&cntl, true);
    cntl.http_request().uri().SetQuery("view", view_path.value());
    cntl.http_request().uri().SetQuery("base", base_path.value());
    service.cpu_non_responsive(&cntl, &req, &res, &done);
    EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
}

TEST_F(BuiltinServiceTest, path_html_escaping) {
    const std::string payload = "\"'><script>alert(1)</script>&";
    std::ostringstream html;
    html << brpc::Path(payload.c_str(), brpc::Path::LOCAL, payload.c_str());
    EXPECT_EQ(std::string::npos, html.str().find(payload));
    EXPECT_NE(std::string::npos, html.str().find(brpc::WebEscape(payload)));

    std::ostringstream reserved_html;
    reserved_html << brpc::Path("/dir/a?x#fragment", brpc::Path::LOCAL);
    EXPECT_NE(std::string::npos,
              reserved_html.str().find("href=\"/dir/a?x#fragment\""));

    std::ostringstream text;
    text << brpc::Path(payload.c_str(), nullptr, payload.c_str());
    EXPECT_EQ(payload, text.str());
}

TEST_F(BuiltinServiceTest, rpcz_query_escaping) {
    // Restore -enable_rpcz on any exit of this test.
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    ASSERT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
                     "enable_rpcz", "true").empty());
    const std::string payload = "<svg onload=alert(1)>&\"'";
    const std::string escaped = brpc::WebEscape(payload);
    ClosureChecker done;
    brpc::Controller cntl;
    brpc::RpczRequest req;
    brpc::RpczResponse res;
    brpc::RpczService service;
    SetUpController(&cntl, true);
    cntl.http_request().uri().SetQuery(brpc::TIME_STR, payload);
    service.default_method(&cntl, &req, &res, &done);
    EXPECT_FALSE(cntl.Failed());
    const std::string body = cntl.response_attachment().to_string();
    EXPECT_EQ(std::string::npos, body.find(payload))
        << "unescaped payload in html: " << body;
    CheckContent(cntl, escaped.c_str());
}

TEST_F(BuiltinServiceTest, bad_method) {
    TestBadMethod(false);
    TestBadMethod(true);
}

TEST_F(BuiltinServiceTest, vars) {
    // Start server to show bvars inside 
    ASSERT_EQ(0, _server.Start(0, nullptr));
    brpc::VarsService service;
    brpc::VarsRequest req;
    brpc::VarsResponse res;
    bvar::Adder<int64_t> myvar;
    myvar.expose("myvar");
    myvar << 9;
    {
        ClosureChecker done;
        brpc::Controller cntl;
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        EXPECT_EQ("text/plain", cntl.http_response().content_type());
        CheckFieldInContent(cntl, "myvar : ", 9);
        EXPECT_EQ(std::string::npos,
                  cntl.response_attachment().to_string().find("<table"));
    }
    {
        ClosureChecker done;
        brpc::Controller cntl;
        SetUpController(&cntl, true);
        cntl.http_request()._unresolved_path = "myvar";
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        EXPECT_EQ("text/html", cntl.http_response().content_type());
        CheckContent(cntl,
                     "<table class=\"gridtable\" border=\"1\"><tr><th>Name</th><th>Value</th></tr>");
        CheckContent(cntl,
                     "<tr class=\"variable\"><td>myvar</td><td><span id=\"value-myvar\">9</span></td></tr>");
        CheckContent(cntl,
                     "<tr class=\"detail-row\"><td colspan=\"2\"><div class=\"detail\"><div id=\"myvar\" class=\"flot-placeholder\"></div></div></td></tr>");
    }
    {
        // A Histogram writes one metric per bucket and the name of each carries
        // a `le` label. Quotes cannot go into an html id, and no series is
        // exposed under such a name anyway, so the value must come out plainly
        // instead of inside a <span id="value-...">.
        bvar::Histogram myhist("myhist", bvar::Histogram::BucketSchema({10, 20}));
        myhist << 5;
        ClosureChecker done;
        brpc::Controller cntl;
        SetUpController(&cntl, true);
        cntl.http_request()._unresolved_path = "myhist";
        service.default_method(&cntl, &req, &res, &done);
        ASSERT_FALSE(cntl.Failed());
        CheckContent(cntl, "<tr class=\"nonplot-variable\">"
                           "<td>myhist_bucket{le=\"10\"}</td><td>1</td></tr>");
        ASSERT_EQ(std::string::npos, cntl.response_attachment().to_string()
                  .find("id=\"value-myhist_bucket"));
        // `_sum` and `_count` carry no label and so no quotes, but they are no
        // more a bvar of their own than the buckets are: the script refreshes
        // a span by looking its name up among the exposed bvars, so one here
        // would sit at the value of the page load forever, next to neighbours
        // that do tick.
        CheckContent(cntl, "<td>myhist_sum</td><td>5</td></tr>");
        CheckContent(cntl, "<td>myhist_count</td><td>1</td></tr>");
        ASSERT_EQ(std::string::npos, cntl.response_attachment().to_string()
                  .find("id=\"value-myhist_sum"));
        ASSERT_EQ(std::string::npos, cntl.response_attachment().to_string()
                  .find("id=\"value-myhist_count"));
    }
    {
        ClosureChecker done;
        brpc::Controller cntl;
        cntl.http_request()._unresolved_path = "iobuf*";
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        CheckContent(cntl, "iobuf_block_count");
    }
}

TEST_F(BuiltinServiceTest, rpcz) {
    for (int i = 0; i <= 1; ++i) {  // enable rpcz
        for (int j = 0; j <= 1; ++j) {  // hex log id
            for (int k = 0; k <= 1; ++k) {  // use html
                TestRpcz(i, j, k);
            }
        }
    }
}

#if defined(BRPC_ENABLE_CPU_PROFILER) || defined(BAIDU_RPC_ENABLE_CPU_PROFILER)
TEST_F(BuiltinServiceTest, pprof) {
    brpc::PProfService service;
    {
        ClosureChecker done;
        brpc::Controller cntl;
        cntl.http_request().uri().SetQuery("seconds", "1");
        service.profile(&cntl, nullptr, nullptr, &done);
        // Just for loading symbols in gperftools/profiler.h
        ProfilerFlush();
        EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
        EXPECT_GT(cntl.response_attachment().length(), 0ul);
    }
    {
        ClosureChecker done;
        brpc::Controller cntl;
        service.heap(&cntl, nullptr, nullptr, &done);
        const int rc = getenv("TCMALLOC_SAMPLE_PARAMETER") != nullptr ? 0 : brpc::ENOMETHOD;
        EXPECT_EQ(rc, cntl.ErrorCode()) << cntl.ErrorText();
    }
    {
        ClosureChecker done;
        brpc::Controller cntl;
        service.growth(&cntl, nullptr, nullptr, &done);
        // linked tcmalloc in UT
        EXPECT_EQ(0, cntl.ErrorCode()) << cntl.ErrorText();
    }
    {
        ClosureChecker done;
        brpc::Controller cntl;
        service.symbol(&cntl, nullptr, nullptr, &done);
        EXPECT_FALSE(cntl.Failed());
        CheckContent(cntl, "num_symbols");
    }
    {
        ClosureChecker done;
        brpc::Controller cntl;
        service.cmdline(&cntl, nullptr, nullptr, &done);
        EXPECT_FALSE(cntl.Failed());
        CheckContent(cntl, "brpc_builtin_service_unittest");
    }
}
#endif // BRPC_ENABLE_CPU_PROFILER || BAIDU_RPC_ENABLE_CPU_PROFILER

TEST_F(BuiltinServiceTest, dir) {
    brpc::DirService service;
    brpc::DirRequest req;
    brpc::DirResponse res;
    {
        // Open root path
        ClosureChecker done;
        brpc::Controller cntl;
        SetUpController(&cntl, true);
        cntl.http_request()._unresolved_path = "";
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        CheckContent(cntl, "tmp");
    }
    {
        // Open a specific file
        ClosureChecker done;
        brpc::Controller cntl;
        SetUpController(&cntl, false);
        cntl.http_request()._unresolved_path = "/usr/include/errno.h";
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
#if defined(OS_LINUX)
        CheckContent(cntl, "ERRNO_H");
#elif defined(OS_MACOSX)
        CheckContent(cntl, "sys/errno.h");
#endif
    }
    {
        // Open a file that doesn't exist
        ClosureChecker done;
        brpc::Controller cntl;
        SetUpController(&cntl, false);
        cntl.http_request()._unresolved_path = "file_not_exist";
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_TRUE(cntl.Failed());
        CheckErrorText(cntl, "Cannot open");
    }
}

TEST_F(BuiltinServiceTest, dir_percent_encoded_path_round_trip) {
    butil::ScopedTempDir temp_dir;
    ASSERT_TRUE(temp_dir.CreateUniqueTempDir());
    const butil::FilePath path = temp_dir.path().Append("a?x#fragment");
    ASSERT_EQ(7, butil::WriteFile(path, "content", 7));

    brpc::DirService service;
    brpc::DirRequest req;
    brpc::DirResponse res;
    const std::string relative_dir = temp_dir.path().value().substr(1);
    ClosureChecker list_done;
    brpc::Controller list_cntl;
    SetUpController(&list_cntl, true);
    list_cntl.http_request()._unresolved_path = relative_dir;
    service.default_method(&list_cntl, &req, &res, &list_done);
    EXPECT_FALSE(list_cntl.Failed());
    CheckContent(list_cntl, "a%3fx%23fragment");

    ClosureChecker file_done;
    brpc::Controller file_cntl;
    SetUpController(&file_cntl, false);
    file_cntl.http_request()._unresolved_path =
        relative_dir + "/a%3fx%23fragment";
    service.default_method(&file_cntl, &req, &res, &file_done);
    EXPECT_FALSE(file_cntl.Failed()) << file_cntl.ErrorText();
    CheckContent(file_cntl, "content");
}

TEST_F(BuiltinServiceTest, ids) {
    brpc::IdsService service;
    brpc::IdsRequest req;
    brpc::IdsResponse res;
    {
        ClosureChecker done;
        brpc::Controller cntl;
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        CheckContent(cntl, "Use /ids/<call_id>");
    }    
    {
        ClosureChecker done;
        brpc::Controller cntl;
        cntl.http_request()._unresolved_path = "not_valid";
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_TRUE(cntl.Failed());
        CheckErrorText(cntl, "is not a bthread_id");
    }    
    {
        bthread_id_t id;
        EXPECT_EQ(0, bthread_id_create(&id, nullptr, nullptr));
        ClosureChecker done;
        brpc::Controller cntl;
        std::string id_string;
        butil::string_printf(&id_string, "%llu", (unsigned long long)id.value);
        cntl.http_request()._unresolved_path = id_string;
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        CheckContent(cntl, "Status: UNLOCKED");
    }    
}

void* dummy_bthread(void*) {
    bthread_usleep(1000000);
    return nullptr;
}


#ifdef BRPC_BTHREAD_TRACER
bool g_bthread_trace_start = false;
bool g_bthread_trace_stop = false;
void* bthread_trace(void*) {
    g_bthread_trace_start = true;
    while (!g_bthread_trace_stop) {
        bthread_usleep(1000 * 100);
    }
    return nullptr;
}
#endif // BRPC_BTHREAD_TRACER

// check all living bthreads without need to specify bthread id
bool check_all_bthreads(bthread_t expected_th, bool enable_trace) {
    brpc::BthreadsService service;
    brpc::BthreadsRequest req;
    brpc::BthreadsResponse res;
    ClosureChecker done;
    brpc::Controller cntl;
    std::string all_string("all");
    if (enable_trace) {
        all_string.append("?st=1");
    }
    cntl.http_request()._unresolved_path = all_string;
    cntl.http_request().uri().SetHttpURL("/bthreads/" + all_string);
    service.default_method(&cntl, &req, &res, &done);
    EXPECT_FALSE(cntl.Failed());
    const std::string& content = cntl.response_attachment().to_string();
    std::string expected_str = butil::string_printf("bthread=%llu",
        (unsigned long long)expected_th);
    bool ok = content.find("stop=0") != std::string::npos &&
        content.find(expected_str) != std::string::npos;
    if (ok && enable_trace) {
        ok = content.find("bthread_trace") != std::string::npos;
    } else if (ok && !enable_trace) {
        ok = content.find("bthread_trace") == std::string::npos;
    }
    return ok;
}

TEST_F(BuiltinServiceTest, bthreads) {
    brpc::BthreadsService service;
    brpc::BthreadsRequest req;
    brpc::BthreadsResponse res;
    {
        ClosureChecker done;
        brpc::Controller cntl;
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        CheckContent(cntl, "Use /bthreads/<bthread_id>");
    }    
    {
        ClosureChecker done;
        brpc::Controller cntl;
        cntl.http_request()._unresolved_path = "not_valid";
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_TRUE(cntl.Failed());
        CheckErrorText(cntl, "is not a bthread id or all");
    }    
    {
        ClosureChecker done;
        brpc::Controller cntl;
        cntl.http_request()._unresolved_path = "all";
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        CheckContent(cntl, "stop=0");
    }
    {
        bthread_t th;
        EXPECT_EQ(0, bthread_start_background(&th, nullptr, dummy_bthread, nullptr));
        ClosureChecker done;
        brpc::Controller cntl;
        std::string id_string;
        butil::string_printf(&id_string, "%llu", (unsigned long long)th);
        cntl.http_request()._unresolved_path = id_string;
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        CheckContent(cntl, "stop=0");
    }

#ifdef BRPC_BTHREAD_TRACER
    bool ok = false, check_all_ok = false;
    for (int i = 0; i < 10; ++i) {
        bthread_t th;
        EXPECT_EQ(0, bthread_start_background(&th, nullptr, bthread_trace, nullptr));
        while (!g_bthread_trace_start) {
            bthread_usleep(1000 * 10);
        }
        LOG(INFO) << "start bthread = " << th;
        ClosureChecker done;
        brpc::Controller cntl;
        std::string id_string;
        butil::string_printf(&id_string, "%llu?st=1", (unsigned long long)th);
        cntl.http_request().uri().SetHttpURL("/bthreads/" + id_string);
        cntl.http_request()._unresolved_path = id_string;
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        const std::string& content = cntl.response_attachment().to_string();
        ok = content.find("stop=0") != std::string::npos &&
             content.find("bthread_trace") != std::string::npos;
        check_all_ok = check_all_bthreads(th, true) && check_all_bthreads(th, false);
        g_bthread_trace_stop = true;
        bthread_join(th, nullptr);
        // the `bthread_trace` bthread should not be queried now
        EXPECT_TRUE(!check_all_bthreads(th, true) && !check_all_bthreads(th, false));
        if (ok && check_all_ok) {
            break;
        }
    }
    ASSERT_TRUE(ok && check_all_ok);
#endif // BRPC_BTHREAD_TRACER
}

TEST_F(BuiltinServiceTest, sockets) {
    brpc::SocketsService service;
    brpc::SocketsRequest req;
    brpc::SocketsResponse res;
    {
        ClosureChecker done;
        brpc::Controller cntl;
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        CheckContent(cntl, "Use /sockets/<SocketId>");
    }    
    {
        ClosureChecker done;
        brpc::Controller cntl;
        cntl.http_request()._unresolved_path = "not_valid";
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_TRUE(cntl.Failed());
        CheckErrorText(cntl, "is not a SocketId");
    }    
    {
        brpc::SocketId id;
        brpc::SocketOptions options;
        EXPECT_EQ(0, brpc::Socket::Create(options, &id));
        ClosureChecker done;
        brpc::Controller cntl;
        std::string id_string;
        butil::string_printf(&id_string, "%llu", (unsigned long long)id);
        cntl.http_request()._unresolved_path = id_string;
        service.default_method(&cntl, &req, &res, &done);
        EXPECT_FALSE(cntl.Failed());
        CheckContent(cntl, "fd=-1");
    }    
}

#if defined(BRPC_ENABLE_CPU_PROFILER) || defined(BAIDU_RPC_ENABLE_CPU_PROFILER)
TEST_F(BuiltinServiceTest, memory) {
    brpc::MemoryService service;
    brpc::MemoryRequest req;
    brpc::MemoryResponse res;
    brpc::Controller cntl;
    ClosureChecker done;
    service.default_method(&cntl, &req, &res, &done);
    EXPECT_FALSE(cntl.Failed());
    CheckContent(cntl, "generic.current_allocated_bytes");
    CheckContent(cntl, "generic.heap_size");
    CheckContent(cntl, "tcmalloc.current_total_thread_cache_bytes");
    CheckContent(cntl, "tcmalloc.central_cache_free_bytes");
    CheckContent(cntl, "tcmalloc.transfer_cache_free_bytes");
    CheckContent(cntl, "tcmalloc.thread_cache_free_bytes");
    CheckContent(cntl, "tcmalloc.pageheap_free_bytes");
    CheckContent(cntl, "tcmalloc.pageheap_unmapped_bytes");
}
#endif // BRPC_ENABLE_CPU_PROFILER || BAIDU_RPC_ENABLE_CPU_PROFILER
