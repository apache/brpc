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

#include <errno.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <fstream>
#include <limits>
#include <memory>
#include <gtest/gtest.h>
#include <google/protobuf/descriptor.h>
#include "butil/time.h"
#include "butil/macros.h"
#include "butil/fd_guard.h"
#include "butil/logging.h"
#include "butil/files/scoped_file.h"
#include "bthread/countdown_event.h"
#include "brpc/socket.h"
#include "butil/object_pool.h"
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
#include "brpc/builtin/bthreads_service.h"     // BthreadsService
#include "brpc/builtin/ids_service.h"          // IdsService
#include "brpc/builtin/sockets_service.h"      // SocketsService
#include "brpc/builtin/bad_method_service.h"
#include "brpc/server.h"
#include "brpc/nshead_service.h"
#include "brpc/acceptor.h"
#include "brpc/restful.h"
#include "brpc/channel.h"
#include "brpc/redis.h"
#include "brpc/socket_map.h"
#include "brpc/controller.h"
#include "brpc/compress.h"
#include "brpc/rpc_dump.h"
#include "brpc/serialized_request.h"
#include "brpc/policy/public_pbrpc_protocol.h"
#include "echo.pb.h"
#include "v1.pb.h"
#include "v2.pb.h"
#include "v3.pb.h"
#include "health_check.pb.h"

int main(int argc, char* argv[]) {
    testing::InitGoogleTest(&argc, argv);
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true);
    return RUN_ALL_TESTS();
}

namespace brpc {
DECLARE_bool(enable_threads_service);
DECLARE_bool(enable_dir_service);

namespace policy {
DECLARE_bool(use_http_error_code);
DECLARE_bool(http_allow_empty_path_segments);

extern bool SerializeRpcMessage(const google::protobuf::Message& serializer,
                                Controller& cntl, ContentType content_type,
                                CompressType compress_type,
                                ChecksumType checksum_type, butil::IOBuf* buf,
                                const butil::IOBuf* checksum_attachment = nullptr);
extern bool DeserializeRpcMessage(const butil::IOBuf& deserializer,
                                  Controller& cntl, ContentType content_type,
                                  CompressType compress_type,
                                  ChecksumType checksum_type,
                                  google::protobuf::Message* message,
                                  const butil::IOBuf* checksum_attachment = nullptr);
}

}

namespace {
extern "C" void bthread_assign_data(void* data);

void* RunClosure(void* arg) {
    google::protobuf::Closure* done = (google::protobuf::Closure*)arg;
    done->Run();
    return nullptr;
}

bool g_verify_success = true;
const std::string g_unauthorized_error_text = "unauthorized";

// Paths with empty segments (consecutive slashes) are rejected by default,
// see -http_allow_empty_path_segments. Turns the leniency back on for the
// duration of the scope.
class AllowEmptyPathSegmentsScope {
public:
    AllowEmptyPathSegmentsScope()
        : _saved(brpc::policy::FLAGS_http_allow_empty_path_segments) {
        brpc::policy::FLAGS_http_allow_empty_path_segments = true;
    }
    ~AllowEmptyPathSegmentsScope() {
        brpc::policy::FLAGS_http_allow_empty_path_segments = _saved;
    }
private:
    const bool _saved;
};

// Captures logs and restores the previous sink when leaving the scope, so a
// failing assertion cannot leave the global sink pointing at a destroyed
// object.
class LogSinkScope {
public:
    LogSinkScope() : _old_sink(logging::SetLogSink(&_sink)) {}
    ~LogSinkScope() { logging::SetLogSink(_old_sink); }

    const logging::StringSink& sink() const { return _sink; }

private:
    logging::StringSink _sink;
    logging::LogSink* _old_sink;
};

class MyAuthenticator : public brpc::Authenticator {
public:
    MyAuthenticator() = default;
    ~MyAuthenticator() override = default;
    int GenerateCredential(std::string*) const override {
        return 0;
    }

    int VerifyCredential(const std::string&,
                         const butil::EndPoint&,
                         brpc::AuthContext*) const override {
        return g_verify_success ? 0 : -1;
    }

    std::string GetUnauthorizedErrorText() const override {
        return g_unauthorized_error_text;
    }
};

bool g_delete = false;
const std::string EXP_REQUEST = "hello";
const std::string EXP_RESPONSE = "world";
const std::string EXP_REQUEST_BASE64 = "aGVsbG8=";
const std::string EXP_USER_FIELD_KEY = "hello";
const std::string EXP_USER_FIELD_VALUE = "world";

class EchoServiceImpl : public test::EchoService {
public:
    EchoServiceImpl() : count(0) {}
    virtual ~EchoServiceImpl() { g_delete = true; }
    virtual void Echo(google::protobuf::RpcController* cntl_base,
                      const test::EchoRequest* request,
                      test::EchoResponse* response,
                      google::protobuf::Closure* done) {
        brpc::ClosureGuard done_guard(done);
        brpc::Controller* cntl = (brpc::Controller*)cntl_base;
        count.fetch_add(1, butil::memory_order_relaxed);
        EXPECT_EQ(EXP_REQUEST, request->message());
        response->set_message(EXP_RESPONSE);
        if (request->sleep_us() > 0) {
            LOG(INFO) << "Sleep " << request->sleep_us() << " us, protocol="
                      << cntl->request_protocol(); 
            bthread_usleep(request->sleep_us());
        } else {
            LOG(INFO) << "No sleep, protocol=" << cntl->request_protocol();
        }
        if (cntl->has_request_user_fields()) {
            ASSERT_TRUE(!cntl->request_user_fields()->empty());
            std::string* val = cntl->request_user_fields()->seek(EXP_USER_FIELD_KEY);
            ASSERT_TRUE(val != nullptr);
            ASSERT_EQ(*val, EXP_USER_FIELD_VALUE);
            cntl->response_user_fields()->insert(EXP_USER_FIELD_KEY, EXP_USER_FIELD_VALUE);
        }
    }

    virtual void ComboEcho(google::protobuf::RpcController*,
                           const test::ComboRequest* request,
                           test::ComboResponse* response,
                           google::protobuf::Closure* done) {
        brpc::ClosureGuard done_guard(done);
        for (int i = 0; i < request->requests_size(); ++i) {
            response->add_responses()->set_message(request->requests(i).message());
        }
    }

    virtual void BytesEcho1(google::protobuf::RpcController*,
                            const test::BytesRequest* request,
                            test::BytesResponse* response,
                            google::protobuf::Closure* done) {
        brpc::ClosureGuard done_guard(done);
        EXPECT_EQ(EXP_REQUEST, request->databytes());
        response->set_databytes(request->databytes());
    }

    virtual void BytesEcho2(google::protobuf::RpcController*,
                            const test::BytesRequest* request,
                            test::BytesResponse* response,
                            google::protobuf::Closure* done) {
        brpc::ClosureGuard done_guard(done);
        EXPECT_EQ(EXP_REQUEST_BASE64, request->databytes());
        response->set_databytes(request->databytes());
    }

    butil::atomic<int64_t> count;
};

// An evil service that fakes its `ServiceDescriptor'
class EvilService : public test::EchoService {
public:
    explicit EvilService(const google::protobuf::ServiceDescriptor* sd)
            : _sd(sd) {}

    const google::protobuf::ServiceDescriptor* GetDescriptor() {
        return _sd;
    }

private:
    const google::protobuf::ServiceDescriptor* _sd;
};

class CountingTLSDataFactory : public brpc::DataFactory {
public:
    CountingTLSDataFactory() : created(0), destroyed(0) {}

    void* CreateData() const override {
        created.fetch_add(1, butil::memory_order_relaxed);
        return new int(0);
    }

    void DestroyData(void* data) const override {
        delete static_cast<int*>(data);
        destroyed.fetch_add(1, butil::memory_order_relaxed);
    }

    mutable butil::atomic<size_t> created;
    mutable butil::atomic<size_t> destroyed;
};

class BlockingTLSDataFactory : public brpc::DataFactory {
public:
    struct Data {
        bool block_on_destroy;
    };

    BlockingTLSDataFactory()
        : created(0), destroyed(0), release_task(nullptr), task_released(false) {}

    void* CreateData() const override {
        created.fetch_add(1, butil::memory_order_relaxed);
        return new Data{false};
    }

    void DestroyData(void* opaque) const override {
        std::unique_ptr<Data> data(static_cast<Data*>(opaque));
        if (data->block_on_destroy) {
            destructor_started.signal();
            EXPECT_EQ(0, finish_destructor.timed_wait(
                butil::seconds_from_now(30)));
        } else if (release_task != nullptr) {
            bool expected = false;
            if (task_released.compare_exchange_strong(
                    expected, true, butil::memory_order_acq_rel,
                    butil::memory_order_relaxed)) {
                release_task->signal();
            }
        }
        destroyed.fetch_add(1, butil::memory_order_relaxed);
    }

    static void MarkBlocking(void* opaque) {
        static_cast<Data*>(opaque)->block_on_destroy = true;
    }

    mutable butil::atomic<size_t> created;
    mutable butil::atomic<size_t> destroyed;
    bthread::CountdownEvent* release_task;
    mutable butil::atomic<bool> task_released;
    mutable bthread::CountdownEvent destructor_started;
    mutable bthread::CountdownEvent finish_destructor;
};

struct ServerTLSChildTask {
    bthread_key_t key = INVALID_BTHREAD_KEY;
    const brpc::DataFactory* factory = nullptr;
    void (*prepare_data)(void*) = nullptr;
    bthread::CountdownEvent started;
    bthread::CountdownEvent finish;

    static void* Run(void* arg) {
        ServerTLSChildTask* task = static_cast<ServerTLSChildTask*>(arg);
        void* data = task->factory->CreateData();
        const int rc = bthread_setspecific(task->key, data);
        if (rc != 0) {
            task->factory->DestroyData(data);
        } else if (task->prepare_data != nullptr) {
            task->prepare_data(data);
        }
        EXPECT_EQ(0, rc);
        task->started.signal();
        EXPECT_EQ(0, task->finish.timed_wait(butil::seconds_from_now(30)));
        return nullptr;
    }
};

class ServerTLSLifecycleService : public test::EchoService {
public:
    explicit ServerTLSLifecycleService(ServerTLSChildTask* child)
        : _child(child), child_tid(INVALID_BTHREAD) {}

    void Echo(google::protobuf::RpcController*,
              const test::EchoRequest*,
              test::EchoResponse* response,
              google::protobuf::Closure* done) override {
        brpc::ClosureGuard done_guard(done);
        EXPECT_NE(nullptr, brpc::thread_local_data());
        ASSERT_EQ(0, bthread_getattr(bthread_self(), &request_attr));
        ASSERT_EQ(0, bthread_start_background(
            &child_tid, &request_attr, ServerTLSChildTask::Run, _child));
        response->set_message(EXP_RESPONSE);
    }

    ServerTLSChildTask* _child;
    bthread_attr_t request_attr = BTHREAD_ATTR_NORMAL;
    bthread_t child_tid;
};

class ServerTLSCaptureService : public test::EchoService {
public:
    void Echo(google::protobuf::RpcController*,
              const test::EchoRequest*,
              test::EchoResponse* response,
              google::protobuf::Closure* done) override {
        brpc::ClosureGuard done_guard(done);
        EXPECT_NE(nullptr, brpc::thread_local_data());
        ASSERT_EQ(0, bthread_getattr(bthread_self(), &request_attr));
        response->set_message(EXP_RESPONSE);
    }

    bthread_attr_t request_attr = BTHREAD_ATTR_NORMAL;
};

struct ServerJoinArgs {
    brpc::Server* server;
    bthread::CountdownEvent started;
    butil::atomic<bool> finished;
    int result;

    explicit ServerJoinArgs(brpc::Server* server_in)
        : server(server_in), finished(false), result(-1) {}

    static void* Run(void* arg) {
        ServerJoinArgs* args = static_cast<ServerJoinArgs*>(arg);
        args->started.signal();
        args->result = args->server->Join();
        args->finished.store(true, butil::memory_order_release);
        return nullptr;
    }
};

static void* CountUnexpectedServerTLSTask(void* arg) {
    static_cast<butil::atomic<int>*>(arg)->fetch_add(
        1, butil::memory_order_relaxed);
    return nullptr;
}

struct ManagedLastMessageState {
    explicit ManagedLastMessageState(brpc::Server::ThreadLocalOptions* options_in)
        : options(options_in), getattr_rc(-1), tls_data(nullptr) {}

    brpc::Server::ThreadLocalOptions* options;
    bthread_keytable_pool_t* observed_pool = nullptr;
    int getattr_rc;
    void* tls_data;
    bthread::CountdownEvent started;
    bthread::CountdownEvent finish;
};

class ManagedLastMessage : public brpc::InputMessageBase {
public:
    explicit ManagedLastMessage(ManagedLastMessageState* state_in)
        : state(state_in) {
        _process = Process;
    }

    static void Process(brpc::InputMessageBase* base) {
        ManagedLastMessage* message = static_cast<ManagedLastMessage*>(base);
        bthread_assign_data(message->state->options);
        message->state->tls_data = brpc::thread_local_data();
        bthread_attr_t attr;
        message->state->getattr_rc = bthread_getattr(bthread_self(), &attr);
        if (message->state->getattr_rc == 0) {
            message->state->observed_pool = attr.keytable_pool;
        }
        message->state->started.signal();
        EXPECT_EQ(0, message->state->finish.timed_wait(
            butil::seconds_from_now(30)));
        message->Destroy();
    }

protected:
    void DestroyImpl() override { delete this; }

private:
    ManagedLastMessageState* state;
};

struct DestroyInputClosureArgs {
    brpc::InputMessageClosure* closure;

    static void* Run(void* arg) {
        DestroyInputClosureArgs* args =
            static_cast<DestroyInputClosureArgs*>(arg);
        delete args->closure;
        args->closure = nullptr;
        return nullptr;
    }
};

class ServerTest : public ::testing::Test{
protected:
    ServerTest() {};
    virtual ~ServerTest(){};
    virtual void SetUp() {};
    virtual void TearDown() {};

    void TestAddBuiltinService(
        const google::protobuf::ServiceDescriptor* conflict_sd) {
        brpc::Server server;
        EvilService evil(conflict_sd);
        EXPECT_EQ(0, server.AddServiceInternal(
                      &evil, false, brpc::ServiceOptions()));
        EXPECT_EQ(-1, server.AddBuiltinServices());
    }
};

TEST_F(ServerTest, sanity) {
    {
        brpc::Server server;
        ASSERT_EQ(-1, server.Start("127.0.0.1:12345:asdf", nullptr));
        ASSERT_EQ(-1, server.Start("127.0.0.1:99999", nullptr)); 
        ASSERT_EQ(0, server.Start("127.0.0.1:8613", nullptr));
    }
    {
        brpc::Server server;
        // accept hostname as well.
        ASSERT_EQ(0, server.Start("localhost:8613", nullptr));
    }
    {
        brpc::Server server;
        ASSERT_EQ(0, server.Start("localhost:0", nullptr));
        // port should be replaced with the actually used one.
        ASSERT_NE(0, server.listen_address().port);
    }

    {
        brpc::Server server;
        ASSERT_EQ(-1, server.Start(99999, nullptr));
        ASSERT_EQ(0, server.Start(8613, nullptr));
    }
    {
        brpc::Server server;
        brpc::ServerOptions options;
        options.internal_port = 8613;          // The same as service port
        ASSERT_EQ(-1, server.Start("127.0.0.1:8613", &options));
        ASSERT_FALSE(server.IsRunning());      // Revert server's status
        // And release the listen port
        ASSERT_EQ(0, server.Start("127.0.0.1:8613", nullptr));
    }
    {
        brpc::Server server;
        brpc::ServerOptions options;
        ASSERT_EQ(0, server.Start(brpc::PortRange(8000, 9000), &options));
        ASSERT_TRUE(server.IsRunning());
        ASSERT_EQ(0ul, server.service_count());
        ASSERT_TRUE(nullptr == server.first_service());
        ASSERT_EQ(0, server.Stop(0));
        ASSERT_EQ(0, server.Join());
    }

    butil::EndPoint ep;
    MyAuthenticator auth;
    brpc::Server server;
    ASSERT_EQ(0, str2endpoint("127.0.0.1:8613", &ep));
    brpc::ServerOptions opt;
    opt.auth = &auth;
    ASSERT_EQ(0, server.Start(ep, &opt));
    ASSERT_TRUE(server.IsRunning());
    ASSERT_EQ(&auth, server.options().auth);
    ASSERT_EQ(0ul, server.service_count());
    ASSERT_TRUE(nullptr == server.first_service());

    std::vector<google::protobuf::Service*> services;
    server.ListServices(&services);
    ASSERT_TRUE(services.empty());
    ASSERT_EQ(0UL, server.service_count());
    for (brpc::Server::ServiceMap::const_iterator it
                 = server._service_map.begin();
         it != server._service_map.end(); ++it) {
        ASSERT_TRUE(it->second.is_builtin_service);
    }

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

TEST_F(ServerTest, failed_start_cleans_reserved_thread_local_data) {
    CountingTLSDataFactory factory;
    brpc::ServerOptions options;
    options.thread_local_data_factory = &factory;
    options.reserved_thread_local_data = 4;
    brpc::Server listener;
    ASSERT_EQ(0, listener.Start("127.0.0.1:0", nullptr));
    brpc::Server server;

    for (size_t attempt = 1; attempt <= 2; ++attempt) {
        ASSERT_EQ(-1, server.Start(listener.listen_address(), &options));
        EXPECT_TRUE(server._keytable_pool == nullptr);
        EXPECT_EQ(INVALID_BTHREAD_KEY, server._tl_options.tls_key);
        EXPECT_EQ(attempt * options.reserved_thread_local_data,
                  factory.created.load(butil::memory_order_relaxed));
        EXPECT_EQ(factory.created.load(butil::memory_order_relaxed),
                  factory.destroyed.load(butil::memory_order_relaxed));
    }

    // A successful retry must create a fresh key and pool.
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &options));
    EXPECT_TRUE(server._keytable_pool != nullptr);
    EXPECT_NE(INVALID_BTHREAD_KEY, server._tl_options.tls_key);
    EXPECT_EQ(3 * options.reserved_thread_local_data,
              factory.created.load(butil::memory_order_relaxed));
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
    EXPECT_EQ(INVALID_BTHREAD_KEY, server._tl_options.tls_key);
    EXPECT_EQ(factory.created.load(butil::memory_order_relaxed),
              factory.destroyed.load(butil::memory_order_relaxed));
}

TEST_F(ServerTest, join_waits_for_server_tls_child_exit) {
    BlockingTLSDataFactory factory;
    ServerTLSChildTask child;
    child.factory = &factory;
    child.prepare_data = BlockingTLSDataFactory::MarkBlocking;
    factory.release_task = &child.finish;
    ServerTLSLifecycleService service(&child);
    brpc::Server server;
    ServerJoinArgs join_args(&server);
    bool destructor_released = false;
    bool child_joined = false;
    pthread_t join_thread{};
    bool join_thread_started = false;
    bool join_thread_joined = false;
    auto cleanup = butil::MakeScopeGuard([&] {
        if (!factory.task_released.exchange(true, butil::memory_order_acq_rel)) {
            child.finish.signal();
        }
        if (!destructor_released) {
            factory.finish_destructor.signal();
        }
        if (!child_joined && service.child_tid != INVALID_BTHREAD) {
            bthread_join(service.child_tid, nullptr);
        }
        if (join_thread_started && !join_thread_joined) {
            pthread_join(join_thread, nullptr);
        }
    });
    ASSERT_EQ(0, server.AddService(
        &service, brpc::SERVER_DOESNT_OWN_SERVICE));

    brpc::ServerOptions options;
    options.has_builtin_services = false;
    options.thread_local_data_factory = &factory;
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &options));
    child.key = server._tl_options.tls_key;

    {
        brpc::Channel channel;
        ASSERT_EQ(0, channel.Init(server.listen_address(), nullptr));
        brpc::Controller cntl;
        test::EchoRequest request;
        test::EchoResponse response;
        request.set_message(EXP_REQUEST);
        test::EchoService_Stub stub(&channel);
        stub.Echo(&cntl, &request, &response, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_EQ(EXP_RESPONSE, response.message());
    }
    ASSERT_EQ(0, child.started.timed_wait(butil::seconds_from_now(5)));

    ASSERT_EQ(0, server.Stop(0));
    butil::atomic<int> unexpected_runs(0);
    bthread_t rejected_tid = INVALID_BTHREAD;
    const int start_rc = bthread_start_background(
        &rejected_tid, &service.request_attr,
        CountUnexpectedServerTLSTask, &unexpected_runs);
    if (start_rc == 0) {
        ASSERT_EQ(0, bthread_join(rejected_tid, nullptr));
    }
    EXPECT_EQ(ECANCELED, start_rc);
    EXPECT_EQ(0, unexpected_runs.load(butil::memory_order_relaxed));

    ASSERT_EQ(0, pthread_create(
        &join_thread, nullptr, ServerJoinArgs::Run, &join_args));
    join_thread_started = true;
    ASSERT_EQ(0, join_args.started.timed_wait(butil::seconds_from_now(5)));
    ASSERT_EQ(0, factory.destructor_started.timed_wait(
        butil::seconds_from_now(5)));
    EXPECT_TRUE(factory.task_released.load(butil::memory_order_acquire));
    EXPECT_FALSE(join_args.finished.load(butil::memory_order_acquire));
    factory.finish_destructor.signal();
    destructor_released = true;
    ASSERT_EQ(0, bthread_join(service.child_tid, nullptr));
    child_joined = true;
    ASSERT_EQ(0, pthread_join(join_thread, nullptr));
    join_thread_joined = true;
    EXPECT_EQ(0, join_args.result);
    EXPECT_TRUE(join_args.finished.load(butil::memory_order_acquire));
    EXPECT_EQ(factory.created.load(butil::memory_order_relaxed),
              factory.destroyed.load(butil::memory_order_relaxed));
    EXPECT_EQ(2u, factory.destroyed.load(butil::memory_order_relaxed));
}

TEST_F(ServerTest, last_input_message_is_tracked_after_stop) {
    CountingTLSDataFactory factory;
    brpc::Server server;
    brpc::ServerOptions options;
    options.has_builtin_services = false;
    options.thread_local_data_factory = &factory;
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &options));

    ManagedLastMessageState message_state(&server._tl_options);
    ServerJoinArgs join_args(&server);
    DestroyInputClosureArgs destroy_args{new brpc::InputMessageClosure};
    brpc::SocketId socket_id = brpc::INVALID_SOCKET_ID;
    pthread_t destroy_thread{};
    pthread_t join_thread{};
    bool destroy_thread_started = false;
    bool destroy_thread_joined = false;
    bool join_thread_started = false;
    bool join_thread_joined = false;
    bool message_released = false;
    bool message_finish_released = false;
    bool socket_failed = false;
    auto cleanup = butil::MakeScopeGuard([&] {
        if (!socket_failed && socket_id != brpc::INVALID_SOCKET_ID) {
            brpc::Socket::SetFailed(socket_id);
        }
        if (!message_finish_released) {
            message_state.finish.signal();
        }
        if (destroy_thread_started && !destroy_thread_joined) {
            pthread_join(destroy_thread, nullptr);
        } else if (!destroy_thread_started && destroy_args.closure != nullptr) {
            brpc::InputMessageBase* message = destroy_args.closure->release();
            delete destroy_args.closure;
            destroy_args.closure = nullptr;
            if (message != nullptr) {
                message->Destroy();
            }
        }
        if (join_thread_started && !join_thread_joined) {
            pthread_join(join_thread, nullptr);
        }
    });

    brpc::SocketOptions socket_options;
    socket_options.keytable_pool = server._keytable_pool;
    ASSERT_EQ(0, brpc::Socket::Create(socket_options, &socket_id));
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(socket_id, &socket));
    ManagedLastMessage* message = new ManagedLastMessage(&message_state);
    message->_socket = std::move(socket);
    destroy_args.closure->reset(message);
    ASSERT_EQ(0, brpc::Socket::SetFailed(socket_id));
    socket_failed = true;

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, pthread_create(
        &destroy_thread, nullptr, DestroyInputClosureArgs::Run, &destroy_args));
    destroy_thread_started = true;
    ASSERT_EQ(0, pthread_join(destroy_thread, nullptr));
    destroy_thread_joined = true;
    message_released = true;
    ASSERT_EQ(0, message_state.started.timed_wait(
        butil::seconds_from_now(5)));

    ASSERT_EQ(0, pthread_create(
        &join_thread, nullptr, ServerJoinArgs::Run, &join_args));
    join_thread_started = true;
    ASSERT_EQ(0, join_args.started.timed_wait(butil::seconds_from_now(5)));
    bthread_usleep(50000);
    EXPECT_FALSE(join_args.finished.load(butil::memory_order_acquire));
    EXPECT_TRUE(message_released);
    EXPECT_EQ(0, message_state.getattr_rc);
    EXPECT_EQ(server._keytable_pool, message_state.observed_pool);
    EXPECT_NE(nullptr, message_state.tls_data);

    message_state.finish.signal();
    message_finish_released = true;
    ASSERT_EQ(0, pthread_join(join_thread, nullptr));
    join_thread_joined = true;
    EXPECT_EQ(0, join_args.result);
    EXPECT_EQ(1u, factory.created.load(butil::memory_order_relaxed));
    EXPECT_EQ(factory.created.load(butil::memory_order_relaxed),
              factory.destroyed.load(butil::memory_order_relaxed));
}

TEST_F(ServerTest, restart_uses_a_new_server_tls_generation) {
    CountingTLSDataFactory factory;
    ServerTLSCaptureService service;
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(
        &service, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions options;
    options.has_builtin_services = false;
    options.thread_local_data_factory = &factory;

    auto call_echo = [&] {
        brpc::Channel channel;
        ASSERT_EQ(0, channel.Init(server.listen_address(), nullptr));
        brpc::Controller cntl;
        test::EchoRequest request;
        test::EchoResponse response;
        request.set_message(EXP_REQUEST);
        test::EchoService_Stub stub(&channel);
        stub.Echo(&cntl, &request, &response, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_EQ(EXP_RESPONSE, response.message());
    };

    ASSERT_EQ(0, server.Start("127.0.0.1:0", &options));
    call_echo();
    const bthread_attr_t first_attr = service.request_attr;
    ASSERT_NE(nullptr, first_attr.keytable_pool);
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());

    butil::atomic<int> unexpected_runs(0);
    bthread_t rejected_tid = INVALID_BTHREAD;
    const int first_rc = bthread_start_background(
        &rejected_tid, &first_attr,
        CountUnexpectedServerTLSTask, &unexpected_runs);
    if (first_rc == 0) {
        ASSERT_EQ(0, bthread_join(rejected_tid, nullptr));
    }
    EXPECT_EQ(ECANCELED, first_rc);

    ASSERT_EQ(0, server.Start("127.0.0.1:0", &options));
    call_echo();
    const bthread_attr_t second_attr = service.request_attr;
    EXPECT_NE(first_attr.keytable_pool, second_attr.keytable_pool);
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());

    rejected_tid = INVALID_BTHREAD;
    const int second_rc = bthread_start_background(
        &rejected_tid, &second_attr,
        CountUnexpectedServerTLSTask, &unexpected_runs);
    if (second_rc == 0) {
        ASSERT_EQ(0, bthread_join(rejected_tid, nullptr));
    }
    EXPECT_EQ(ECANCELED, second_rc);
    EXPECT_EQ(0, unexpected_runs.load(butil::memory_order_relaxed));
    EXPECT_EQ(2u, factory.created.load(butil::memory_order_relaxed));
    EXPECT_EQ(factory.created.load(butil::memory_order_relaxed),
              factory.destroyed.load(butil::memory_order_relaxed));
}

TEST_F(ServerTest, failed_start_destruction_cleans_thread_local_data) {
    CountingTLSDataFactory factory;
    brpc::ServerOptions options;
    options.thread_local_data_factory = &factory;
    options.reserved_thread_local_data = 4;
    brpc::Server listener;
    ASSERT_EQ(0, listener.Start("127.0.0.1:0", nullptr));
    {
        brpc::Server server;
        ASSERT_EQ(-1, server.Start(listener.listen_address(), &options));
        // No successful Start(), Stop() or Join() before destruction.
    }
    EXPECT_EQ(options.reserved_thread_local_data,
              factory.created.load(butil::memory_order_relaxed));
    EXPECT_EQ(factory.created.load(butil::memory_order_relaxed),
              factory.destroyed.load(butil::memory_order_relaxed));
}

static bthread_key_t g_init_child_key = INVALID_BTHREAD_KEY;
static bthread_t g_init_child = INVALID_BTHREAD;

static void* InitChildOutlivingFailedStart(void* arg) {
    // Wait until the failed Start() has returned and the Server is destroyed.
    EXPECT_EQ(0, static_cast<bthread::CountdownEvent*>(arg)->wait());
    // Create a KeyTable that will be returned to the pool on bthread exit.
    EXPECT_EQ(0, bthread_setspecific(g_init_child_key, (void*)1));
    return nullptr;
}

static bool InitFnSpawningChild(void* arg) {
    bthread_attr_t attr;
    // attr.keytable_pool is the server's _keytable_pool.
    EXPECT_EQ(0, bthread_getattr(bthread_self(), &attr));
    return bthread_start_background(&g_init_child, &attr,
                                    InitChildOutlivingFailedStart,
                                    arg) == 0;
}

struct BthreadInitHandoffArgs {
    bthread::CountdownEvent init_entered;
    bthread::CountdownEvent allow_return;
    butil::atomic<bool> start_finished;
    brpc::Server* server;
    brpc::ServerOptions options;
    int start_result;

    BthreadInitHandoffArgs()
        : start_finished(false)
        , server(nullptr)
        , start_result(-1) {}
};

struct ManagedTLSInitArgs {
    ManagedTLSInitArgs()
        : child_start_rc(-1), child_runs(0), calls(0) {}

    int child_start_rc;
    butil::atomic<int> child_runs;
    butil::atomic<int> calls;
};

static bool InitFnRejectingManagedChild(void* arg) {
    ManagedTLSInitArgs* args = static_cast<ManagedTLSInitArgs*>(arg);
    args->calls.fetch_add(1, butil::memory_order_relaxed);
    bthread_attr_t attr;
    EXPECT_EQ(0, bthread_getattr(bthread_self(), &attr));
    bthread_t child_tid = INVALID_BTHREAD;
    args->child_start_rc = bthread_start_background(
        &child_tid, &attr, CountUnexpectedServerTLSTask, &args->child_runs);
    if (args->child_start_rc == 0) {
        EXPECT_EQ(0, bthread_join(child_tid, nullptr));
    }
    return true;
}

static bool InitFnWaitForTest(void* arg) {
    BthreadInitHandoffArgs* args = static_cast<BthreadInitHandoffArgs*>(arg);
    args->init_entered.signal();
    return args->allow_return.wait() == 0;
}

static void* StartServerWithBthreadInit(void* arg) {
    BthreadInitHandoffArgs* args = static_cast<BthreadInitHandoffArgs*>(arg);
    args->start_result = args->server->Start("127.0.0.1:0", &args->options);
    args->start_finished.store(true, butil::memory_order_release);
    return nullptr;
}

// Under TSAN, the barriers deterministically drive the completion and stop
// handoff between BthreadInitEntry and Server::StartInternal.
TEST_F(ServerTest, bthread_init_handoff_is_synchronized) {
    BthreadInitHandoffArgs args;
    brpc::Server server;
    args.server = &server;
    args.options.bthread_init_fn = InitFnWaitForTest;
    args.options.bthread_init_args = &args;
    args.options.bthread_init_count = 1;

    pthread_t tid;
    ASSERT_EQ(0, pthread_create(&tid, nullptr,
                                StartServerWithBthreadInit, &args));
    ASSERT_EQ(0, args.init_entered.wait());
    EXPECT_FALSE(args.start_finished.load(butil::memory_order_acquire));
    args.allow_return.signal();
    ASSERT_EQ(0, pthread_join(tid, nullptr));
    ASSERT_EQ(0, args.start_result);
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

TEST_F(ServerTest, managed_tls_init_rejects_children_and_allows_retry) {
    CountingTLSDataFactory factory;
    ManagedTLSInitArgs init_args;
    brpc::ServerOptions options;
    options.thread_local_data_factory = &factory;
    options.bthread_init_fn = InitFnRejectingManagedChild;
    options.bthread_init_args = &init_args;
    options.bthread_init_count = 1;

    brpc::Server listener;
    ASSERT_EQ(0, listener.Start("127.0.0.1:0", nullptr));
    brpc::Server server;
    ASSERT_EQ(-1, server.Start(listener.listen_address(), &options));
    EXPECT_EQ(ECANCELED, init_args.child_start_rc);
    EXPECT_EQ(0, init_args.child_runs.load(butil::memory_order_relaxed));
    EXPECT_EQ(1, init_args.calls.load(butil::memory_order_relaxed));
    EXPECT_EQ(factory.created.load(butil::memory_order_relaxed),
              factory.destroyed.load(butil::memory_order_relaxed));

    ASSERT_EQ(0, server.Start("127.0.0.1:0", &options));
    EXPECT_EQ(ECANCELED, init_args.child_start_rc);
    EXPECT_EQ(0, init_args.child_runs.load(butil::memory_order_relaxed));
    EXPECT_EQ(2, init_args.calls.load(butil::memory_order_relaxed));
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
    EXPECT_EQ(factory.created.load(butil::memory_order_relaxed),
              factory.destroyed.load(butil::memory_order_relaxed));
}

TEST_F(ServerTest, failed_start_keeps_keytable_pool_for_init_bthreads) {
    ASSERT_EQ(0, bthread_key_create(&g_init_child_key, nullptr));
    brpc::Server listener;
    ASSERT_EQ(0, listener.Start("127.0.0.1:0", nullptr));
    bthread::CountdownEvent server_destroyed;
    brpc::ServerOptions options;
    options.bthread_init_fn = InitFnSpawningChild;
    options.bthread_init_args = &server_destroyed;
    options.bthread_init_count = 1;
    {
        brpc::Server server;
        // Keep signaling and joining the child even if Start() unexpectedly
        // succeeds, so it cannot remain blocked on a destroyed event.
        EXPECT_EQ(-1, server.Start(listener.listen_address(), &options));
    }
    server_destroyed.signal();
    // The child calls return_keytable() on the destroyed (but not deleted)
    // pool. Deleting the pool on the failure path is a use-after-free here
    // (reported by ASan).
    ASSERT_EQ(0, bthread_join(g_init_child, nullptr));
    ASSERT_EQ(0, bthread_key_delete(g_init_child_key));
}

TEST_F(ServerTest, invalid_protocol_in_enabled_protocols) {
    butil::EndPoint ep;
    ASSERT_EQ(0, str2endpoint("127.0.0.1:8613", &ep));
    // The second case has http, so it cannot be rejected by the http/h2
    // requirement of builtin services. The first one has both problems and
    // must report the unknown name, i.e. unknown names are checked first.
    const char* cases[] = {"hehe baidu_std", "http hehe"};
    for (size_t i = 0; i < arraysize(cases); ++i) {
        brpc::Server server;
        brpc::ServerOptions opt;
        opt.enabled_protocols = cases[i];
        LogSinkScope log_scope;
        ASSERT_EQ(-1, server.Start(ep, &opt));
        ASSERT_NE(std::string::npos,
                  log_scope.sink().find("unknown protocols=`hehe '"))
            << cases[i];
        ASSERT_EQ(EINVAL, errno) << cases[i];
        ASSERT_EQ(0u, server._builtin_service_count) << cases[i];
    }
}

class EchoServiceV1 : public v1::EchoService {
public:
    EchoServiceV1() : ncalled(0)
                    , ncalled_echo2(0)
                    , ncalled_echo3(0)
                    , ncalled_echo4(0)
                    , ncalled_echo5(0)
    {}
    virtual ~EchoServiceV1() {}
    virtual void Echo(google::protobuf::RpcController* cntl_base,
                      const v1::EchoRequest* request,
                      v1::EchoResponse* response,
                      google::protobuf::Closure* done) {
        brpc::Controller* cntl = static_cast<brpc::Controller*>(cntl_base);
        brpc::ClosureGuard done_guard(done);
        if (request->has_message()) {
            response->set_message(request->message() + "_v1");
        } else {
            CHECK_EQ(brpc::PROTOCOL_HTTP, cntl->request_protocol());
            cntl->response_attachment() = cntl->request_attachment();
        }
        ncalled.fetch_add(1);
    }
    virtual void Echo2(google::protobuf::RpcController*,
                      const v1::EchoRequest* request,
                      v1::EchoResponse* response,
                      google::protobuf::Closure* done) {
        brpc::ClosureGuard done_guard(done);
        response->set_message(request->message() + "_v1_Echo2");
        ncalled_echo2.fetch_add(1);
    }
    virtual void Echo3(google::protobuf::RpcController*,
                      const v1::EchoRequest* request,
                      v1::EchoResponse* response,
                      google::protobuf::Closure* done) {
        brpc::ClosureGuard done_guard(done);
        response->set_message(request->message() + "_v1_Echo3");
        ncalled_echo3.fetch_add(1);
    }
    virtual void Echo4(google::protobuf::RpcController*,
                      const v1::EchoRequest* request,
                      v1::EchoResponse* response,
                      google::protobuf::Closure* done) {
        brpc::ClosureGuard done_guard(done);
        response->set_message(request->message() + "_v1_Echo4");
        ncalled_echo4.fetch_add(1);
    }
    virtual void Echo5(google::protobuf::RpcController*,
                      const v1::EchoRequest* request,
                      v1::EchoResponse* response,
                      google::protobuf::Closure* done) {
        brpc::ClosureGuard done_guard(done);
        response->set_message(request->message() + "_v1_Echo5");
        ncalled_echo5.fetch_add(1);
    }
    
    butil::atomic<int> ncalled;
    butil::atomic<int> ncalled_echo2;
    butil::atomic<int> ncalled_echo3;
    butil::atomic<int> ncalled_echo4;
    butil::atomic<int> ncalled_echo5;
};

class EchoServiceV2 : public v2::EchoService {
public:
    EchoServiceV2() : ncalled(0) {}
    virtual ~EchoServiceV2() {}
    virtual void Echo(google::protobuf::RpcController*,
                      const v2::EchoRequest* request,
                      v2::EchoResponse* response,
                      google::protobuf::Closure* done) {
        brpc::ClosureGuard done_guard(done);
        response->set_value(request->value() + 1);
        ncalled.fetch_add(1);
    }
    butil::atomic<int> ncalled;
};

class EchoServiceV3 : public v3::EchoService {
public:
    void Echo(::google::protobuf::RpcController*,
              const v3::EchoRequest* request,
              v3::EchoResponse* response,
              ::google::protobuf::Closure* done) override {
        brpc::ClosureGuard done_guard(done);
        ASSERT_EQ(request->message(), EXP_REQUEST);
        response->set_message(EXP_RESPONSE);
    }
};

TEST_F(ServerTest, empty_enabled_protocols) {
    butil::EndPoint ep;
    ASSERT_EQ(0, str2endpoint("127.0.0.1:8613", &ep));
    brpc::Server server;
    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(
                  &echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions opt;
    opt.enabled_protocols = "   ";
    ASSERT_EQ(0, server.Start(ep, &opt));

    brpc::Channel chan;
    brpc::ChannelOptions copt;
    copt.protocol = "baidu_std";
    ASSERT_EQ(0, chan.Init(ep, &copt));
    brpc::Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(EXP_REQUEST);
    test::EchoService_Stub stub(&chan);
    stub.Echo(&cntl, &req, &res, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

// Sends an HTTP request on a raw connection and expects the server to close
// the connection without replying, i.e. http is not served.
static void ExpectHttpNotServed(const butil::EndPoint& ep) {
    butil::fd_guard sockfd(tcp_connect(ep, nullptr));
    ASSERT_GE(sockfd, 0);
    const char request[] = "GET /version HTTP/1.1\r\nHost: localhost\r\n\r\n";
    ASSERT_EQ((ssize_t)strlen(request),
              send(sockfd, request, strlen(request), 0));
    const struct timeval timeout = {1, 0};
    ASSERT_EQ(0, setsockopt(sockfd, SOL_SOCKET, SO_RCVTIMEO,
                            &timeout, sizeof(timeout)));
    char buf[128];
    ssize_t nr;
    do {
        nr = recv(sockfd, buf, sizeof(buf), 0);
    } while (nr < 0 && errno == EINTR);
    ASSERT_EQ(0, nr);
}

TEST_F(ServerTest, only_allow_protocols_in_enabled_protocols) {
    butil::EndPoint ep;
    ASSERT_EQ(0, str2endpoint("127.0.0.1:8613", &ep));
    brpc::Server server;
    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(
                  &echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions opt;
    opt.has_builtin_services = false;
    opt.enabled_protocols = "hulu_pbrpc";
    ASSERT_EQ(0, server.Start(ep, &opt));

    // http is not allowed since it's not in the whitelist.
    ExpectHttpNotServed(ep);

    // Unmatched protocols are not allowed.
    brpc::ChannelOptions copt;
    brpc::Channel chan;
    copt.protocol = "baidu_std";
    ASSERT_EQ(0, chan.Init(ep, &copt));
    test::EchoRequest req;
    test::EchoResponse res;
    brpc::Controller cntl;
    req.set_message(EXP_REQUEST);
    test::EchoService_Stub stub(&chan);
    stub.Echo(&cntl, &req, &res, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_TRUE(cntl.ErrorText().find("Got EOF of ") != std::string::npos);

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

// The whitelist is authoritative: http is not served unless it's listed.
TEST_F(ServerTest, enabled_protocols_without_http_rejects_http) {
    brpc::Server server;
    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(
                  &echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions opt;
    opt.has_builtin_services = false;
    opt.enabled_protocols = "baidu_std";
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));
    const butil::EndPoint ep = server.listen_address();

    // The whitelisted protocol still serves.
    brpc::ChannelOptions copt;
    brpc::Channel chan;
    copt.protocol = "baidu_std";
    ASSERT_EQ(0, chan.Init(ep, &copt));
    test::EchoRequest req;
    test::EchoResponse res;
    brpc::Controller cntl;
    req.set_message(EXP_REQUEST);
    test::EchoService_Stub stub(&chan);
    stub.Echo(&cntl, &req, &res, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    // http is neither served nor able to reach builtin services.
    ExpectHttpNotServed(ep);

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

// Acceptors keep the handlers built from the options of the first Start(), so
// a different whitelist is rejected instead of being silently ignored.
TEST_F(ServerTest, restart_rejects_changed_enabled_protocols) {
    brpc::Server server;
    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(
                  &echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions opt;
    opt.has_builtin_services = false;
    opt.enabled_protocols = "baidu_std";
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());

    opt.enabled_protocols = "hulu_pbrpc";
    {
        LogSinkScope log_scope;
        ASSERT_EQ(-1, server.Start("127.0.0.1:0", &opt));
        ASSERT_NE(std::string::npos,
                  log_scope.sink().find("cannot be changed"));
        ASSERT_NE(std::string::npos, log_scope.sink().find("restore `"));
    }
    ASSERT_EQ(EINVAL, errno);

    // Restarting with the same protocols is still allowed.
    opt.enabled_protocols = "baidu_std";
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());

    // rdma_handshake is always served, so naming it selects the same handlers.
    opt.enabled_protocols = "baidu_std rdma_handshake";
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

// After the first Start() the whitelist cannot be changed, so the diagnostic
// must ask for the original list or a new Server instead of suggesting http.
TEST_F(ServerTest, restart_change_message_does_not_suggest_http) {
    brpc::Server server;
    ASSERT_EQ(0, server.Start("127.0.0.1:0", nullptr));
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());

    brpc::ServerOptions opt;
    opt.enabled_protocols = "baidu_std";
    LogSinkScope log_scope;
    ASSERT_EQ(-1, server.Start("127.0.0.1:0", &opt));
    ASSERT_NE(std::string::npos, log_scope.sink().find("cannot be changed"));
    ASSERT_EQ(std::string::npos, log_scope.sink().find("add `http'"));
}

// http (or h2) in the whitelist keeps builtin services reachable, and naming
// rdma_handshake is allowed since it is a transport level handshake.
TEST_F(ServerTest, enabled_protocols_with_http_serves_builtin_services) {
    struct {
        const char* enabled;
        const char* http_client;
    } cases[] = {
        {"baidu_std http", "http"},
        {"baidu_std http rdma_handshake", "http"},
        {"baidu_std h2", "h2"},
    };
    for (size_t i = 0; i < arraysize(cases); ++i) {
        brpc::Server server;
        EchoServiceImpl echo_svc;
        ASSERT_EQ(0, server.AddService(
                      &echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
        brpc::ServerOptions opt;
        opt.enabled_protocols = cases[i].enabled;
        ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt)) << cases[i].enabled;
        const butil::EndPoint ep = server.listen_address();

        // Builtin services are reachable over the whitelisted http protocol.
        brpc::ChannelOptions copt;
        copt.protocol = cases[i].http_client;
        brpc::Channel http_channel;
        ASSERT_EQ(0, http_channel.Init(ep, &copt));
        brpc::Controller cntl;
        cntl.http_request().uri() = "/version";
        http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cases[i].enabled << ": "
                                    << cntl.ErrorText();

        // baidu_std is whitelisted as well.
        copt.protocol = "baidu_std";
        brpc::Channel chan;
        ASSERT_EQ(0, chan.Init(ep, &copt));
        test::EchoRequest req;
        test::EchoResponse res;
        req.set_message(EXP_REQUEST);
        cntl.Reset();
        test::EchoService_Stub stub(&chan);
        stub.Echo(&cntl, &req, &res, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cases[i].enabled << ": "
                                    << cntl.ErrorText();

        // A protocol left out of the whitelist is refused.
        copt.protocol = "hulu_pbrpc";
        brpc::Channel hulu_channel;
        ASSERT_EQ(0, hulu_channel.Init(ep, &copt));
        cntl.Reset();
        test::EchoService_Stub hulu_stub(&hulu_channel);
        hulu_stub.Echo(&cntl, &req, &res, nullptr);
        ASSERT_TRUE(cntl.Failed()) << cases[i].enabled;
        LOG(INFO) << "Expected error: " << cntl.ErrorText();

        ASSERT_EQ(0, server.Stop(0));
        ASSERT_EQ(0, server.Join());
    }
}

// Builtin services are served through http/h2, so enabling them while a
// whitelist disables both protocols is a misconfiguration.
TEST_F(ServerTest, enabled_protocols_must_include_http_for_builtin_services) {
    brpc::Server server;
    brpc::ServerOptions opt;
    ASSERT_TRUE(opt.has_builtin_services);
    opt.enabled_protocols = "baidu_std";
    ASSERT_EQ(-1, server.Start("127.0.0.1:0", &opt));
}

// A port occupied by another listener makes Start() fail after builtin
// services are registered; the error must not suggest disabling them on this
// Server, which cannot work.
TEST_F(ServerTest, registered_builtin_services_hint_to_use_new_server) {
    butil::fd_guard sockfd(
        butil::tcp_listen(butil::EndPoint(butil::IP_ANY, 0)));
    ASSERT_GE(sockfd, 0);
    butil::EndPoint ep;
    ASSERT_EQ(0, butil::get_local_side(sockfd, &ep));

    brpc::Server server;
    brpc::ServerOptions opt;
    ASSERT_EQ(-1, server.Start(ep, &opt));
    ASSERT_GT(server._builtin_service_count, 0);

    opt.has_builtin_services = false;
    opt.enabled_protocols = "baidu_std";
    LogSinkScope log_scope;
    ASSERT_EQ(-1, server.Start(ep, &opt));
    ASSERT_NE(std::string::npos, log_scope.sink().find("already registered"));
    // Adding http cannot work either, so it must not be suggested.
    ASSERT_EQ(std::string::npos, log_scope.sink().find("add `http'"));
    ASSERT_EQ(EINVAL, errno);
}

class CountingDataFactory : public brpc::DataFactory {
public:
    void* CreateData() const override {
        ++created;
        return new int(0);
    }
    void DestroyData(void* data) const override {
        ++destroyed;
        delete static_cast<int*>(data);
    }
    mutable int created = 0;
    mutable int destroyed = 0;
};

// A rejected ALPN configuration must not create session-local data through the
// caller's factory, otherwise the factory may be destroyed while the Server
// still holds data created by it.
TEST_F(ServerTest, rejected_alpn_creates_no_session_data) {
    CountingDataFactory factory;
    brpc::Server server;
    brpc::ServerOptions opt;
    opt.has_builtin_services = false;
    opt.enabled_protocols = "h2";
    opt.mutable_ssl_options()->alpns = "http,h2";
    opt.session_local_data_factory = &factory;
    opt.reserved_session_local_data = 4;
    ASSERT_EQ(-1, server.Start("127.0.0.1:0", &opt));
    ASSERT_EQ(EINVAL, errno);
    ASSERT_EQ(0, factory.created);
}

// rdma_handshake is served whatever enabled_protocols says, so it may be
// listed in alpns as well. This start fails on the missing certificate, not on
// the protocol whitelist.
TEST_F(ServerTest, alpn_can_name_always_served_rdma_handshake) {
    brpc::Server server;
    brpc::ServerOptions opt;
    opt.has_builtin_services = false;
    opt.enabled_protocols = "baidu_std";
    opt.mutable_ssl_options()->alpns = "rdma_handshake";
    LogSinkScope log_scope;
    ASSERT_EQ(-1, server.Start("127.0.0.1:0", &opt));
    ASSERT_EQ(std::string::npos,
              log_scope.sink().find(
                  "is not in ServerOptions.enabled_protocols"));
    // The ALPN name passed the validation, the start fails on the missing
    // certificate.
    ASSERT_NE(std::string::npos, log_scope.sink().find("default_cert is empty"));
}

// ALPN must not negotiate a protocol whose handler is not installed.
TEST_F(ServerTest, enabled_protocols_must_include_alpn_protocols) {
    brpc::Server server;
    brpc::ServerOptions opt;
    opt.has_builtin_services = false;
    opt.enabled_protocols = "h2";
    opt.mutable_ssl_options()->alpns = "http,h2";
    LogSinkScope log_scope;
    ASSERT_EQ(-1, server.Start("127.0.0.1:0", &opt));
    ASSERT_NE(std::string::npos, log_scope.sink().find(
        "is not in ServerOptions.enabled_protocols"));
    ASSERT_EQ(EINVAL, errno);
}

EchoServiceImpl* g_restful_service_in_init = nullptr;

bool AddRestfulServiceInInit(void* args) {
    brpc::Server* server = static_cast<brpc::Server*>(args);
    return server->AddService(g_restful_service_in_init,
                              brpc::SERVER_DOESNT_OWN_SERVICE,
                              "/echo => Echo") == 0;
}

// bthread_init_fn runs after the user options are validated and may add
// services with restful mappings; such services are rejected because they
// could not be served, and the failing callback fails Start().
TEST_F(ServerTest, restful_service_added_in_init_fn_is_rejected) {
    EchoServiceImpl echo_svc;
    g_restful_service_in_init = &echo_svc;
    brpc::Server server;
    brpc::ServerOptions opt;
    opt.has_builtin_services = false;
    opt.enabled_protocols = "baidu_std";
    opt.bthread_init_fn = AddRestfulServiceInInit;
    opt.bthread_init_args = &server;
    opt.bthread_init_count = 1;
    {
        LogSinkScope log_scope;
        ASSERT_EQ(-1, server.Start("127.0.0.1:0", &opt));
        ASSERT_NE(std::string::npos,
                  log_scope.sink().find("enables neither http nor h2"));
    }
    // The rejected registration is rolled back, so a retry with http enabled
    // can add the same service again.
    ASSERT_EQ(0u, server.service_count());
    opt.enabled_protocols = "baidu_std http";
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));
    ASSERT_EQ(1u, server.service_count());
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

class SessionDataService : public test::EchoService {
public:
    void Echo(google::protobuf::RpcController* cntl_base,
              const test::EchoRequest*,
              test::EchoResponse* response,
              google::protobuf::Closure* done) override {
        brpc::ClosureGuard done_guard(done);
        brpc::Controller* cntl = static_cast<brpc::Controller*>(cntl_base);
        response->set_message(cntl->session_local_data() == nullptr
                                  ? "nullptr" : "data");
    }
};

// A failure of bthread_init_fn happens after session data was reserved through
// the caller's factory, so the data must be destroyed and the pool dropped
// before Start() returns.
TEST_F(ServerTest, failed_init_fn_cleans_reserved_session_data) {
    CountingDataFactory factory;
    EchoServiceImpl echo_svc;
    g_restful_service_in_init = &echo_svc;
    brpc::Server server;
    brpc::ServerOptions opt;
    opt.has_builtin_services = false;
    opt.enabled_protocols = "baidu_std";
    opt.bthread_init_fn = AddRestfulServiceInInit;
    opt.bthread_init_args = &server;
    opt.bthread_init_count = 1;
    opt.session_local_data_factory = &factory;
    opt.reserved_session_local_data = 4;
    ASSERT_EQ(-1, server.Start("127.0.0.1:0", &opt));
    ASSERT_EQ(4, factory.created);
    ASSERT_EQ(4, factory.destroyed);
    ASSERT_TRUE(server._session_local_data_pool == nullptr);

    // Retrying without a factory: session_local_data() must be nullptr instead
    // of being created through the removed factory.
    SessionDataService svc;
    ASSERT_EQ(0, server.AddService(&svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    opt.bthread_init_fn = nullptr;
    opt.bthread_init_args = nullptr;
    opt.bthread_init_count = 0;
    opt.session_local_data_factory = nullptr;
    opt.reserved_session_local_data = 0;
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));

    brpc::ChannelOptions copt;
    copt.protocol = "baidu_std";
    brpc::Channel chan;
    ASSERT_EQ(0, chan.Init(server.listen_address(), &copt));
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(EXP_REQUEST);
    brpc::Controller cntl;
    test::EchoService_Stub stub(&chan);
    stub.Echo(&cntl, &req, &res, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ("nullptr", res.message());

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

TEST_F(ServerTest, enabled_protocols_must_include_http_for_restful_services) {
    brpc::Server server;
    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(&echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE,
                                   "/echo => Echo"));
    brpc::ServerOptions opt;
    opt.has_builtin_services = false;
    opt.enabled_protocols = "baidu_std";
    ASSERT_EQ(-1, server.Start("127.0.0.1:0", &opt));
}

// RemoveService() keeps the (now empty) restful maps, which must not be
// mistaken for restful services still requiring http.
TEST_F(ServerTest, removed_restful_services_do_not_require_http) {
    brpc::Server server;
    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(&echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE,
                                   "*.flv => Echo, /v1/echo => Echo"));
    ASSERT_EQ(0, server.RemoveService(&echo_svc));
    ASSERT_TRUE(server._global_restful_map);
    ASSERT_EQ(0u, server._global_restful_map->size());

    brpc::ServerOptions opt;
    opt.has_builtin_services = false;
    opt.enabled_protocols = "baidu_std";
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

// The validation runs before builtin services are added, so a rejected
// Start() can be retried on the same Server with fixed options.
TEST_F(ServerTest, can_retry_start_after_protocols_rejection) {
    brpc::Server server;
    brpc::ServerOptions opt;
    opt.enabled_protocols = "baidu_std";
    ASSERT_EQ(-1, server.Start("127.0.0.1:0", &opt));
    opt.has_builtin_services = false;
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

// RemoveService() must remove mappings whose path contains '@', otherwise the
// emptied restful map still blocks a pure RPC start.
TEST_F(ServerTest, removed_restful_mapping_with_at_sign_does_not_require_http) {
    brpc::Server server;
    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(&echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE,
                                   "/v1/users/@me => Echo"));
    ASSERT_EQ(0, server.RemoveService(&echo_svc));

    brpc::ServerOptions opt;
    opt.has_builtin_services = false;
    opt.enabled_protocols = "baidu_std";
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

// The root path is stored in the global restful map with a removable key, so
// removing the service allows a pure RPC start afterwards.
TEST_F(ServerTest, removed_root_restful_mapping_does_not_require_http) {
    brpc::Server server;
    EchoServiceImpl echo_svc;
    // The root path is serialized before another path, check that both are
    // removed.
    ASSERT_EQ(0, server.AddService(&echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE,
                                   "/ => Echo, /v1/echo => Echo"));
    ASSERT_EQ(0, server.RemoveService(&echo_svc));

    brpc::ServerOptions opt;
    opt.has_builtin_services = false;
    opt.enabled_protocols = "baidu_std";
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

// ClearServices() must clear the global restful map as well, otherwise the
// emptied server is still treated as having restful services.
TEST_F(ServerTest, cleared_restful_services_do_not_require_http) {
    brpc::Server server;
    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(&echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE,
                                   "*.flv => Echo, /v1/echo => Echo"));
    server.ClearServices();
    ASSERT_FALSE(server._global_restful_map);

    brpc::ServerOptions opt;
    opt.has_builtin_services = false;
    opt.enabled_protocols = "baidu_std";
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

TEST_F(ServerTest, services_in_different_ns) {
    const int port = 9200;
    brpc::Server server1;
    EchoServiceV1 service_v1;
    ASSERT_EQ(0, server1.AddService(&service_v1, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server1.Start(port, nullptr));
    brpc::Channel http_channel;
    brpc::ChannelOptions chan_options;
    chan_options.protocol = "http";
    ASSERT_EQ(0, http_channel.Init("0.0.0.0", port, &chan_options));
    brpc::Controller cntl;
    cntl.http_request().uri() = "/EchoService/Echo";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"foo\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText() << cntl.response_attachment();
    ASSERT_EQ(1, service_v1.ncalled.load());
    cntl.Reset();
    cntl.http_request().uri() = "/v1.EchoService/Echo";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"foo\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText() << cntl.response_attachment();
    ASSERT_EQ(2, service_v1.ncalled.load());
    //Stop the server to add another service.
    server1.Stop(0);
    server1.Join();
    // NOTICE: stopping server now does not trigger HC of the client because
    // the main socket is only SetFailed in RPC route, however the RPC already 
    // ends at this point.
    EchoServiceV2 service_v2;
#ifndef ALLOW_SAME_NAMED_SERVICE_IN_DIFFERENT_NAMESPACE
    ASSERT_EQ(-1, server1.AddService(&service_v2, brpc::SERVER_DOESNT_OWN_SERVICE));
#else
    ASSERT_EQ(0, server1.AddService(&service_v2, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server1.Start(port, nullptr));
    //sleep(3); // wait for HC
    cntl.Reset();
    cntl.http_request().uri() = "/v2.EchoService/Echo";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"value\":33}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText() << cntl.response_attachment();
    ASSERT_EQ(1, service_v2.ncalled.load());
    cntl.Reset();
    cntl.http_request().uri() = "/EchoService/Echo";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"value\":33}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText() << cntl.response_attachment();
    ASSERT_EQ(2, service_v2.ncalled.load());
    server1.Stop(0);
    server1.Join();
#endif
}

TEST_F(ServerTest, various_forms_of_uri_paths) {
    const int port = 9200;
    brpc::Server server1;
    EchoServiceV1 service_v1;
    ASSERT_EQ(0, server1.AddService(&service_v1, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server1.Start(port, nullptr));
    brpc::Channel http_channel;
    brpc::ChannelOptions chan_options;
    chan_options.protocol = "http";
    ASSERT_EQ(0, http_channel.Init("0.0.0.0", port, &chan_options));
    brpc::Controller cntl;
    cntl.http_request().uri() = "/EchoService/Echo";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"foo\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText() << cntl.response_attachment();
    ASSERT_EQ(1, service_v1.ncalled.load());
    
    cntl.Reset();
    cntl.http_request().uri() = "/EchoService///Echo//";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"foo\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(brpc::EHTTP, cntl.ErrorCode());
    LOG(INFO) << "Expected error: " << cntl.ErrorText();
    ASSERT_EQ(1, service_v1.ncalled.load());

    {
        AllowEmptyPathSegmentsScope allow_empty_path_segments;
        cntl.Reset();
        cntl.http_request().uri() = "/EchoService///Echo//";
        cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
        cntl.request_attachment().append("{\"message\":\"foo\"}");
        http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText() << cntl.response_attachment();
        ASSERT_EQ(2, service_v1.ncalled.load());
    }

    cntl.Reset();
    cntl.http_request().uri() = "/EchoService /Echo/";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"foo\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(brpc::EREQUEST, cntl.ErrorCode());
    LOG(INFO) << "Expected error: " << cntl.ErrorText();
    ASSERT_EQ(2, service_v1.ncalled.load());

    // Additional path(stored in unresolved_path) after method is acceptible
    cntl.Reset();
    cntl.http_request().uri() = "/EchoService/Echo/Foo";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"foo\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(3, service_v1.ncalled.load());
    
    //Stop the server.
    server1.Stop(0);
    server1.Join();
}

TEST_F(ServerTest, missing_required_fields) {
    const int port = 9200;
    brpc::Server server1;
    EchoServiceV1 service_v1;
    ASSERT_EQ(0, server1.AddService(&service_v1, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server1.Start(port, nullptr));
    brpc::Channel http_channel;
    brpc::ChannelOptions chan_options;
    chan_options.protocol = "http";
    ASSERT_EQ(0, http_channel.Init("0.0.0.0", port, &chan_options));
    brpc::Controller cntl;
    cntl.http_request().uri() = "/EchoService/Echo";
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(brpc::EHTTP, cntl.ErrorCode());
    LOG(INFO) << cntl.ErrorText();
    ASSERT_EQ(brpc::HTTP_STATUS_BAD_REQUEST, cntl.http_response().status_code());
    ASSERT_EQ(0, service_v1.ncalled.load());

    cntl.Reset();
    cntl.http_request().uri() = "/EchoService/Echo";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(brpc::EHTTP, cntl.ErrorCode());
    ASSERT_EQ(brpc::HTTP_STATUS_BAD_REQUEST, cntl.http_response().status_code());
    ASSERT_EQ(0, service_v1.ncalled.load());

    cntl.Reset();
    cntl.http_request().uri() = "/EchoService/Echo";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message2\":\"foo\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(brpc::EHTTP, cntl.ErrorCode());
    ASSERT_EQ(brpc::HTTP_STATUS_BAD_REQUEST, cntl.http_response().status_code());
    ASSERT_EQ(0, service_v1.ncalled.load());
}

TEST_F(ServerTest, disallow_http_body_to_pb) {
    const int port = 9200;
    brpc::Server server1;
    EchoServiceV1 service_v1;
    brpc::ServiceOptions svc_opt;
    svc_opt.allow_http_body_to_pb = false;
    svc_opt.restful_mappings = "/access_echo1=>Echo";
    ASSERT_EQ(0, server1.AddService(&service_v1, svc_opt));
    ASSERT_EQ(0, server1.Start(port, nullptr));
    brpc::Channel http_channel;
    brpc::ChannelOptions chan_options;
    chan_options.protocol = "http";
    ASSERT_EQ(0, http_channel.Init("0.0.0.0", port, &chan_options));
    brpc::Controller cntl;
    cntl.http_request().uri() = "/access_echo1";
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(brpc::EHTTP, cntl.ErrorCode());
    ASSERT_EQ(brpc::HTTP_STATUS_INTERNAL_SERVER_ERROR,
              cntl.http_response().status_code());
    ASSERT_EQ(1, service_v1.ncalled.load());

    cntl.Reset();
    cntl.http_request().uri() = "/access_echo1";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("heheda");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ("heheda", cntl.response_attachment());
    ASSERT_EQ(2, service_v1.ncalled.load());
}

TEST_F(ServerTest, restful_mapping) {
    const int port = 9200;
    EchoServiceV1 service_v1;
    EchoServiceV2 service_v2;
    
    brpc::Server server1;
    ASSERT_EQ(0u, server1.service_count());
    ASSERT_EQ(0, server1.AddService(
                  &service_v1,
                  brpc::SERVER_DOESNT_OWN_SERVICE,
                  "/v1/echo/ => Echo,"

                  // Map another path to the same method is ok.
                  "/v3/echo => Echo,"

                  // end with wildcard 
                  "/v2/echo/* => Echo,"

                  // single-component path should be OK
                  "/v4_echo => Echo,"

                  // heading slash can be ignored
                  " v5/echo => Echo,"

                  // with or without wildcard can coexist.
                  " /v6/echo => Echo,"
                  " /v6/echo/* => Echo2,"
                  " /v6/abc/*/def => Echo3,"
                  " /v6/echo/*.flv => Echo4,"
                  " /v6/*.flv => Echo5,"
                  " *.flv => Echo,"
                  ));
    ASSERT_EQ(1u, server1.service_count());
    ASSERT_TRUE(server1._global_restful_map);
    ASSERT_EQ(1UL, server1._global_restful_map->size());

    // Disallow duplicated path
    brpc::Server server2;
    ASSERT_EQ(-1, server2.AddService(
                  &service_v1,
                  brpc::SERVER_DOESNT_OWN_SERVICE,
                  "/v1/echo => Echo,"
                  "/v1/echo => Echo"));
    ASSERT_EQ(0u, server2.service_count());
    
    // NOTE: PATH/* and PATH cannot coexist in previous versions, now it's OK.
    brpc::Server server3;
    ASSERT_EQ(0, server3.AddService(
                  &service_v1,
                  brpc::SERVER_DOESNT_OWN_SERVICE,
                  "/v1/echo/* => Echo,"
                  "/v1/echo   => Echo"));
    ASSERT_EQ(1u, server3.service_count());
    
    // Same named services can't be added even with restful mapping
    brpc::Server server4;
    ASSERT_EQ(0, server4.AddService(
                  &service_v1,
                  brpc::SERVER_DOESNT_OWN_SERVICE,
                  "/v1/echo => Echo"));
    ASSERT_EQ(1u, server4.service_count());
    ASSERT_EQ(-1, server4.AddService(
                  &service_v2,
                  brpc::SERVER_DOESNT_OWN_SERVICE,
                  "/v2/echo => Echo"));
    ASSERT_EQ(1u, server4.service_count());

    // Invalid method name.
    brpc::Server server5;
    ASSERT_EQ(-1, server5.AddService(
                  &service_v1,
                  brpc::SERVER_DOESNT_OWN_SERVICE,
                  "/v1/echo => UnexistMethod"));
    ASSERT_EQ(0u, server5.service_count());

    // Invalid path.
    brpc::Server server6;
    ASSERT_EQ(-1, server6.AddService(
                  &service_v1,
                  brpc::SERVER_DOESNT_OWN_SERVICE,
                  "/v1/ echo => Echo"));
    ASSERT_EQ(0u, server6.service_count());

    // Empty path
    brpc::Server server7;
    ASSERT_EQ(-1, server7.AddService(
                  &service_v1,
                  brpc::SERVER_DOESNT_OWN_SERVICE,
                  "  => Echo"));
    ASSERT_EQ(0u, server7.service_count());

    // Disabled pattern "/A*/B => M"
    brpc::Server server8;
    ASSERT_EQ(-1, server8.AddService(
                  &service_v1,
                  brpc::SERVER_DOESNT_OWN_SERVICE,
                  " abc* => Echo"));
    ASSERT_EQ(0u, server8.service_count());
    ASSERT_EQ(-1, server8.AddService(
                  &service_v1,
                  brpc::SERVER_DOESNT_OWN_SERVICE,
                  " abc/def* => Echo"));
    ASSERT_EQ(0u, server8.service_count());

    // More than one wildcard
    brpc::Server server9;
    ASSERT_EQ(-1, server9.AddService(
                  &service_v1,
                  brpc::SERVER_DOESNT_OWN_SERVICE,
                  " /v1/*/* => Echo"));
    ASSERT_EQ(0u, server9.service_count());
    
    // default url access
    brpc::Server server10;
    ASSERT_EQ(0, server10.AddService(
                  &service_v1,
                  brpc::SERVER_DOESNT_OWN_SERVICE,
                  "/v1/echo => Echo",
                  true));
    ASSERT_EQ(1u, server10.service_count());
    ASSERT_FALSE(server10._global_restful_map);

    // Access services
    ASSERT_EQ(0, server1.Start(port, nullptr));
    brpc::Channel http_channel;
    brpc::ChannelOptions chan_options;
    chan_options.protocol = "http";
    ASSERT_EQ(0, http_channel.Init("0.0.0.0", port, &chan_options));

    // reject /EchoService/Echo
    brpc::Controller cntl;
    cntl.http_request().uri() = "/EchoService/Echo";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"foo\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(0, service_v1.ncalled.load());

    // access v1.Echo via /v1/echo.
    cntl.Reset();
    cntl.http_request().uri() = "/v1/echo";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"foo\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(1, service_v1.ncalled.load());
    ASSERT_EQ("{\"message\":\"foo_v1\"}", cntl.response_attachment());

    // access v1.Echo via /v3/echo.
    cntl.Reset();
    cntl.http_request().uri() = "/v3/echo";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"bar\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(2, service_v1.ncalled.load());
    ASSERT_EQ("{\"message\":\"bar_v1\"}", cntl.response_attachment());

    // Heading/trailing spaces are OK, extra slashes are not: //v1/echo and
    // /v1/echo are different paths per RFC 3986, and dispatching both to the
    // same method lets a request slip past a front proxy whose ACL only
    // matches the collapsed form.
    cntl.Reset();
    cntl.http_request().uri() = " //v1///echo////  ";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"hello\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(brpc::EHTTP, cntl.ErrorCode());
    LOG(INFO) << "Expected error: " << cntl.ErrorText();
    ASSERT_EQ(2, service_v1.ncalled.load());

    {
        AllowEmptyPathSegmentsScope allow_empty_path_segments;
        cntl.Reset();
        cntl.http_request().uri() = " //v1///echo////  ";
        cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
        cntl.request_attachment().append("{\"message\":\"hello\"}");
        http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_EQ(3, service_v1.ncalled.load());
        ASSERT_EQ("{\"message\":\"hello_v1\"}", cntl.response_attachment());
    }

    // /v3/echo must be exactly matched.
    cntl.Reset();
    cntl.http_request().uri() = "/v3/echo/anything";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"foo\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(brpc::EHTTP, cntl.ErrorCode());
    LOG(INFO) << "Expected error: " << cntl.ErrorText();
    ASSERT_EQ(3, service_v1.ncalled.load());

    // Access v1.Echo via /v2/echo
    cntl.Reset();
    cntl.http_request().uri() = "/v2/echo";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"hehe\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(4, service_v1.ncalled.load());
    ASSERT_EQ("{\"message\":\"hehe_v1\"}", cntl.response_attachment());
    
    // Access v1.Echo via /v2/echo/anything
    cntl.Reset();
    cntl.http_request().uri() = "/v2/echo/anything";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"good\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(5, service_v1.ncalled.load());
    ASSERT_EQ("{\"message\":\"good_v1\"}", cntl.response_attachment());

    cntl.Reset();
    cntl.http_request().uri() = "/v4_echo";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"hoho\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(6, service_v1.ncalled.load());
    ASSERT_EQ("{\"message\":\"hoho_v1\"}", cntl.response_attachment());

    cntl.Reset();
    cntl.http_request().uri() = "/v5/echo";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"xyz\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(7, service_v1.ncalled.load());
    ASSERT_EQ("{\"message\":\"xyz_v1\"}", cntl.response_attachment());

    cntl.Reset();
    cntl.http_request().uri() = "/v6/echo";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"xyz\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(8, service_v1.ncalled.load());
    ASSERT_EQ("{\"message\":\"xyz_v1\"}", cntl.response_attachment());
    
    cntl.Reset();
    cntl.http_request().uri() = "/v6/echo/test";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"xyz\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(1, service_v1.ncalled_echo2.load());
    ASSERT_EQ("{\"message\":\"xyz_v1_Echo2\"}", cntl.response_attachment());

    cntl.Reset();
    cntl.http_request().uri() = "/v6/abc/heheda/def";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"abc_heheda\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(1, service_v1.ncalled_echo3.load());
    ASSERT_EQ("{\"message\":\"abc_heheda_v1_Echo3\"}", cntl.response_attachment());

    cntl.Reset();
    cntl.http_request().uri() = "/v6/abc/def";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"abc\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(2, service_v1.ncalled_echo3.load());
    ASSERT_EQ("{\"message\":\"abc_v1_Echo3\"}", cntl.response_attachment());

    // Incorrect suffix
    cntl.Reset();
    cntl.http_request().uri() = "/v6/abc/heheda/def2";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"xyz\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(2, service_v1.ncalled_echo3.load());
    
    cntl.Reset();
    cntl.http_request().uri() = "/v6/echo/1.flv";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"1.flv\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ("{\"message\":\"1.flv_v1_Echo4\"}", cntl.response_attachment());
    ASSERT_EQ(1, service_v1.ncalled_echo4.load());

    // A path with empty segments is rejected by default, even when a restful
    // mapping would match the collapsed form: //v6/d.flv and /v6/d.flv are
    // different paths per RFC 3986, and dispatching both to the same method
    // lets a request slip past a front proxy whose ACL only matches the
    // collapsed form.
    cntl.Reset();
    cntl.http_request().uri() = "//v6//d.flv//";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"d.flv\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(brpc::EHTTP, cntl.ErrorCode());
    LOG(INFO) << "Expected error: " << cntl.ErrorText();
    ASSERT_EQ(0, service_v1.ncalled_echo5.load());

    // Ditto for the global restful map.
    cntl.Reset();
    cntl.http_request().uri() = "//d.flv//";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"d.flv\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(brpc::EHTTP, cntl.ErrorCode());
    LOG(INFO) << "Expected error: " << cntl.ErrorText();
    ASSERT_EQ(8, service_v1.ncalled.load());

    {
        AllowEmptyPathSegmentsScope allow_empty_path_segments;
        cntl.Reset();
        cntl.http_request().uri() = "//v6//d.flv//";
        cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
        cntl.request_attachment().append("{\"message\":\"d.flv\"}");
        http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_EQ("{\"message\":\"d.flv_v1_Echo5\"}", cntl.response_attachment());
        ASSERT_EQ(1, service_v1.ncalled_echo5.load());

        // matched the global restful map.
        cntl.Reset();
        cntl.http_request().uri() = "//d.flv//";
        cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
        cntl.request_attachment().append("{\"message\":\"d.flv\"}");
        http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_EQ("{\"message\":\"d.flv_v1\"}", cntl.response_attachment());
        ASSERT_EQ(9, service_v1.ncalled.load());
    }

    cntl.Reset();
    cntl.http_request().uri() = "/v7/e.flv";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"e.flv\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ("{\"message\":\"e.flv_v1\"}", cntl.response_attachment());
    ASSERT_EQ(10, service_v1.ncalled.load());

    cntl.Reset();
    cntl.http_request().uri() = "/v0/f.flv";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"f.flv\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ("{\"message\":\"f.flv_v1\"}", cntl.response_attachment());
    ASSERT_EQ(11, service_v1.ncalled.load());
    
    // matched nothing
    cntl.Reset();
    cntl.http_request().uri() = "/v6/ech/1.ts";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"1.ts\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_TRUE(cntl.Failed());

    //Stop the server.
    server1.Stop(0);
    server1.Join();

    ASSERT_EQ(0, server10.Start(port, nullptr));

    // access v1.Echo via /v1/echo.
    cntl.Reset();
    cntl.http_request().uri() = "/v1/echo";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"foo\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(12, service_v1.ncalled.load());
    ASSERT_EQ("{\"message\":\"foo_v1\"}", cntl.response_attachment());

    // access v1.Echo via default url
    cntl.Reset();
    cntl.http_request().uri() = "/EchoService/Echo";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"foo\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(13, service_v1.ncalled.load());
    ASSERT_EQ("{\"message\":\"foo_v1\"}", cntl.response_attachment());

    server10.Stop(0);
    server10.Join();

    // Removing the service should update _global_restful_map.
    ASSERT_EQ(0, server1.RemoveService(&service_v1));
    ASSERT_EQ(0u, server1.service_count());
    ASSERT_TRUE(server1._global_restful_map); // deleted in dtor.
    ASSERT_EQ(0u, server1._global_restful_map->size());
}

TEST_F(ServerTest, http_error_code) {
    brpc::policy::FLAGS_use_http_error_code = true;

    const int port = 9200;
    // missing_required_fields -> brpc::EREQUEST
    {
        brpc::Server server1;
        EchoServiceV1 service_v1;
        ASSERT_EQ(0, server1.AddService(&service_v1, brpc::SERVER_DOESNT_OWN_SERVICE));
        ASSERT_EQ(0, server1.Start(port, nullptr));

        brpc::Channel http_channel;
        brpc::ChannelOptions chan_options;
        chan_options.protocol = "http";
        ASSERT_EQ(0, http_channel.Init("0.0.0.0", port, &chan_options));
        brpc::Controller cntl;
        cntl.http_request().uri() = "/EchoService/Echo";
        http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_TRUE(cntl.Failed());
        ASSERT_EQ(brpc::EREQUEST, cntl.ErrorCode());
        LOG(INFO) << cntl.ErrorText();
        ASSERT_EQ(brpc::HTTP_STATUS_BAD_REQUEST, cntl.http_response().status_code());
        ASSERT_EQ(0, service_v1.ncalled.load());
    }

    // disallow_http_body_to_pb -> brpc::ERESPONSE
    {
        brpc::Server server1;
        EchoServiceV1 service_v1;
        brpc::ServiceOptions svc_opt;
        svc_opt.allow_http_body_to_pb = false;
        svc_opt.restful_mappings = "/access_echo1=>Echo";
        ASSERT_EQ(0, server1.AddService(&service_v1, svc_opt));
        ASSERT_EQ(0, server1.Start(port, nullptr));
        brpc::Channel http_channel;
        brpc::ChannelOptions chan_options;
        chan_options.protocol = "http";
        ASSERT_EQ(0, http_channel.Init("0.0.0.0", port, &chan_options));
        brpc::Controller cntl;
        cntl.http_request().uri() = "/access_echo1";
        http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_TRUE(cntl.Failed());
        ASSERT_EQ(brpc::ERESPONSE, cntl.ErrorCode());
        ASSERT_EQ(brpc::HTTP_STATUS_INTERNAL_SERVER_ERROR,
            cntl.http_response().status_code());
        ASSERT_EQ(1, service_v1.ncalled.load());
    }

    // restful_mapping -> brpc::ENOMETHOD
    {
        brpc::Server server1;
        EchoServiceV1 service_v1;
        ASSERT_EQ(0u, server1.service_count());
        ASSERT_EQ(0, server1.AddService(
            &service_v1,
            brpc::SERVER_DOESNT_OWN_SERVICE,
            "/v1/echo/ => Echo,"

            // Map another path to the same method is ok.
            "/v3/echo => Echo,"

            // end with wildcard
            "/v2/echo/* => Echo,"

            // single-component path should be OK
            "/v4_echo => Echo,"

            // heading slash can be ignored
            " v5/echo => Echo,"

            // with or without wildcard can coexist.
            " /v6/echo => Echo,"
            " /v6/echo/* => Echo2,"
            " /v6/abc/*/def => Echo3,"
            " /v6/echo/*.flv => Echo4,"
            " /v6/*.flv => Echo5,"
            " *.flv => Echo,"
        ));
        ASSERT_EQ(1u, server1.service_count());
        ASSERT_TRUE(server1._global_restful_map);
        ASSERT_EQ(1UL, server1._global_restful_map->size());

        ASSERT_EQ(0, server1.Start(port, nullptr));
        brpc::Channel http_channel;
        brpc::ChannelOptions chan_options;
        chan_options.protocol = "http";
        ASSERT_EQ(0, http_channel.Init("0.0.0.0", port, &chan_options));
        brpc::Controller cntl;
        cntl.http_request().uri() = "/v3/echo/anything";
        cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
        cntl.request_attachment().append("{\"message\":\"foo\"}");
        http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_TRUE(cntl.Failed());
        ASSERT_EQ(brpc::ENOMETHOD, cntl.ErrorCode());
        LOG(INFO) << "Expected error: " << cntl.ErrorText();
        ASSERT_EQ(0, service_v1.ncalled.load());
    }

    // max_concurrency -> brpc::ELIMIT
    {
        brpc::Server server1;
        EchoServiceImpl service1;
        ASSERT_EQ(0, server1.AddService(&service1, brpc::SERVER_DOESNT_OWN_SERVICE));
        server1.MaxConcurrencyOf("test.EchoService.Echo") = 1;
        ASSERT_EQ(1, server1.MaxConcurrencyOf("test.EchoService.Echo"));
        server1.MaxConcurrencyOf(&service1, "Echo") = 2;
        ASSERT_EQ(2, server1.MaxConcurrencyOf(&service1, "Echo"));

        ASSERT_EQ(0, server1.Start(port, nullptr));
        brpc::Channel http_channel;
        brpc::ChannelOptions chan_options;
        chan_options.protocol = "http";
        ASSERT_EQ(0, http_channel.Init("0.0.0.0", port, &chan_options));

        brpc::Channel normal_channel;
        ASSERT_EQ(0, normal_channel.Init("0.0.0.0", port, nullptr));
        test::EchoService_Stub stub(&normal_channel);

        brpc::Controller cntl1;
        cntl1.http_request().uri() = "/EchoService/Echo";
        cntl1.http_request().set_method(brpc::HTTP_METHOD_POST);
        cntl1.request_attachment().append("{\"message\":\"hello\",\"sleep_us\":100000}");
        http_channel.CallMethod(nullptr, &cntl1, nullptr, nullptr, brpc::DoNothing());

        brpc::Controller cntl2;
        test::EchoRequest req;
        test::EchoResponse res;
        req.set_message("hello");
        req.set_sleep_us(100000);
        stub.Echo(&cntl2, &req, &res, brpc::DoNothing());

        bthread_usleep(20000);
        LOG(INFO) << "Send other requests";

        brpc::Controller cntl3;
        cntl3.http_request().uri() = "/EchoService/Echo";
        cntl3.http_request().set_method(brpc::HTTP_METHOD_POST);
        cntl3.request_attachment().append("{\"message\":\"hello\"}");
        http_channel.CallMethod(nullptr, &cntl3, nullptr, nullptr, nullptr);
        ASSERT_TRUE(cntl3.Failed());
        ASSERT_EQ(brpc::ELIMIT, cntl3.ErrorCode());
        ASSERT_EQ(brpc::HTTP_STATUS_SERVICE_UNAVAILABLE, cntl3.http_response().status_code());

        brpc::Join(cntl1.call_id());
        brpc::Join(cntl2.call_id());
        ASSERT_FALSE(cntl1.Failed()) << cntl1.ErrorText();
        ASSERT_FALSE(cntl2.Failed()) << cntl2.ErrorText();
    }

    brpc::policy::FLAGS_use_http_error_code = false;
}

TEST_F(ServerTest, conflict_name_between_restful_mapping_and_builtin) {
    const int port = 9200;
    EchoServiceV1 service_v1;
    
    brpc::Server server1;
    ASSERT_EQ(0u, server1.service_count());
    ASSERT_EQ(0, server1.AddService(
                  &service_v1,
                  brpc::SERVER_DOESNT_OWN_SERVICE,
                  "/status/hello => Echo"));
    ASSERT_EQ(1u, server1.service_count());
    ASSERT_TRUE(server1._global_restful_map == nullptr);

    ASSERT_EQ(-1, server1.Start(port, nullptr));
}

TEST_F(ServerTest, restful_mapping_is_tried_after_others) {
    const int port = 9200;
    EchoServiceV1 service_v1;
    
    brpc::Server server1;
    ASSERT_EQ(0u, server1.service_count());
    ASSERT_EQ(0, server1.AddService(
                  &service_v1,
                  brpc::SERVER_DOESNT_OWN_SERVICE,
                  "* => Echo"));
    ASSERT_EQ(1u, server1.service_count());
    ASSERT_TRUE(server1._global_restful_map);
    ASSERT_EQ(1UL, server1._global_restful_map->size());

    ASSERT_EQ(0, server1.Start(port, nullptr));
    
    brpc::Channel http_channel;
    brpc::ChannelOptions chan_options;
    chan_options.protocol = "http";
    ASSERT_EQ(0, http_channel.Init("0.0.0.0", port, &chan_options));

    // accessing /status should be OK.
    brpc::Controller cntl;
    cntl.http_request().uri() = "/status";
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_TRUE(cntl.response_attachment().to_string().find(
                  service_v1.GetDescriptor()->full_name()) != std::string::npos)
        << "body=" << cntl.response_attachment();

    // reject /EchoService/Echo
    cntl.Reset();
    cntl.http_request().uri() = "/EchoService/Echo";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"foo\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(0, service_v1.ncalled.load());

    // Hit restful map
    cntl.Reset();
    cntl.http_request().uri() = "/non_exist";
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl.request_attachment().append("{\"message\":\"foo\"}");
    http_channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(1, service_v1.ncalled.load());
    ASSERT_EQ("{\"message\":\"foo_v1\"}", cntl.response_attachment());
;
    //Stop the server.
    server1.Stop(0);
    server1.Join();

    // Removing the service should update _global_restful_map.
    ASSERT_EQ(0, server1.RemoveService(&service_v1));
    ASSERT_EQ(0u, server1.service_count());
    ASSERT_TRUE(server1._global_restful_map); // deleted in dtor.
    ASSERT_EQ(0u, server1._global_restful_map->size());

}

TEST_F(ServerTest, add_remove_service) {
    brpc::Server server;
    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(
        &echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    // Duplicate
    ASSERT_EQ(-1, server.AddService(
        &echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_TRUE(server.FindServiceByName(
        test::EchoService::descriptor()->name()) == &echo_svc);
    ASSERT_TRUE(server.FindServiceByFullName(
        test::EchoService::descriptor()->full_name()) == &echo_svc);
    ASSERT_TRUE(nullptr == server.FindServiceByFullName(
        test::EchoService::descriptor()->name()));

    butil::EndPoint ep;
    ASSERT_EQ(0, str2endpoint("127.0.0.1:8613", &ep));
    ASSERT_EQ(0, server.Start(ep, nullptr));

    ASSERT_EQ(1ul, server.service_count());
    ASSERT_TRUE(server.first_service() == &echo_svc);
    ASSERT_TRUE(server.FindServiceByName(
        test::EchoService::descriptor()->name()) == &echo_svc);
    // Can't add/remove service while running
    ASSERT_EQ(-1, server.AddService(
        &echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(-1, server.RemoveService(&echo_svc));
    
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());

    ASSERT_EQ(0, server.RemoveService(&echo_svc));
    ASSERT_EQ(0ul, server.service_count());
    EchoServiceImpl* svc_on_heap = new EchoServiceImpl();
    ASSERT_EQ(0, server.AddService(svc_on_heap,
                                   brpc::SERVER_OWNS_SERVICE));
    ASSERT_EQ(0, server.RemoveService(svc_on_heap));
    ASSERT_TRUE(g_delete);

    server.ClearServices();
    ASSERT_EQ(0ul, server.service_count());
}

void SendSleepRPC(butil::EndPoint ep, int sleep_ms, bool succ) {
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init(ep, nullptr));

    brpc::Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(EXP_REQUEST);
    if (sleep_ms > 0) {
        req.set_sleep_us(sleep_ms * 1000);
    }
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &req, &res, nullptr);
    if (succ) {
        EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText()
                                    << " latency=" << cntl.latency_us();
    } else {
        EXPECT_TRUE(cntl.Failed());
    }
}

TEST_F(ServerTest, close_idle_connections) {
    butil::EndPoint ep;
    brpc::Server server;
    brpc::ServerOptions opt;
    opt.idle_timeout_sec = 1;
    ASSERT_EQ(0, str2endpoint("127.0.0.1:9776", &ep));
    ASSERT_EQ(0, server.Start(ep, &opt));

    const int cfd = tcp_connect(ep, nullptr);
    ASSERT_GT(cfd, 0);
    usleep(10000);
    brpc::ServerStatistics stat;
    server.GetStat(&stat);
    ASSERT_EQ(1ul, stat.connection_count);

    usleep(2500000);
    server.GetStat(&stat);
    ASSERT_EQ(0ul, stat.connection_count);
}

// Returns a port nothing is listening on, or -1. `ServerOptions.internal_port`
// has to be an explicit number, Server::Start() rejects 0 because it stands
// for an ephemeral port, so ask the system for a free one rather than hardcode
// a port that another test may be listening on.
int PickUnusedPort() {
    butil::fd_guard sockfd(butil::tcp_listen(butil::EndPoint(butil::IP_ANY, 0)));
    if (sockfd < 0) {
        return -1;
    }
    butil::EndPoint point;
    if (butil::get_local_side(sockfd, &point) != 0) {
        return -1;
    }
    return point.port;
}

// Starts `server` on an ephemeral port and fills `options->internal_port` with
// another one. Both are released before Start() binds them and something else
// may take one in between, hence the retries. Returns 0 on success.
int StartWithInternalPort(brpc::Server* server, brpc::ServerOptions* options) {
    for (int i = 0; i < 10; ++i) {
        int internal_port = PickUnusedPort();
        if (internal_port < 0) {
            continue;
        }
        options->internal_port = internal_port;
        if (0 == server->Start("127.0.0.1:0", options)) {
            return 0;
        }
    }
    return -1;
}

static testing::AssertionResult WaitForServerConnections(
    const brpc::Server& server, size_t expected) {
    brpc::ServerStatistics stat;
    const int64_t deadline = butil::gettimeofday_us() + 1000000;
    do {
        server.GetStat(&stat);
        if (stat.connection_count == expected) {
            return testing::AssertionSuccess();
        }
        usleep(1000);
    } while (butil::gettimeofday_us() < deadline);
    return testing::AssertionFailure()
        << "Expected " << expected << " connections, got "
        << stat.connection_count;
}

static void ExpectConnectionClosed(int fd) {
    const struct timeval timeout = {1, 0};
    ASSERT_EQ(0, setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO,
                           &timeout, sizeof(timeout)));
    char response;
    ssize_t nr;
    do {
        nr = recv(fd, &response, sizeof(response), 0);
    } while (nr < 0 && errno == EINTR);
    // Fresh idle clients have sent no data: rejection must close the fd
    // without sending a protocol-specific error or waiting for a request.
    EXPECT_EQ(0, nr);
}

class ConnectionLimitPingHandler : public brpc::RedisCommandHandler {
public:
    brpc::RedisCommandHandlerResult Run(
        brpc::RedisConnContext*, const std::vector<butil::StringPiece>&,
        brpc::RedisReply* output, bool) override {
        output->SetStatus("PONG");
        return brpc::REDIS_CMD_HANDLED;
    }
};

TEST_F(ServerTest, connection_limit_with_mixed_protocols) {
    ConnectionLimitPingHandler ping_handler;
    EchoServiceImpl echo_service;
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(
        &echo_service, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions opt;
    opt.redis_service = new brpc::RedisService;
    opt.redis_service->AddCommandHandler("ping", &ping_handler);
    opt.max_connections = 3;
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));

    // Each protocol uses a separate persistent connection on the same port.
    brpc::ChannelOptions copt;
    copt.connection_type = "single";
    copt.timeout_ms = 1000;
    copt.max_retry = 0;
    copt.connection_group = "connection_limit_rpc";
    brpc::Channel rpc_channel;
    ASSERT_EQ(0, rpc_channel.Init(server.listen_address(), &copt));
    brpc::Controller rpc_cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(EXP_REQUEST);
    test::EchoService_Stub stub(&rpc_channel);
    stub.Echo(&rpc_cntl, &req, &res, nullptr);
    ASSERT_FALSE(rpc_cntl.Failed()) << rpc_cntl.ErrorText();

    copt.protocol = "redis";
    copt.connection_group = "connection_limit_redis";
    brpc::Channel redis_channel;
    ASSERT_EQ(0, redis_channel.Init(server.listen_address(), &copt));
    brpc::RedisRequest redis_req;
    brpc::RedisResponse redis_res;
    brpc::Controller redis_cntl;
    ASSERT_TRUE(redis_req.AddCommand("ping"));
    redis_channel.CallMethod(
        nullptr, &redis_cntl, &redis_req, &redis_res, nullptr);
    ASSERT_FALSE(redis_cntl.Failed()) << redis_cntl.ErrorText();
    ASSERT_EQ(1, redis_res.reply_size());
    ASSERT_STREQ("PONG", redis_res.reply(0).c_str());

    copt.protocol = "http";
    copt.connection_type = "pooled";
    copt.connection_group = "connection_limit_http";
    brpc::Channel http_channel;
    ASSERT_EQ(0, http_channel.Init(server.listen_address(), &copt));
    brpc::Controller http_cntl;
    http_cntl.http_request().uri() = "/status";
    http_channel.CallMethod(nullptr, &http_cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(http_cntl.Failed()) << http_cntl.ErrorText();
    ASSERT_TRUE(WaitForServerConnections(server, 3));

    butil::fd_guard rejected_client(
        tcp_connect(server.listen_address(), nullptr));
    ASSERT_GE(rejected_client, 0);
    ExpectConnectionClosed(rejected_client);
    brpc::ServerStatistics stat;
    server.GetStat(&stat);
    EXPECT_EQ(3ul, stat.connection_count);
    EXPECT_EQ(1ul, stat.rejected_connection_count);

    // Requests on admitted sockets still work when the listener is full.
    rpc_cntl.Reset();
    stub.Echo(&rpc_cntl, &req, &res, nullptr);
    ASSERT_FALSE(rpc_cntl.Failed()) << rpc_cntl.ErrorText();
}

TEST_F(ServerTest, connection_limit_runtime_updates) {
    brpc::Server server;
    EXPECT_EQ(-1, server.SetMaxConnections(1));
    ASSERT_EQ(0, server.Start("127.0.0.1:0", nullptr));
    const butil::EndPoint ep = server.listen_address();
    butil::fd_guard first_client(tcp_connect(ep, nullptr));
    butil::fd_guard second_client(tcp_connect(ep, nullptr));
    ASSERT_GE(first_client, 0);
    ASSERT_GE(second_client, 0);
    ASSERT_TRUE(WaitForServerConnections(server, 2));

    // Enabling a limit must count clients admitted while it was unlimited.
    ASSERT_EQ(0, server.SetMaxConnections(1));
    butil::fd_guard rejected_client(tcp_connect(ep, nullptr));
    ASSERT_GE(rejected_client, 0);
    ExpectConnectionClosed(rejected_client);
    ASSERT_TRUE(WaitForServerConnections(server, 2));

    // A separate Server remains reachable while this public listener is full.
    EchoServiceImpl rpc_service;
    brpc::Server rpc_server;
    ASSERT_EQ(0, rpc_server.AddService(
        &rpc_service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, rpc_server.Start("127.0.0.1:0", nullptr));
    SendSleepRPC(rpc_server.listen_address(), 0, true);

    ASSERT_EQ(0, server.SetMaxConnections(3));
    butil::fd_guard third_client(tcp_connect(ep, nullptr));
    ASSERT_GE(third_client, 0);
    ASSERT_TRUE(WaitForServerConnections(server, 3));

    // Lowering the limit leaves established clients connected, but rejects
    // new clients until the active count drops strictly below the limit.
    ASSERT_EQ(0, server.SetMaxConnections(1));
    ASSERT_TRUE(WaitForServerConnections(server, 3));
    butil::fd_guard lowered_limit_client(tcp_connect(ep, nullptr));
    ASSERT_GE(lowered_limit_client, 0);
    ExpectConnectionClosed(lowered_limit_client);
    first_client.reset(-1);
    second_client.reset(-1);
    ASSERT_TRUE(WaitForServerConnections(server, 1));
    butil::fd_guard at_limit_client(tcp_connect(ep, nullptr));
    ASSERT_GE(at_limit_client, 0);
    ExpectConnectionClosed(at_limit_client);

    third_client.reset(-1);
    ASSERT_TRUE(WaitForServerConnections(server, 0));
    butil::fd_guard recovered_client(tcp_connect(ep, nullptr));
    ASSERT_GE(recovered_client, 0);
    ASSERT_TRUE(WaitForServerConnections(server, 1));

    ASSERT_EQ(0, server.SetMaxConnections(0));
    first_client.reset(tcp_connect(ep, nullptr));
    second_client.reset(tcp_connect(ep, nullptr));
    ASSERT_GE(first_client, 0);
    ASSERT_GE(second_client, 0);
    ASSERT_TRUE(WaitForServerConnections(server, 3));
    brpc::ServerStatistics stat;
    server.GetStat(&stat);
    EXPECT_EQ(3ul, stat.rejected_connection_count);
    EXPECT_EQ(0ul, server.options().max_connections);

    ASSERT_EQ(0, server.Stop(0));
    EXPECT_EQ(-1, server.SetMaxConnections(1));
    ASSERT_EQ(0, server.Join());
    ASSERT_TRUE(WaitForServerConnections(server, 0));
}

TEST_F(ServerTest, connection_limit_keeps_internal_listener_available) {
    brpc::Server server;
    brpc::ServerOptions opt;
    opt.max_connections = 1;
    ASSERT_EQ(0, StartWithInternalPort(&server, &opt));
    butil::fd_guard public_client(
        tcp_connect(server.listen_address(), nullptr));
    ASSERT_GE(public_client, 0);
    ASSERT_TRUE(WaitForServerConnections(server, 1));

    butil::EndPoint internal_ep = server.listen_address();
    internal_ep.port = opt.internal_port;
    butil::fd_guard first_internal(tcp_connect(internal_ep, nullptr));
    butil::fd_guard second_internal(tcp_connect(internal_ep, nullptr));
    ASSERT_GE(first_internal, 0);
    ASSERT_GE(second_internal, 0);
    // GetStat includes both listeners; only the public count is limited.
    ASSERT_TRUE(WaitForServerConnections(server, 3));
    brpc::ChannelOptions copt;
    copt.protocol = "http";
    copt.connection_type = "short";
    copt.timeout_ms = 1000;
    copt.max_retry = 0;
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init(internal_ep, &copt));
    brpc::Controller cntl;
    cntl.http_request().uri() = "/status";
    channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_TRUE(WaitForServerConnections(server, 3));

    butil::fd_guard rejected_client(
        tcp_connect(server.listen_address(), nullptr));
    ASSERT_GE(rejected_client, 0);
    ExpectConnectionClosed(rejected_client);
    brpc::ServerStatistics stat;
    server.GetStat(&stat);
    EXPECT_EQ(3ul, stat.connection_count);
    EXPECT_EQ(1ul, stat.rejected_connection_count);

    // Internal connections must not prevent public connection slot recovery.
    public_client.reset(-1);
    ASSERT_TRUE(WaitForServerConnections(server, 2));
    public_client.reset(tcp_connect(server.listen_address(), nullptr));
    ASSERT_GE(public_client, 0);
    ASSERT_TRUE(WaitForServerConnections(server, 3));
}

TEST_F(ServerTest, connection_limit_is_per_listener) {
    // One business service is shared by two Servers listening on different
    // ports. Each port must have its own limit, count and runtime updates.
    EchoServiceImpl shared_service;
    brpc::Server servers[2];
    for (size_t i = 0; i < 2; ++i) {
        ASSERT_EQ(0, servers[i].AddService(
            &shared_service, brpc::SERVER_DOESNT_OWN_SERVICE));
        brpc::ServerOptions opt;
        opt.max_connections = i + 1;
        ASSERT_EQ(0, servers[i].Start("127.0.0.1:0", &opt));
    }
    butil::fd_guard first_client(
        tcp_connect(servers[0].listen_address(), nullptr));
    ASSERT_GE(first_client, 0);
    ASSERT_TRUE(WaitForServerConnections(servers[0], 1));
    butil::fd_guard second_port_clients[2];
    for (auto& client : second_port_clients) {
        client.reset(tcp_connect(servers[1].listen_address(), nullptr));
        ASSERT_GE(client, 0);
    }
    ASSERT_TRUE(WaitForServerConnections(servers[1], 2));

    for (auto& server : servers) {
        butil::fd_guard rejected_client(
            tcp_connect(server.listen_address(), nullptr));
        ASSERT_GE(rejected_client, 0);
        ExpectConnectionClosed(rejected_client);
        brpc::ServerStatistics stat;
        server.GetStat(&stat);
        EXPECT_EQ(1ul, stat.rejected_connection_count);
    }

    ASSERT_EQ(0, servers[0].SetMaxConnections(2));
    butil::fd_guard extra_client(
        tcp_connect(servers[0].listen_address(), nullptr));
    ASSERT_GE(extra_client, 0);
    ASSERT_TRUE(WaitForServerConnections(servers[0], 2));
    butil::fd_guard still_rejected(
        tcp_connect(servers[1].listen_address(), nullptr));
    ASSERT_GE(still_rejected, 0);
    ExpectConnectionClosed(still_rejected);
    brpc::ServerStatistics stat;
    servers[1].GetStat(&stat);
    EXPECT_EQ(2ul, stat.connection_count);
    EXPECT_EQ(2ul, stat.rejected_connection_count);
}

TEST_F(ServerTest, connection_limit_restarts_with_startup_setting) {
    brpc::Server server;
    brpc::ServerOptions opt;
    opt.max_connections = 1;
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));
    ASSERT_EQ(0, server.SetMaxConnections(0));
    EXPECT_EQ(1ul, server.options().max_connections);
    butil::fd_guard clients[2];
    for (auto& client : clients) {
        client.reset(tcp_connect(server.listen_address(), nullptr));
        ASSERT_GE(client, 0);
    }
    ASSERT_TRUE(WaitForServerConnections(server, 2));
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
    ASSERT_TRUE(WaitForServerConnections(server, 0));

    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));
    clients[0].reset(tcp_connect(server.listen_address(), nullptr));
    ASSERT_GE(clients[0], 0);
    ASSERT_TRUE(WaitForServerConnections(server, 1));
    clients[1].reset(tcp_connect(server.listen_address(), nullptr));
    ASSERT_GE(clients[1], 0);
    ExpectConnectionClosed(clients[1]);
}

TEST_F(ServerTest, connection_limit_rejects_before_tls_handshake) {
    brpc::Server server;
    brpc::ServerOptions opt;
    opt.max_connections = 1;
    opt.force_ssl = true;
    brpc::CertInfo& cert = opt.mutable_ssl_options()->default_cert;
    cert.certificate = "cert1.crt";
    cert.private_key = "cert1.key";
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));

    const butil::EndPoint ep = server.listen_address();
    // An idle TCP socket consumes a slot without initiating a TLS handshake.
    butil::fd_guard first_client(tcp_connect(ep, nullptr));
    ASSERT_GE(first_client, 0);
    ASSERT_TRUE(WaitForServerConnections(server, 1));
    butil::fd_guard rejected_client(tcp_connect(ep, nullptr));
    ASSERT_GE(rejected_client, 0);
    // EOF without a ClientHello verifies rejection before TLS authentication.
    ExpectConnectionClosed(rejected_client);
    brpc::ServerStatistics stat;
    server.GetStat(&stat);
    EXPECT_EQ(1ul, stat.connection_count);
    EXPECT_EQ(1ul, stat.rejected_connection_count);
}

TEST_F(ServerTest, connection_limit_socket_creation_failure) {
    brpc::Server server;
    brpc::ServerOptions opt;
    opt.max_connections = 1;
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));
    brpc::Acceptor* acceptor = server._am;
    ASSERT_TRUE(acceptor->TryAcquireConnectionSlot());

    brpc::SocketOptions socket_opt;
    socket_opt.user = acceptor;
    // Avoid STREAM_FAKE_FD, which is intentionally accepted without an OS fd.
    socket_opt.fd = std::numeric_limits<int>::max() - 1;
    brpc::SocketId id;
    ASSERT_NE(0, brpc::Socket::Create(socket_opt, &id));
    // Socket::Create can call BeforeRecycle on failure. Since the socket was
    // never inserted into the map, the accept loop must still own the slot.
    ASSERT_EQ(1ul, acceptor->ConnectionCount());
    acceptor->ReleaseConnectionSlot();
    butil::fd_guard client(tcp_connect(server.listen_address(), nullptr));
    ASSERT_GE(client, 0);
    ASSERT_TRUE(WaitForServerConnections(server, 1));
}

TEST_F(ServerTest, connection_limit_socket_recycled_before_registration) {
    brpc::Server server;
    brpc::ServerOptions opt;
    opt.max_connections = 1;
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));
    brpc::Acceptor* acceptor = server._am;
    ASSERT_TRUE(acceptor->TryAcquireConnectionSlot());

    brpc::SocketOptions socket_opt;
    socket_opt.user = acceptor;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(socket_opt, &id));
    // Exercise a socket recycled after successful creation, before the accept
    // loop can address it and insert it into the connection map.
    ASSERT_EQ(0, brpc::Socket::SetFailed(id));
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(-1, brpc::Socket::AddressFailedAsWell(id, &socket));
    ASSERT_EQ(1ul, acceptor->ConnectionCount());
    acceptor->ReleaseConnectionSlot();

    butil::fd_guard client(tcp_connect(server.listen_address(), nullptr));
    ASSERT_GE(client, 0);
    ASSERT_TRUE(WaitForServerConnections(server, 1));
}

TEST_F(ServerTest, logoff_and_multiple_start) {
    butil::Timer timer;
    butil::EndPoint ep;
    EchoServiceImpl echo_svc;
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&echo_svc,
                                   brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, str2endpoint("127.0.0.1:9876", &ep));
    
    // Server::Stop(-1)
    {
        ASSERT_EQ(0, server.Start(ep, nullptr));
        bthread_t tid;
        const int64_t old_count = echo_svc.count.load(butil::memory_order_relaxed);
        google::protobuf::Closure* thrd_func = 
            brpc::NewCallback(SendSleepRPC, ep, 100, true);
        EXPECT_EQ(0, bthread_start_background(&tid, nullptr, RunClosure, thrd_func));
        while (echo_svc.count.load(butil::memory_order_relaxed) == old_count) {
            bthread_usleep(1000);
        }
        timer.start();
        ASSERT_EQ(0, server.Stop(-1));
        ASSERT_EQ(0, server.Join());
        timer.stop();
        EXPECT_TRUE(labs(timer.m_elapsed() - 100) < 15) << timer.m_elapsed();
        bthread_join(tid, nullptr);
    }

    // Server::Stop(0)
    {
        ++ep.port;
        ASSERT_EQ(0, server.Start(ep, nullptr));
        bthread_t tid;
        const int64_t old_count = echo_svc.count.load(butil::memory_order_relaxed);
        google::protobuf::Closure* thrd_func = 
            brpc::NewCallback(SendSleepRPC, ep, 100, true);
        EXPECT_EQ(0, bthread_start_background(&tid, nullptr, RunClosure, thrd_func));
        while (echo_svc.count.load(butil::memory_order_relaxed) == old_count) {
            bthread_usleep(1000);
        }
        
        timer.start();
        ASSERT_EQ(0, server.Stop(0));
        ASSERT_EQ(0, server.Join());
        timer.stop();
        // Assertion will fail since EchoServiceImpl::Echo is holding
        // additional reference to the `Socket'
        // EXPECT_TRUE(timer.m_elapsed() < 15) << timer.m_elapsed();
        bthread_join(tid, nullptr);
    }

    // Server::Stop(timeout) where timeout < g_sleep_ms
    {
        ++ep.port;
        ASSERT_EQ(0, server.Start(ep, nullptr));
        bthread_t tid;
        const int64_t old_count = echo_svc.count.load(butil::memory_order_relaxed);
        google::protobuf::Closure* thrd_func = 
            brpc::NewCallback(SendSleepRPC, ep, 100, true);
        EXPECT_EQ(0, bthread_start_background(&tid, nullptr, RunClosure, thrd_func));
        while (echo_svc.count.load(butil::memory_order_relaxed) == old_count) {
            bthread_usleep(1000);
        }

        timer.start();
        ASSERT_EQ(0, server.Stop(50));
        ASSERT_EQ(0, server.Join());
        timer.stop();
        // Assertion will fail since EchoServiceImpl::Echo is holding
        // additional reference to the `Socket'
        // EXPECT_TRUE(labs(timer.m_elapsed() - 50) < 15) << timer.m_elapsed();
        bthread_join(tid, nullptr);
    }
    
    // Server::Stop(timeout) where timeout > g_sleep_ms
    {
        ++ep.port;
        ASSERT_EQ(0, server.Start(ep, nullptr));
        bthread_t tid;
        const int64_t old_count = echo_svc.count.load(butil::memory_order_relaxed);
        google::protobuf::Closure* thrd_func = 
            brpc::NewCallback(SendSleepRPC, ep, 100, true);
        EXPECT_EQ(0, bthread_start_background(&tid, nullptr, RunClosure, thrd_func));
        while (echo_svc.count.load(butil::memory_order_relaxed) == old_count) {
            bthread_usleep(1000);
        }
        timer.start();
        ASSERT_EQ(0, server.Stop(1000));
        ASSERT_EQ(0, server.Join());
        timer.stop();
        EXPECT_TRUE(labs(timer.m_elapsed() - 100) < 15) << timer.m_elapsed();
        bthread_join(tid, nullptr);
    }
}

void SendMultipleRPC(butil::EndPoint ep, int count) {
    brpc::Channel channel;
    EXPECT_EQ(0, channel.Init(ep, nullptr));

    for (int i = 0; i < count; ++i) {
        brpc::Controller cntl;
        test::EchoRequest req;
        test::EchoResponse res;
        req.set_message(EXP_REQUEST);
        test::EchoService_Stub stub(&channel);
        stub.Echo(&cntl, &req, &res, nullptr);
 
        EXPECT_EQ(EXP_RESPONSE, res.message()) << cntl.ErrorText();
    }
}
              
TEST_F(ServerTest, serving_requests) {
    EchoServiceImpl echo_svc;
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&echo_svc,
                                   brpc::SERVER_DOESNT_OWN_SERVICE));
    butil::EndPoint ep;
    ASSERT_EQ(0, str2endpoint("127.0.0.1:8613", &ep));
    ASSERT_EQ(0, server.Start(ep, nullptr));

    const int NUM = 1;
    const int COUNT = 1;
    pthread_t tids[NUM];
    for (int i = 0; i < NUM; ++i) {
        google::protobuf::Closure* thrd_func = 
                brpc::NewCallback(SendMultipleRPC, ep, COUNT);
        EXPECT_EQ(0, pthread_create(&tids[i], nullptr, RunClosure, thrd_func));
    }
    for (int i = 0; i < NUM; ++i) {
        pthread_join(tids[i], nullptr);
    }
    ASSERT_EQ(NUM * COUNT, echo_svc.count.load());
    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

TEST_F(ServerTest, create_pid_file) {
    {
        brpc::Server server;
        server._options.pid_file = "./pid_dir/sub_dir/./.server.pid";
        server.PutPidFileIfNeeded();
        pid_t pid = getpid();
        std::ifstream fin("./pid_dir/sub_dir/.server.pid");
        ASSERT_TRUE(fin.is_open());
        pid_t pid_from_file;
        fin >> pid_from_file;
        ASSERT_EQ(pid, pid_from_file);
    }
    std::ifstream fin("./pid_dir/sub_dir/.server.pid");
    ASSERT_FALSE(fin.is_open());
}

TEST_F(ServerTest, range_start) {
    const int START_PORT = 8713;
    const int END_PORT = 8719;
    butil::fd_guard listen_fds[END_PORT - START_PORT];
    butil::EndPoint point;
    for (int i = START_PORT; i < END_PORT; ++i) {
        point.port = i;
        listen_fds[i - START_PORT].reset(butil::tcp_listen(point));
    }

    brpc::Server server;
    EXPECT_EQ(-1, server.Start("0.0.0.0", brpc::PortRange(START_PORT, END_PORT - 1), nullptr));
    // note: add an extra port after END_PORT to detect the bug that the 
    // probing does not stop at the first valid port(END_PORT).
    EXPECT_EQ(0, server.Start("0.0.0.0", brpc::PortRange(START_PORT, END_PORT + 1/*note*/), nullptr));
    EXPECT_EQ(END_PORT, server.listen_address().port);
}

TEST_F(ServerTest, add_builtin_service) {
    TestAddBuiltinService(brpc::IndexService::descriptor());
    TestAddBuiltinService(brpc::VersionService::descriptor());
    TestAddBuiltinService(brpc::HealthService::descriptor());
    TestAddBuiltinService(brpc::StatusService::descriptor());
    TestAddBuiltinService(brpc::ConnectionsService::descriptor());
    TestAddBuiltinService(brpc::BadMethodService::descriptor());
    TestAddBuiltinService(brpc::ListService::descriptor());
    if (brpc::FLAGS_enable_threads_service) {
        TestAddBuiltinService(brpc::ThreadsService::descriptor());
    }
#if !BRPC_WITH_GLOG
    TestAddBuiltinService(brpc::VLogService::descriptor());
#endif
    TestAddBuiltinService(brpc::FlagsService::descriptor());
    TestAddBuiltinService(brpc::VarsService::descriptor());
    TestAddBuiltinService(brpc::RpczService::descriptor());
    TestAddBuiltinService(brpc::PProfService::descriptor());
    if (brpc::FLAGS_enable_dir_service) {
        TestAddBuiltinService(brpc::DirService::descriptor());
    }
}

// Call the builtin `brpc.version` service through a pb protocol.
void CallVersionByPb(const butil::EndPoint& ep,
                     brpc::ProtocolType protocol,
                     brpc::Controller* cntl) {
    brpc::ChannelOptions copt;
    copt.protocol = protocol;
    copt.max_retry = 0;
    brpc::Channel chan;
    ASSERT_EQ(0, chan.Init(ep, &copt));
    brpc::VersionRequest req;
    brpc::VersionResponse res;
    brpc::version_Stub stub(&chan);
    stub.default_method(cntl, &req, &res, nullptr);
}

// Call the same builtin service the way a browser would.
void CallVersionByHttp(const butil::EndPoint& ep,
                       brpc::Controller* cntl) {
    brpc::ChannelOptions copt;
    copt.protocol = brpc::PROTOCOL_HTTP;
    copt.max_retry = 0;
    brpc::Channel chan;
    ASSERT_EQ(0, chan.Init(ep, &copt));
    cntl->http_request().uri() = "/version";
    chan.CallMethod(nullptr, cntl, nullptr, nullptr, nullptr);
}

// Call an ordinary (non-builtin) service through a pb protocol.
void CallEchoByPb(const butil::EndPoint& ep,
                  brpc::ProtocolType protocol,
                  brpc::Controller* cntl) {
    brpc::ChannelOptions copt;
    copt.protocol = protocol;
    copt.max_retry = 0;
    brpc::Channel chan;
    ASSERT_EQ(0, chan.Init(ep, &copt));
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(EXP_REQUEST);
    test::EchoService_Stub stub(&chan);
    stub.Echo(cntl, &req, &res, nullptr);
}

// Builtin services must be gated by ServerOptions.internal_port no matter
// which protocol carries the request.
TEST_F(ServerTest, builtin_services_are_gated_by_internal_port) {
    const struct {
        brpc::ProtocolType protocol;
        const char* name;
    } cases[] = {
        { brpc::PROTOCOL_BAIDU_STD, "baidu_std" },
        { brpc::PROTOCOL_HULU_PBRPC, "hulu_pbrpc" },
        { brpc::PROTOCOL_SOFA_PBRPC, "sofa_pbrpc" },
    };

    butil::EndPoint ep;
    ASSERT_EQ(0, str2endpoint("127.0.0.1:8613", &ep));
    butil::EndPoint internal_ep;
    ASSERT_EQ(0, str2endpoint("127.0.0.1:8614", &internal_ep));

    brpc::Server server;
    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(&echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions opt;
    opt.internal_port = internal_ep.port;
    ASSERT_EQ(0, server.Start(ep, &opt));
    ASSERT_TRUE(server.options().security_mode());

    for (size_t i = 0; i < arraysize(cases); ++i) {
        // Not reachable from the public port ...
        brpc::Controller cntl;
        CallVersionByPb(ep, cases[i].protocol, &cntl);
        ASSERT_EQ(EPERM, cntl.ErrorCode())
            << cases[i].name << ": " << cntl.ErrorText();

        // ... but reachable from internal_port.
        cntl.Reset();
        CallVersionByPb(internal_ep, cases[i].protocol, &cntl);
        ASSERT_FALSE(cntl.Failed())
            << cases[i].name << ": " << cntl.ErrorText();

        // Ordinary services on the public port are unaffected.
        cntl.Reset();
        CallEchoByPb(ep, cases[i].protocol, &cntl);
        ASSERT_FALSE(cntl.Failed())
            << cases[i].name << ": " << cntl.ErrorText();
    }

    // http was gated before, make sure it stays that way.
    brpc::Controller cntl;
    CallVersionByHttp(ep, &cntl);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(brpc::HTTP_STATUS_FORBIDDEN, cntl.http_response().status_code())
        << cntl.ErrorText();
    cntl.Reset();
    CallVersionByHttp(internal_ep, &cntl);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

// Call the same ordinary service the way a browser would.
void CallEchoByHttp(const butil::EndPoint& ep, brpc::Controller* cntl) {
    brpc::ChannelOptions copt;
    copt.protocol = brpc::PROTOCOL_HTTP;
    copt.max_retry = 0;
    brpc::Channel chan;
    ASSERT_EQ(0, chan.Init(ep, &copt));
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(EXP_REQUEST);
    cntl->http_request().uri() = "/EchoService/Echo";
    cntl->http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl->http_request().set_content_type("application/json");
    chan.CallMethod(nullptr, cntl, &req, &res, nullptr);
}

TEST_F(ServerTest, ordinary_services_are_not_served_on_internal_port) {
    const struct {
        brpc::ProtocolType protocol;
        const char* name;
    } cases[] = {
        { brpc::PROTOCOL_BAIDU_STD, "baidu_std" },
        { brpc::PROTOCOL_HULU_PBRPC, "hulu_pbrpc" },
        { brpc::PROTOCOL_SOFA_PBRPC, "sofa_pbrpc" },
    };

    brpc::Server server;
    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(&echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions opt;
    ASSERT_EQ(0, StartWithInternalPort(&server, &opt));
    butil::EndPoint ep = server.listen_address();
    butil::EndPoint internal_ep(ep.ip, opt.internal_port);

    for (size_t i = 0; i < arraysize(cases); ++i) {
        brpc::Controller cntl;
        CallEchoByPb(internal_ep, cases[i].protocol, &cntl);
        ASSERT_EQ(EPERM, cntl.ErrorCode())
            << cases[i].name << ": " << cntl.ErrorText();

        // The public port is where ordinary services live.
        cntl.Reset();
        CallEchoByPb(ep, cases[i].protocol, &cntl);
        ASSERT_FALSE(cntl.Failed())
            << cases[i].name << ": " << cntl.ErrorText();
    }

    brpc::Controller cntl;
    CallEchoByHttp(internal_ep, &cntl);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(brpc::HTTP_STATUS_FORBIDDEN, cntl.http_response().status_code())
        << cntl.ErrorText();
    cntl.Reset();
    CallEchoByHttp(ep, &cntl);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

// NsheadService is dispatched to without a MethodProperty, the gate has to be
// applied by the protocol itself. The service echoes back what the framework
// decided so that the client can tell an acceptance from a rejection: nshead
// carries no error field.
class EchoNsheadService : public brpc::NsheadService {
public:
    void ProcessNsheadRequest(const brpc::Server&,
                              brpc::Controller* cntl,
                              const brpc::NsheadMessage& request,
                              brpc::NsheadMessage* response,
                              brpc::NsheadClosure* done) override {
        brpc::ClosureGuard done_guard(done);
        if (cntl->Failed()) {
            response->body.append(butil::string_printf("%d", cntl->ErrorCode()));
            return;
        }
        response->body.append(EXP_RESPONSE);
    }
};

// Same gate as ordinary_services_are_not_served_on_internal_port, for the
// protocols that dispatch to a service which is never builtin. Their verify()
// refuses every request when ServerOptions.auth is set, so the connection
// latched by an exempted builtin request is the only way to reach them.
TEST_F(ServerTest, nshead_service_is_not_served_on_internal_port) {
    brpc::Server server;
    brpc::ServerOptions opt;
    opt.nshead_service = new EchoNsheadService;
    ASSERT_EQ(0, StartWithInternalPort(&server, &opt));
    butil::EndPoint ep = server.listen_address();
    butil::EndPoint internal_ep(ep.ip, opt.internal_port);

    brpc::ChannelOptions copt;
    copt.protocol = brpc::PROTOCOL_NSHEAD;
    copt.connection_type = brpc::CONNECTION_TYPE_POOLED;
    copt.max_retry = 0;

    brpc::Channel internal_chan;
    ASSERT_EQ(0, internal_chan.Init(internal_ep, &copt));
    brpc::NsheadMessage req;
    brpc::NsheadMessage res;
    brpc::Controller cntl;
    req.body.append(EXP_REQUEST);
    internal_chan.CallMethod(nullptr, &cntl, &req, &res, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(butil::string_printf("%d", EPERM), res.body.to_string());

    brpc::Channel chan;
    ASSERT_EQ(0, chan.Init(ep, &copt));
    cntl.Reset();
    res.body.clear();
    chan.CallMethod(nullptr, &cntl, &req, &res, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(EXP_RESPONSE, res.body.to_string());

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

// A request whose body is BLOCK_REQUEST holds the concurrency slot until the
// test signals _release, so that the limit can be reached deterministically.
static const char* const BLOCK_REQUEST = "block";

class BlockingNsheadService : public brpc::NsheadService {
public:
    void ProcessNsheadRequest(const brpc::Server&,
                              brpc::Controller* cntl,
                              const brpc::NsheadMessage& request,
                              brpc::NsheadMessage* response,
                              brpc::NsheadClosure* done) override {
        brpc::ClosureGuard done_guard(done);
        if (cntl->Failed()) {
            // nshead carries no error field, echo the code back.
            response->body.append(butil::string_printf("%d", cntl->ErrorCode()));
            return;
        }
        if (request.body.equals(BLOCK_REQUEST)) {
            _entered.signal();
            _release.wait();
        }
        response->body.append(request.body);
    }

    bthread::CountdownEvent _entered{1};
    bthread::CountdownEvent _release{1};
};

// A request rejected by the concurrency limiter of the NsheadService is a
// normal situation instead of an impossible one: it must be failed with
// ELIMIT and reach the user handler (serving it anyway silently disables the
// limit configured by the operator), and the rejected concurrency must be
// counted out so that later requests are not rejected forever.
TEST_F(ServerTest, nshead_service_rejects_request_on_concurrency_limit) {
    brpc::Server server;
    brpc::ServerOptions opt;
    BlockingNsheadService* nshead_service = new BlockingNsheadService;
    opt.nshead_service = nshead_service;
    opt.method_max_concurrency = "1";
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));

    brpc::ChannelOptions copt;
    copt.protocol = brpc::PROTOCOL_NSHEAD;
    copt.connection_type = brpc::CONNECTION_TYPE_POOLED;
    copt.max_retry = 0;
    brpc::Channel chan;
    ASSERT_EQ(0, chan.Init(server.listen_address(), &copt));

    // Take the only slot and hold it.
    brpc::NsheadMessage blocking_req;
    brpc::NsheadMessage blocking_res;
    brpc::Controller blocking_cntl;
    blocking_req.body.append(BLOCK_REQUEST);
    chan.CallMethod(nullptr, &blocking_cntl, &blocking_req,
                    &blocking_res, brpc::DoNothing());
    ASSERT_EQ(0, nshead_service->_entered.wait());

    brpc::NsheadMessage req;
    brpc::NsheadMessage res;
    brpc::Controller cntl;
    req.body.append(EXP_REQUEST);
    chan.CallMethod(nullptr, &cntl, &req, &res, nullptr);

    // Release the slot before checking the result, otherwise failures below
    // would leave the blocking request hanging in the server.
    nshead_service->_release.signal();
    brpc::Join(blocking_cntl.call_id());
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    EXPECT_EQ(butil::string_printf("%d", brpc::ELIMIT), res.body.to_string());
    ASSERT_FALSE(blocking_cntl.Failed()) << blocking_cntl.ErrorText();
    ASSERT_EQ(BLOCK_REQUEST, blocking_res.body.to_string());

    bool accepted = false;
    for (int i = 0; i < 100 && !accepted; ++i) {
        cntl.Reset();
        res.body.clear();
        chan.CallMethod(nullptr, &cntl, &req, &res, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        accepted = res.body.equals(EXP_REQUEST);
        if (!accepted) {
            bthread_usleep(10000);
        }
    }
    ASSERT_TRUE(accepted) << res.body.to_string();

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

// A pb method served through the nshead adaptor is protected by its own
// concurrency limiter, the rejection must be taken as well.
class BlockingEchoService : public test::EchoService {
public:
    void Echo(google::protobuf::RpcController*,
              const test::EchoRequest* request,
              test::EchoResponse* response,
              google::protobuf::Closure* done) override {
        brpc::ClosureGuard done_guard(done);
        if (request->message() == BLOCK_REQUEST) {
            _entered.signal();
            _release.wait();
        }
        response->set_message(request->message());
    }

    bthread::CountdownEvent _entered{1};
    bthread::CountdownEvent _release{1};
};

// Same as nshead_service_rejects_request_on_concurrency_limit, for a pb service
// serving through the nshead adaptor: the limit is checked against the method.
TEST_F(ServerTest, nshead_adaptor_rejects_request_on_method_concurrency_limit) {
    brpc::Server server;
    BlockingEchoService service;
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions opt;
    opt.nshead_service = new brpc::policy::PublicPbrpcServiceAdaptor;
    opt.method_max_concurrency = "1";
    ASSERT_EQ(0, server.Start("127.0.0.1:0", &opt));

    brpc::ChannelOptions copt;
    copt.protocol = "public_pbrpc";
    copt.connection_type = brpc::CONNECTION_TYPE_POOLED;
    copt.max_retry = 0;
    brpc::Channel chan;
    ASSERT_EQ(0, chan.Init(server.listen_address(), &copt));
    test::EchoService_Stub stub(&chan);

    // Take the only slot and hold it.
    test::EchoRequest blocking_req;
    test::EchoResponse blocking_res;
    brpc::Controller blocking_cntl;
    blocking_req.set_message(BLOCK_REQUEST);
    stub.Echo(&blocking_cntl, &blocking_req, &blocking_res, brpc::DoNothing());
    ASSERT_EQ(0, service._entered.wait());

    test::EchoRequest req;
    test::EchoResponse res;
    brpc::Controller cntl;
    req.set_message(EXP_REQUEST);
    stub.Echo(&cntl, &req, &res, nullptr);

    // Release the slot before checking the result, otherwise failures below
    // would leave the blocking request hanging in the server.
    service._release.signal();
    brpc::Join(blocking_cntl.call_id());
    ASSERT_EQ(brpc::ELIMIT, cntl.ErrorCode()) << cntl.ErrorText();
    ASSERT_FALSE(blocking_cntl.Failed()) << blocking_cntl.ErrorText();
    ASSERT_EQ(BLOCK_REQUEST, blocking_res.message());

    // The slot is released, requests are no longer rejected. The response
    // reaches the client before the pb method recycles the concurrency, hence
    // the retry.
    bool accepted = false;
    for (int i = 0; i < 100 && !accepted; ++i) {
        cntl.Reset();
        res.Clear();
        stub.Echo(&cntl, &req, &res, nullptr);
        accepted = !cntl.Failed();
        if (!accepted) {
            bthread_usleep(10000);
        }
    }
    ASSERT_TRUE(accepted) << cntl.ErrorText();
    ASSERT_EQ(EXP_REQUEST, res.message());

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

// A service-name-only URL is dispatched to the builtin BadMethodService which
// lists the methods of the service.
void CallServiceWithoutMethodByHttp(const butil::EndPoint& ep,
                                    brpc::Controller* cntl) {
    brpc::ChannelOptions copt;
    copt.protocol = brpc::PROTOCOL_HTTP;
    copt.max_retry = 0;
    brpc::Channel chan;
    ASSERT_EQ(0, chan.Init(ep, &copt));
    cntl->http_request().uri() = "/EchoService";
    chan.CallMethod(nullptr, cntl, nullptr, nullptr, nullptr);
}

// Ask for the builtin BadMethodService on purpose, which a pb client can do
// since the service is registered like any other builtin service.
void CallBadMethodByPb(const butil::EndPoint& ep,
                       brpc::ProtocolType protocol,
                       brpc::Controller* cntl) {
    brpc::ChannelOptions copt;
    copt.protocol = protocol;
    copt.max_retry = 0;
    brpc::Channel chan;
    ASSERT_EQ(0, chan.Init(ep, &copt));
    brpc::BadMethodRequest req;
    brpc::BadMethodResponse res;
    req.set_service_name("EchoService");
    brpc::badmethod_Stub stub(&chan);
    stub.no_method(cntl, &req, &res, nullptr);
}

// BadMethodService is builtin as well and it lists the methods of a service,
// so it must not be reachable from the public port in security mode. The http
// fallback to BadMethodService is an exception: it must keep reporting the
// missing method name, only without listing the methods.
TEST_F(ServerTest, bad_method_does_not_leak_methods_in_security_mode) {
    brpc::Server server;
    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(&echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions opt;
    ASSERT_EQ(0, StartWithInternalPort(&server, &opt));
    ASSERT_TRUE(server.options().security_mode());
    butil::EndPoint ep = server.listen_address();
    butil::EndPoint internal_ep(ep.ip, opt.internal_port);

    const struct {
        brpc::ProtocolType protocol;
        const char* name;
    } cases[] = {
        { brpc::PROTOCOL_BAIDU_STD, "baidu_std" },
        { brpc::PROTOCOL_HULU_PBRPC, "hulu_pbrpc" },
        { brpc::PROTOCOL_SOFA_PBRPC, "sofa_pbrpc" },
    };
    for (size_t i = 0; i < arraysize(cases); ++i) {
        brpc::Controller cntl;
        CallBadMethodByPb(ep, cases[i].protocol, &cntl);
        ASSERT_EQ(EPERM, cntl.ErrorCode())
            << cases[i].name << ": " << cntl.ErrorText();
        ASSERT_EQ(std::string::npos, cntl.ErrorText().find("Available methods"))
            << cases[i].name << ": " << cntl.ErrorText();

        cntl.Reset();
        CallBadMethodByPb(internal_ep, cases[i].protocol, &cntl);
        ASSERT_EQ(brpc::ENOMETHOD, cntl.ErrorCode())
            << cases[i].name << ": " << cntl.ErrorText();
        ASSERT_NE(std::string::npos, cntl.ErrorText().find("Available methods"))
            << cases[i].name << ": " << cntl.ErrorText();
    }

    // http still tells that the method name is missing, but without listing
    // the methods of the service.
    brpc::Controller cntl;
    CallServiceWithoutMethodByHttp(ep, &cntl);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(brpc::HTTP_STATUS_NOT_FOUND, cntl.http_response().status_code())
        << cntl.ErrorText();
    ASSERT_NE(std::string::npos, cntl.ErrorText().find("Missing method name"))
        << cntl.ErrorText();
    ASSERT_EQ(std::string::npos, cntl.ErrorText().find("Available methods"))
        << cntl.ErrorText();

    cntl.Reset();
    CallServiceWithoutMethodByHttp(internal_ep, &cntl);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(brpc::HTTP_STATUS_NOT_FOUND, cntl.http_response().status_code())
        << cntl.ErrorText();
    ASSERT_NE(std::string::npos, cntl.ErrorText().find("Available methods"))
        << cntl.ErrorText();

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

// Without internal_port the server is not in security mode and builtin
// services stay reachable from the only port, which is the default behavior.
TEST_F(ServerTest, builtin_services_are_open_without_internal_port) {
    brpc::Server server;
    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(&echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start("127.0.0.1:0", nullptr));
    ASSERT_FALSE(server.options().security_mode());
    butil::EndPoint ep = server.listen_address();

    brpc::Controller cntl;
    CallVersionByPb(ep, brpc::PROTOCOL_BAIDU_STD, &cntl);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    cntl.Reset();
    CallVersionByHttp(ep, &cntl);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

TEST_F(ServerTest, base64_to_string) {
    // We test two cases as following. If these two tests can be passed, we
    // can prove that the pb_bytes_to_base64 flag is working in both client side
    // and server side.
    // 1. Client sets pb_bytes_to_base64 and server also sets pb_bytes_to_base64
    // 2. Client sets pb_bytes_to_base64, but server doesn't set pb_bytes_to_base64
    for (int i = 0; i < 2; ++i) {
        brpc::Server server;
        EchoServiceImpl echo_svc;
        brpc::ServiceOptions service_opt;
        service_opt.pb_bytes_to_base64 = (i == 0);
        ASSERT_EQ(0, server.AddService(&echo_svc,
                                       service_opt));
        ASSERT_EQ(0, server.Start(8613, nullptr));

        brpc::Channel chan;
        brpc::ChannelOptions opt;
        opt.protocol = brpc::PROTOCOL_HTTP;
        ASSERT_EQ(0, chan.Init("localhost:8613", &opt));
        brpc::Controller cntl;
        cntl.http_request().uri() = "/EchoService/BytesEcho" +
                butil::string_printf("%d", i + 1);
        cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
        cntl.http_request().set_content_type("application/json");
        cntl.set_pb_bytes_to_base64(true);
        test::BytesRequest req;
        test::BytesResponse res;
        req.set_databytes(EXP_REQUEST);
        chan.CallMethod(nullptr, &cntl, &req, &res, nullptr);
        EXPECT_FALSE(cntl.Failed());
        EXPECT_EQ(EXP_REQUEST, res.databytes());
        server.Stop(0);
        server.Join();
    }
}

TEST_F(ServerTest, single_repeated_to_array) {
    for (int i = 0; i < 2; ++i) {
        brpc::Server server;
        EchoServiceImpl echo_svc;
        brpc::ServiceOptions service_opt;
        service_opt.pb_single_repeated_to_array = (i == 0);

        ASSERT_EQ(0, server.AddService(&echo_svc, service_opt));
        ASSERT_EQ(0, server.Start(8613, nullptr));

        for (int j = 0; j < 2; ++j) {
            brpc::Channel chan;
            brpc::ChannelOptions opt;
            opt.protocol = brpc::PROTOCOL_HTTP;
            ASSERT_EQ(0, chan.Init("localhost:8613", &opt));
            brpc::Controller cntl;
            cntl.http_request().uri() = "/EchoService/ComboEcho";
            cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
            cntl.http_request().set_content_type("application/json");
            cntl.set_pb_single_repeated_to_array(j == 0);
            test::ComboRequest req;
            req.add_requests()->set_message("foo");
            req.add_requests()->set_message("bar");

            test::ComboResponse res;
            chan.CallMethod(nullptr, &cntl, &req, &res, nullptr);
            if (i == j) {
                EXPECT_FALSE(cntl.Failed());
                EXPECT_EQ(res.responses_size(), req.requests_size());
                for (int k = 0; k < req.requests_size(); ++k) {
                    EXPECT_EQ(req.requests(k).message(), res.responses(k).message());
                }
            } else {
                EXPECT_TRUE(cntl.Failed());
            }
        }

        server.Stop(0);
        server.Join();
    }
}

TEST_F(ServerTest, too_big_message) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_max_body_size = 1024;
    EchoServiceImpl echo_svc;
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&echo_svc,
                                   brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(0, nullptr));

#if !BRPC_WITH_GLOG
    logging::StringSink log_str;
    logging::LogSink* old_sink = logging::SetLogSink(&log_str);
#endif

    brpc::Channel chan;
    ASSERT_EQ(0, chan.Init(server.listen_address(), nullptr));
    brpc::Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.mutable_message()->resize(brpc::FLAGS_max_body_size + 1);
    test::EchoService_Stub stub(&chan);
    stub.Echo(&cntl, &req, &res, nullptr);
    EXPECT_TRUE(cntl.Failed());

#if !BRPC_WITH_GLOG
    ASSERT_EQ(&log_str, logging::SetLogSink(old_sink));
    std::ostringstream expected_log;
    expected_log << " is bigger than " << brpc::FLAGS_max_body_size
                 << " bytes, the connection will be closed."
                    " Set max_body_size to allow bigger messages";
    ASSERT_NE(std::string::npos, log_str.find(expected_log.str()));
#endif

    server.Stop(0);
    server.Join();
}

TEST_F(ServerTest, max_concurrency) {
    const int port = 9200;
    brpc::Server server1;
    EchoServiceImpl service1;
    ASSERT_EQ(0, server1.AddService(&service1, brpc::SERVER_DOESNT_OWN_SERVICE));
    server1.MaxConcurrencyOf("test.EchoService.Echo") = 1;
    ASSERT_EQ(1, server1.MaxConcurrencyOf("test.EchoService.Echo"));
    server1.MaxConcurrencyOf(&service1, "Echo") = 2;
    ASSERT_EQ(2, server1.MaxConcurrencyOf(&service1, "Echo")); 

    ASSERT_EQ(0, server1.Start(port, nullptr));
    brpc::Channel http_channel;
    brpc::ChannelOptions chan_options;
    chan_options.protocol = "http";
    ASSERT_EQ(0, http_channel.Init("0.0.0.0", port, &chan_options));
    
    brpc::Channel normal_channel;
    ASSERT_EQ(0, normal_channel.Init("0.0.0.0", port, nullptr));
    test::EchoService_Stub stub(&normal_channel);

    brpc::Controller cntl1;
    cntl1.http_request().uri() = "/EchoService/Echo";
    cntl1.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl1.request_attachment().append("{\"message\":\"hello\",\"sleep_us\":100000}");
    http_channel.CallMethod(nullptr, &cntl1, nullptr, nullptr, brpc::DoNothing());

    brpc::Controller cntl2;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message("hello");
    req.set_sleep_us(100000);
    stub.Echo(&cntl2, &req, &res, brpc::DoNothing());

    bthread_usleep(20000);
    LOG(INFO) << "Send other requests";
    
    brpc::Controller cntl3;
    cntl3.http_request().uri() = "/EchoService/Echo";
    cntl3.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl3.request_attachment().append("{\"message\":\"hello\"}");
    http_channel.CallMethod(nullptr, &cntl3, nullptr, nullptr, nullptr);
    ASSERT_TRUE(cntl3.Failed());
    ASSERT_EQ(brpc::EHTTP, cntl3.ErrorCode());
    ASSERT_EQ(brpc::HTTP_STATUS_SERVICE_UNAVAILABLE, cntl3.http_response().status_code());

    brpc::Controller cntl4;
    req.clear_sleep_us();
    stub.Echo(&cntl4, &req, nullptr, nullptr);
    ASSERT_TRUE(cntl4.Failed());
    ASSERT_EQ(brpc::ELIMIT, cntl4.ErrorCode());
    
    brpc::Join(cntl1.call_id());
    brpc::Join(cntl2.call_id());
    ASSERT_FALSE(cntl1.Failed()) << cntl1.ErrorText();
    ASSERT_FALSE(cntl2.Failed()) << cntl2.ErrorText();

    cntl3.Reset();
    cntl3.http_request().uri() = "/EchoService/Echo";
    cntl3.http_request().set_method(brpc::HTTP_METHOD_POST);
    cntl3.request_attachment().append("{\"message\":\"hello\"}");
    http_channel.CallMethod(nullptr, &cntl3, nullptr, nullptr, nullptr);
    ASSERT_FALSE(cntl3.Failed()) << cntl3.ErrorText();

    cntl4.Reset();
    stub.Echo(&cntl4, &req, nullptr, nullptr);
    ASSERT_FALSE(cntl4.Failed()) << cntl4.ErrorText();
}

TEST_F(ServerTest, user_fields) {
    const int port = 9200;
    brpc::Server server;
    EchoServiceImpl service;
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(port, nullptr));

    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init("0.0.0.0", port, nullptr));
    test::EchoService_Stub stub(&channel);

    brpc::Controller cntl;
    cntl.request_user_fields()->insert(EXP_USER_FIELD_KEY, EXP_USER_FIELD_VALUE);
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message("hello");
    stub.Echo(&cntl, &req, &res, nullptr);

    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_TRUE(cntl.has_response_user_fields());
    ASSERT_TRUE(!cntl.response_user_fields()->empty());
    std::string* val = cntl.response_user_fields()->seek(EXP_USER_FIELD_KEY);
    ASSERT_TRUE(val != nullptr);
    ASSERT_EQ(*val, EXP_USER_FIELD_VALUE);
}

class BaiduMasterServiceImpl : public brpc::BaiduMasterService {
public:
    void ProcessRpcRequest(brpc::Controller* cntl,
                           const brpc::SerializedRequest* request,
                           brpc::SerializedResponse* response,
                           ::google::protobuf::Closure* done) override {
        // This object helps you to call done->Run() in RAII style. If you need
        // to process the request asynchronously, pass done_guard.release().
        brpc::ClosureGuard done_guard(done);
        ASSERT_NE(nullptr, cntl->sampled_request());
        ASSERT_TRUE(cntl->sampled_request()->meta.has_service_name());
        ASSERT_EQ(test::EchoService::descriptor()->full_name(),
                  cntl->sampled_request()->meta.service_name());
        ASSERT_TRUE(cntl->sampled_request()->meta.has_method_name());
        ASSERT_EQ("Echo", cntl->sampled_request()->meta.method_name());
        brpc::ContentType content_type = cntl->request_content_type();
        brpc::CompressType compress_type = cntl->request_compress_type();
        brpc::ChecksumType checksum_type = cntl->request_checksum_type();

        test::EchoRequest echo_request;
        test::EchoResponse echo_response;
        ASSERT_TRUE(brpc::policy::DeserializeRpcMessage(
            request->serialized_data(), *cntl, content_type, compress_type,
            checksum_type, &echo_request));
        ASSERT_EQ(EXP_REQUEST, echo_request.message());
        ASSERT_EQ(EXP_REQUEST, cntl->request_attachment().to_string());

        content_type = (brpc::ContentType)_content_type_index;
        compress_type = (brpc::CompressType)_compress_type_index;
        ++_compress_type_index;
        if (_compress_type_index == brpc::COMPRESS_TYPE_LZ4) {
            ++_compress_type_index;
        }
        if (_compress_type_index > brpc::CompressType_MAX) {
            _compress_type_index = brpc::CompressType_MIN;

            ++_content_type_index;
            if (_content_type_index > brpc::ContentType_MAX) {
                _content_type_index = brpc::ContentType_MIN;
            }
        }

        cntl->set_response_content_type(content_type);
        cntl->set_response_compress_type(compress_type);
        cntl->set_response_checksum_type(checksum_type);
        cntl->response_attachment().append(EXP_RESPONSE);
        echo_response.set_message(EXP_RESPONSE);
        ASSERT_TRUE(brpc::policy::SerializeRpcMessage(
            echo_response, *cntl, content_type, compress_type, checksum_type,
            &response->serialized_data()));
    }
private:
    int _content_type_index = brpc::ContentType_MIN;
    int _compress_type_index = brpc::CompressType_MIN;
};

void TestBaiduMasterService(brpc::Channel& channel, brpc::CompressType compress_type) {
    brpc::Controller cntl;
    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(EXP_REQUEST);
    cntl.request_attachment().append(EXP_REQUEST);
    cntl.set_request_compress_type(compress_type);
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &req, &res, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(EXP_RESPONSE, res.message());
    ASSERT_EQ(EXP_RESPONSE, cntl.response_attachment().to_string());
}

TEST_F(ServerTest, baidu_master_service) {
    butil::EndPoint ep;
    ASSERT_EQ(0, str2endpoint("127.0.0.1:8613", &ep));
    brpc::Server server;
    EchoServiceImpl service;
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions server_options;
    server_options.baidu_master_service = new BaiduMasterServiceImpl;
    ASSERT_EQ(0, server.Start(ep, &server_options));

    brpc::Channel channel;
    brpc::ChannelOptions channel_options;
    channel_options.protocol = "baidu_std";
    ASSERT_EQ(0, channel.Init(ep, &channel_options));

    for (int i = 0; i < 10; ++i) {
        TestBaiduMasterService(channel, brpc::COMPRESS_TYPE_ZLIB);
        TestBaiduMasterService(channel, brpc::COMPRESS_TYPE_GZIP);
        TestBaiduMasterService(channel, brpc::COMPRESS_TYPE_SNAPPY);
        TestBaiduMasterService(channel, brpc::COMPRESS_TYPE_NONE);
    }

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

class HttpMasterServiceImpl : public test::HealthCheckTestService {
public:
    void default_method(google::protobuf::RpcController* cntl_base,
                        const test::HealthCheckRequest*,
                        test::HealthCheckResponse*,
                        google::protobuf::Closure* done) override {
        brpc::ClosureGuard done_guard(done);
        brpc::Controller* cntl = static_cast<brpc::Controller*>(cntl_base);
        cntl->response_attachment().append(EXP_RESPONSE);
    }
};

// http_master_service answers every URL and carries the payload in the
// attachments rather than in pb messages.
void CallEchoByHttpWithoutPb(const butil::EndPoint& ep, brpc::Controller* cntl) {
    brpc::ChannelOptions copt;
    copt.protocol = brpc::PROTOCOL_HTTP;
    copt.max_retry = 0;
    brpc::Channel chan;
    ASSERT_EQ(0, chan.Init(ep, &copt));
    cntl->http_request().uri() = "/EchoService/Echo";
    chan.CallMethod(nullptr, cntl, nullptr, nullptr, nullptr);
}

TEST_F(ServerTest, enabled_protocols_must_include_http_for_http_master_service) {
    brpc::Server server;
    brpc::ServerOptions opt;
    opt.has_builtin_services = false;
    opt.http_master_service = new HttpMasterServiceImpl;
    opt.enabled_protocols = "baidu_std";
    ASSERT_EQ(-1, server.Start("127.0.0.1:0", &opt));
    // The rejected Start() did not adopt the pointer, the caller still owns it.
    delete opt.http_master_service;
}

TEST_F(ServerTest, master_services_are_not_served_on_internal_port) {
    brpc::Server server;
    EchoServiceImpl echo_svc;
    ASSERT_EQ(0, server.AddService(&echo_svc, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions opt;
    opt.baidu_master_service = new BaiduMasterServiceImpl;
    opt.http_master_service = new HttpMasterServiceImpl;
    ASSERT_EQ(0, StartWithInternalPort(&server, &opt));
    butil::EndPoint ep = server.listen_address();
    butil::EndPoint internal_ep(ep.ip, opt.internal_port);

    // The master services answer on the public port.
    brpc::ChannelOptions copt;
    copt.protocol = brpc::PROTOCOL_BAIDU_STD;
    copt.max_retry = 0;
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init(ep, &copt));
    TestBaiduMasterService(channel, brpc::COMPRESS_TYPE_NONE);

    brpc::Controller cntl;
    CallEchoByHttpWithoutPb(ep, &cntl);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    ASSERT_EQ(EXP_RESPONSE, cntl.response_attachment().to_string());

    // Not on internal_port though, where the request falls back to the normal
    // resolution and EchoService is rejected as any other ordinary service.
    cntl.Reset();
    CallEchoByPb(internal_ep, brpc::PROTOCOL_BAIDU_STD, &cntl);
    ASSERT_EQ(EPERM, cntl.ErrorCode()) << cntl.ErrorText();

    cntl.Reset();
    CallEchoByHttpWithoutPb(internal_ep, &cntl);
    ASSERT_TRUE(cntl.Failed());
    ASSERT_EQ(brpc::HTTP_STATUS_FORBIDDEN, cntl.http_response().status_code())
        << cntl.ErrorText();

    // The builtin services are still served there, which is what the port is
    // for. Rejecting the master service outright would have hidden them.
    cntl.Reset();
    CallVersionByPb(internal_ep, brpc::PROTOCOL_BAIDU_STD, &cntl);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    cntl.Reset();
    CallVersionByHttp(internal_ep, &cntl);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    // The requests above did not go through the master service and their
    // messages must not have been recycled as if they did, otherwise the pool
    // of the master service is left with objects of another type in it.
    for (int i = 0; i < 10; ++i) {
        TestBaiduMasterService(channel, brpc::COMPRESS_TYPE_NONE);
    }

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

TEST_F(ServerTest, replay_hulu_and_sofa_request_bodies) {
    EchoServiceImpl service;
    brpc::Server server;
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start("127.0.0.1:0", nullptr));

    const auto* method = service.GetDescriptor()->FindMethodByName("Echo");
    ASSERT_NE(nullptr, method);
    test::EchoRequest request;
    request.set_message(EXP_REQUEST);
    for (auto protocol : {brpc::PROTOCOL_HULU_PBRPC, brpc::PROTOCOL_SOFA_PBRPC}) {
        brpc::ChannelOptions options;
        options.protocol = protocol;
        brpc::Channel channel;
        ASSERT_EQ(0, channel.Init(server.listen_address(), &options));
        for (auto compression : {brpc::COMPRESS_TYPE_NONE, brpc::COMPRESS_TYPE_GZIP}) {
            SCOPED_TRACE(::testing::Message() << "protocol=" << protocol
                                              << " compression=" << compression);
            brpc::SerializedRequest recorded;
            ASSERT_TRUE(brpc::SerializeAsCompressedData(
                request, &recorded.serialized_data(), compression));
            brpc::Controller cntl;
            auto* sample = new brpc::SampledRequest;
            cntl.reset_sampled_request(sample);
            sample->meta.set_protocol_type(protocol);
            sample->meta.set_compress_type(compression);
            if (protocol == brpc::PROTOCOL_HULU_PBRPC) {
                sample->meta.set_service_name(method->service()->name());
                sample->meta.set_method_index(method->index());
            } else {
                sample->meta.set_method_name(method->full_name());
            }
            test::EchoResponse response;
            channel.CallMethod(nullptr, &cntl, &recorded, &response, nullptr);
            EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
            EXPECT_EQ(EXP_RESPONSE, response.message());
        }
    }
}

void TestGenericCall(brpc::Channel& channel, brpc::ContentType content_type,
                     brpc::CompressType compress_type,
                     brpc::ChecksumType checksum_type) {
    LOG(INFO) << "TestGenericCall: content_type=" << content_type
              << ", compress_type=" << compress_type
              << ", checksum_type=" << checksum_type;
    test::EchoRequest request;
    test::EchoResponse response;
    request.set_message(EXP_REQUEST);

    brpc::SerializedResponse serialized_response;
    brpc::SerializedRequest serialized_request;

    brpc::Controller cntl;
    cntl.set_request_content_type(content_type);
    cntl.set_request_compress_type(compress_type);
    cntl.set_request_checksum_type(checksum_type);
    cntl.request_attachment().append(EXP_REQUEST);

    std::string error;
    ASSERT_TRUE(brpc::policy::SerializeRpcMessage(
        request, cntl, content_type, compress_type, checksum_type,
        &serialized_request.serialized_data()));
    auto sampled_request = new (std::nothrow) brpc::SampledRequest();
    sampled_request->meta.set_service_name(
        test::EchoService::descriptor()->full_name());
    sampled_request->meta.set_method_name(
        test::EchoService::descriptor()->FindMethodByName("Echo")->name());
    cntl.reset_sampled_request(sampled_request);

    channel.CallMethod(nullptr, &cntl, &serialized_request, &serialized_response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();

    ASSERT_TRUE(brpc::policy::DeserializeRpcMessage(
        serialized_response.serialized_data(), cntl,
        cntl.response_content_type(), cntl.response_compress_type(),
        cntl.response_checksum_type(), &response));
    ASSERT_EQ(EXP_RESPONSE, response.message());
    ASSERT_EQ(EXP_RESPONSE, cntl.response_attachment().to_string());
}

TEST_F(ServerTest, generic_call) {
    butil::EndPoint ep;
    ASSERT_EQ(0, str2endpoint("127.0.0.1:8613", &ep));
    brpc::Server server;
    EchoServiceImpl service;
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions server_options;
    server_options.baidu_master_service = new BaiduMasterServiceImpl;
    ASSERT_EQ(0, server.Start(ep, &server_options));

    brpc::Channel channel;
    brpc::ChannelOptions channel_options;
    channel_options.protocol = "baidu_std";
    ASSERT_EQ(0, channel.Init(ep, &channel_options));

    TestGenericCall(channel, brpc::CONTENT_TYPE_PB, brpc::COMPRESS_TYPE_ZLIB,
                    brpc::CHECKSUM_TYPE_CRC32C);
    TestGenericCall(channel, brpc::CONTENT_TYPE_PB, brpc::COMPRESS_TYPE_GZIP,
                    brpc::CHECKSUM_TYPE_CRC32C);
    TestGenericCall(channel, brpc::CONTENT_TYPE_PB, brpc::COMPRESS_TYPE_SNAPPY,
                    brpc::CHECKSUM_TYPE_NONE);
    TestGenericCall(channel, brpc::CONTENT_TYPE_PB, brpc::COMPRESS_TYPE_NONE,
                    brpc::CHECKSUM_TYPE_NONE);

    TestGenericCall(channel, brpc::CONTENT_TYPE_JSON, brpc::COMPRESS_TYPE_ZLIB,
                    brpc::CHECKSUM_TYPE_CRC32C);
    TestGenericCall(channel, brpc::CONTENT_TYPE_JSON, brpc::COMPRESS_TYPE_GZIP,
                    brpc::CHECKSUM_TYPE_CRC32C);
    TestGenericCall(channel, brpc::CONTENT_TYPE_JSON,
                    brpc::COMPRESS_TYPE_SNAPPY, brpc::CHECKSUM_TYPE_NONE);
    TestGenericCall(channel, brpc::CONTENT_TYPE_JSON, brpc::COMPRESS_TYPE_NONE,
                    brpc::CHECKSUM_TYPE_NONE);

    TestGenericCall(channel, brpc::CONTENT_TYPE_PROTO_JSON,
                    brpc::COMPRESS_TYPE_ZLIB, brpc::CHECKSUM_TYPE_CRC32C);
    TestGenericCall(channel, brpc::CONTENT_TYPE_PROTO_JSON,
                    brpc::COMPRESS_TYPE_GZIP, brpc::CHECKSUM_TYPE_CRC32C);
    TestGenericCall(channel, brpc::CONTENT_TYPE_PROTO_JSON,
                    brpc::COMPRESS_TYPE_SNAPPY, brpc::CHECKSUM_TYPE_NONE);
    TestGenericCall(channel, brpc::CONTENT_TYPE_PROTO_JSON,
                    brpc::COMPRESS_TYPE_NONE, brpc::CHECKSUM_TYPE_NONE);

    TestGenericCall(channel, brpc::CONTENT_TYPE_PROTO_TEXT,
                    brpc::COMPRESS_TYPE_ZLIB, brpc::CHECKSUM_TYPE_CRC32C);
    TestGenericCall(channel, brpc::CONTENT_TYPE_PROTO_TEXT,
                    brpc::COMPRESS_TYPE_GZIP, brpc::CHECKSUM_TYPE_CRC32C);
    TestGenericCall(channel, brpc::CONTENT_TYPE_PROTO_TEXT,
                    brpc::COMPRESS_TYPE_SNAPPY, brpc::CHECKSUM_TYPE_NONE);
    TestGenericCall(channel, brpc::CONTENT_TYPE_PROTO_TEXT,
                    brpc::COMPRESS_TYPE_NONE, brpc::CHECKSUM_TYPE_NONE);

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

struct DefaultRpcPBMessages : public brpc::RpcPBMessages {
    DefaultRpcPBMessages() : request(nullptr), response(nullptr) {}
    ::google::protobuf::Message* Request() override { return request; }
    ::google::protobuf::Message* Response() override { return response; }

    ::google::protobuf::Message* request;
    ::google::protobuf::Message* response;
};

class TestRpcPBMessageFactory : public brpc::RpcPBMessageFactory {
public:
    brpc::RpcPBMessages* Get(const google::protobuf::Service& service,
                             const google::protobuf::MethodDescriptor& method) override {
        auto messages = butil::get_object<DefaultRpcPBMessages>();
        auto request = butil::get_object<v1::EchoRequest>();
        auto response = butil::get_object<v1::EchoResponse>();
        request->clear_message();
        response->clear_message();
        messages->request = request;
        messages->response = response;
        return messages;
    }

    void Return(brpc::RpcPBMessages* messages) override {
        auto test_messages = static_cast<DefaultRpcPBMessages*>(messages);
        butil::return_object(static_cast<v1::EchoRequest*>(test_messages->request));
        butil::return_object(static_cast<v1::EchoResponse*>(test_messages->response));
        test_messages->request = nullptr;
        test_messages->response = nullptr;
        butil::return_object(test_messages);
    }
};

TEST_F(ServerTest, rpc_pb_message_factory) {
    butil::EndPoint ep;
    ASSERT_EQ(0, str2endpoint("127.0.0.1:8613", &ep));
    brpc::Server server;
    EchoServiceV1 service;
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions opt;
    opt.rpc_pb_message_factory = new TestRpcPBMessageFactory;
    ASSERT_EQ(0, server.Start(ep, &opt));

    brpc::Channel baidu_chan;
    brpc::ChannelOptions baidu_copt;
    baidu_copt.protocol = "baidu_std";
    ASSERT_EQ(0, baidu_chan.Init(ep, &baidu_copt));
    for (int i = 0; i < 1000; ++i) {
        brpc::Controller cntl;
        v1::EchoRequest req;
        v1::EchoResponse res;
        req.set_message(EXP_REQUEST);
        v1::EchoService_Stub stub(&baidu_chan);
        stub.Echo(&cntl, &req, &res, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_EQ(EXP_REQUEST + "_v1", res.message());
    }

    brpc::Channel http_chan;
    brpc::ChannelOptions http_copt;
    http_copt.protocol = "http";
    ASSERT_EQ(0, http_chan.Init(ep, &http_copt));
    for (int i = 0; i < 1000; ++i) {
        brpc::Controller cntl;
        cntl.request_attachment().append(
            butil::string_printf(R"({"message":"%s"})", EXP_REQUEST.c_str()));
        v1::EchoService_Stub stub(&http_chan);
        stub.Echo(&cntl, nullptr, nullptr, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_EQ(butil::string_printf(R"({"message":"%s_v1"})", EXP_REQUEST.c_str()),
                  cntl.response_attachment().to_string());
    }

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

TEST_F(ServerTest, arena_rpc_pb_message_factory) {
    butil::EndPoint ep;
    ASSERT_EQ(0, str2endpoint("127.0.0.1:8613", &ep));
    brpc::Server server;
    EchoServiceV3 service;
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions opt;
    opt.rpc_pb_message_factory = brpc::GetArenaRpcPBMessageFactory();
    ASSERT_EQ(0, server.Start(ep, &opt));

    brpc::Channel baidu_chan;
    brpc::ChannelOptions baidu_copt;
    baidu_copt.protocol = "baidu_std";
    ASSERT_EQ(0, baidu_chan.Init(ep, &baidu_copt));
    for (int i = 0; i < 1000; ++i) {
        brpc::Controller cntl;
        v3::EchoRequest req;
        v3::EchoResponse res;
        req.set_message(EXP_REQUEST);
        v3::EchoService_Stub stub(&baidu_chan);
        stub.Echo(&cntl, &req, &res, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_EQ(EXP_RESPONSE, res.message());
    }

    brpc::Channel http_chan;
    brpc::ChannelOptions http_copt;
    http_copt.protocol = "http";
    ASSERT_EQ(0, http_chan.Init(ep, &http_copt));
    for (int i = 0; i < 1000; ++i) {
        brpc::Controller cntl;
        cntl.request_attachment().append(
            butil::string_printf(R"({"message":"%s"})", EXP_REQUEST.c_str()));
        v3::EchoService_Stub stub(&http_chan);
        stub.Echo(&cntl, nullptr, nullptr, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        ASSERT_EQ(butil::string_printf(R"({"message":"%s"})", EXP_RESPONSE.c_str()),
            cntl.response_attachment().to_string());
    }

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

void TestBaiduStdAuth(const butil::EndPoint& ep,
    brpc::Controller& cntl,
    int error_code, bool failed) {
    brpc::Channel chan;
    brpc::ChannelOptions copt;
    copt.max_retry = 0;
    copt.protocol = "baidu_std";
    ASSERT_EQ(0, chan.Init(ep, &copt));

    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(EXP_REQUEST);
    test::EchoService_Stub stub(&chan);
    stub.Echo(&cntl, &req, &res, nullptr);
    ASSERT_EQ(cntl.Failed(), failed) << cntl.ErrorText();
    ASSERT_EQ(cntl.ErrorCode(), error_code);
}

void TestHttpAuth(const butil::EndPoint& ep,
                  brpc::Controller& cntl,
                  int status_code, bool failed) {
    brpc::Channel chan;
    brpc::ChannelOptions copt;
    copt.max_retry = 0;
    copt.protocol = "http";
    ASSERT_EQ(0, chan.Init(ep, &copt));

    cntl.http_request().uri() = "/EchoService/Echo";
    cntl.request_attachment().append(R"({"message": "hello"})");
    cntl.http_request().set_method(brpc::HTTP_METHOD_POST);
    test::EchoService_Stub stub(&chan);
    chan.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
    ASSERT_EQ(cntl.Failed(), failed) << cntl.ErrorText();
    ASSERT_EQ(cntl.http_response().status_code(), status_code);
}

TEST_F(ServerTest, auth) {
    butil::EndPoint ep;
    ASSERT_EQ(0, str2endpoint("127.0.0.1:8613", &ep));
    brpc::Server server;
    EchoServiceImpl service;
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    MyAuthenticator auth;
    brpc::ServerOptions opt;
    opt.auth = &auth;
    ASSERT_EQ(0, server.Start(ep, &opt));

    brpc::Controller cntl;
    TestBaiduStdAuth(ep, cntl, 0, false);

    g_verify_success = false;
    cntl.Reset();
    TestBaiduStdAuth(ep, cntl, brpc::ERPCAUTH, true);
    ASSERT_NE(cntl.ErrorText().find(g_unauthorized_error_text), std::string::npos);

    cntl.Reset();
    TestHttpAuth(ep, cntl, brpc::HTTP_STATUS_FORBIDDEN, true);
    ASSERT_NE(cntl.response_attachment().to_string().find(g_unauthorized_error_text),
              std::string::npos);

    g_verify_success = true;
    cntl.Reset();
    cntl.http_request().SetHeader("Authorization", "123");
    TestHttpAuth(ep, cntl, brpc::HTTP_STATUS_OK, false);

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

void TestClientHost(const butil::EndPoint& ep,
                  brpc::Controller& cntl,
                  int error_code, bool failed,
                  brpc::ChannelOptions& copt) {
    brpc::Channel chan;
    copt.max_retry = 0;
    ASSERT_EQ(0, chan.Init(ep, &copt));

    test::EchoRequest req;
    test::EchoResponse res;
    req.set_message(EXP_REQUEST);
    test::EchoService_Stub stub(&chan);
    stub.Echo(&cntl, &req, &res, nullptr);
    ASSERT_EQ(cntl.Failed(), failed) << cntl.ErrorText();
    ASSERT_EQ(cntl.ErrorCode(), error_code);
}

TEST_F(ServerTest, bind_client_host_and_network_device) {
    butil::EndPoint ep;
    ASSERT_EQ(0, str2endpoint("127.0.0.1:8613", &ep));
    brpc::Server server;
    EchoServiceImpl service;
    ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
    brpc::ServerOptions opt;
    ASSERT_EQ(0, server.Start(ep, &opt));

    brpc::Controller cntl;
    brpc::ChannelOptions copt;
    copt.client_host = "localhost";
    copt.device_name = "lo";
    std::vector<brpc::ConnectionType> connection_types = {
        brpc::CONNECTION_TYPE_SINGLE,
        brpc::CONNECTION_TYPE_POOLED,
        brpc::CONNECTION_TYPE_SHORT
    };
    for (auto connect_type : connection_types) {
        copt.connection_type = connect_type;
        TestClientHost(ep, cntl, 0, false, copt);
        cntl.Reset();
    }

    ASSERT_EQ(0, server.Stop(0));
    ASSERT_EQ(0, server.Join());
}

} //namespace
