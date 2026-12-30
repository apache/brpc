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

#include <sys/types.h>
#include <sys/socket.h>
#include <poll.h>
#include <unistd.h>
#include <fcntl.h>  // F_GETFD
#include <algorithm>
#include <thread>
#include <vector>
#include <gtest/gtest.h>
#include <gflags/gflags.h>
#include "gperftools_helper.h"
#include "butil/time.h"
#include "butil/macros.h"
#include "butil/fd_utility.h"
#include "butil/posix/eintr_wrapper.h"
#include "butil/debug/leak_annotations.h"
#include "butil/memory/scope_guard.h"
#include "butil/files/scoped_temp_dir.h"
#include <butil/fd_guard.h>
#include "bthread/countdown_event.h"
#include "bthread/unstable.h"
#include "bthread/task_control.h"
#include "brpc/socket.h"
#include "brpc/describable.h"
#include "brpc/errno.pb.h"
#include "brpc/acceptor.h"
#include "brpc/policy/hulu_pbrpc_protocol.h"
#include "brpc/policy/most_common_message.h"
#include "brpc/policy/http_rpc_protocol.h"
#include "brpc/server.h"
#include "brpc/details/server_private_accessor.h"
#include "brpc/channel.h"
#include "brpc/controller.h"
#include "brpc/tcp_transport.h"
#include "health_check.pb.h"
#if defined(OS_MACOSX)
#include <sys/event.h>
#endif
#include <netinet/tcp.h>

#define CONNECT_IN_KEEPWRITE 1;

namespace bthread {
extern TaskControl* g_task_control;
}

namespace brpc {
DECLARE_int32(health_check_interval);
DECLARE_bool(socket_keepalive);
DECLARE_int32(socket_keepalive_idle_s);
DECLARE_int32(socket_keepalive_interval_s);
DECLARE_int32(socket_keepalive_count);
DECLARE_int32(socket_recv_buffer_size);
DECLARE_int32(socket_send_buffer_size);
DECLARE_int64(socket_max_unwritten_bytes);
DECLARE_int32(socket_tcp_user_timeout_ms);
}

void EchoProcessHuluRequest(brpc::InputMessageBase* msg_base);

int main(int argc, char* argv[]) {
    testing::InitGoogleTest(&argc, argv);
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true);
    brpc::Protocol dummy_protocol = 
                             { brpc::policy::ParseHuluMessage,
                               brpc::SerializeRequestDefault, 
                               brpc::policy::PackHuluRequest,
                               EchoProcessHuluRequest, EchoProcessHuluRequest,
                               nullptr, nullptr, nullptr,
                               brpc::CONNECTION_TYPE_ALL, "dummy_hulu" };
    // Private protocols must not reuse builtin IDs (30 is fb_rpc); use the
    // last slot of the protocol table.
    EXPECT_EQ(0,  RegisterProtocol((brpc::ProtocolType)127, dummy_protocol));
    return RUN_ALL_TESTS();
}

struct WaitData {
    bthread_id_t id;
    int error_code;
    std::string error_text;

    WaitData() : id(INVALID_BTHREAD_ID), error_code(0) {}
};
int OnWaitIdReset(bthread_id_t id, void* data, int error_code,
                  const std::string& error_text) {
    static_cast<WaitData*>(data)->id = id;
    static_cast<WaitData*>(data)->error_code = error_code;
    static_cast<WaitData*>(data)->error_text = error_text;
    return bthread_id_unlock_and_destroy(id);
}

class SocketTest : public ::testing::Test{
protected:
    SocketTest(){
    };
    virtual ~SocketTest(){};
    virtual void SetUp() {
    };
    virtual void TearDown() {
    };
};

// A failed object must survive OnCreated until Create has captured its ID.
struct CreateRaceContext {
    brpc::VRefId original = brpc::INVALID_VREF_ID;
    brpc::VRefId replacement = brpc::INVALID_VREF_ID;
    int nested_create_rc = -1;
    int recycles = 0;
    int recycles_in_callback = -1;
};

class CreateRaceObject : public brpc::VersionedRefWithId<CreateRaceObject> {
public:
    explicit CreateRaceObject(Forbidden f) : VersionedRefWithId(f) {}

    int OnCreated(CreateRaceContext* ctx) {
        _ctx = ctx;
        if (ctx != nullptr) {
            ctx->original = id();
            SetFailed();
            ctx->nested_create_rc = Create(&ctx->replacement, nullptr);
            ctx->recycles_in_callback = ctx->recycles;
        }
        return 0;
    }

    void BeforeRecycled() {
        if (_ctx != nullptr) {
            ++_ctx->recycles;
        }
    }

private:
    CreateRaceContext* _ctx = nullptr;
};

TEST_F(SocketTest, create_keeps_reference_until_id_is_returned) {
    CreateRaceContext ctx;
    brpc::VRefId returned = brpc::INVALID_VREF_ID;
    ASSERT_EQ(0, CreateRaceObject::Create(&returned, &ctx));
    ASSERT_EQ(0, ctx.nested_create_rc);
    EXPECT_EQ(ctx.original, returned);
    EXPECT_NE(ctx.replacement, returned);
    EXPECT_EQ(0, ctx.recycles_in_callback);
    EXPECT_EQ(1, ctx.recycles);
    EXPECT_EQ(0, CreateRaceObject::SetFailedById(ctx.replacement));
}

TEST_F(SocketTest, create_transfers_reference_when_failed_in_on_created) {
    CreateRaceContext ctx;
    brpc::VRefId id;
    brpc::VersionedRefWithIdUniquePtr<CreateRaceObject> ptr;
    ASSERT_EQ(0, CreateRaceObject::Create(&id, &ptr, &ctx));
    EXPECT_EQ(0, CreateRaceObject::SetFailedById(ctx.replacement));
    ASSERT_TRUE(ptr);
    EXPECT_EQ(id, ptr->id());
    EXPECT_TRUE(ptr->Failed());
    EXPECT_EQ(0, ctx.recycles);
    ptr.reset();
    EXPECT_EQ(1, ctx.recycles);
}

brpc::Socket* global_sock = nullptr;

class CheckRecycle : public brpc::SocketUser {
    void BeforeRecycle(brpc::Socket* s) {
        ASSERT_TRUE(global_sock);
        ASSERT_EQ(global_sock, s);
        global_sock = nullptr;
        delete this;
    }
};

// A failed client Socket may be recycled asynchronously after the test
// releases its reference.
void WaitForClosedFd(int fd) {
    for (int i = 0; i < 100 && fcntl(fd, F_GETFD) != -1; ++i) {
        bthread_usleep(10000);
    }
    ASSERT_EQ(-1, fcntl(fd, F_GETFD));
    ASSERT_EQ(EBADF, errno);
}

// Never hardcode a port in tests: it may be taken by another process or by
// another test in this binary, making the test fail for unrelated reasons.
// Listen on port 0 and ask the kernel which port it picked instead.
void ListenOnFreePort(butil::EndPoint* point, butil::fd_guard* listening_fd) {
    ASSERT_EQ(0, str2endpoint("127.0.0.1:0", point));
    listening_fd->reset(tcp_listen(*point));
    ASSERT_GT(*listening_fd, 0) << berror();
    ASSERT_EQ(0, butil::get_local_side(*listening_fd, point));
}

// Returns an EndPoint that nobody is listening on, for tests expecting
// ECONNREFUSED or starting to listen later on. The port is allocated by the
// kernel and released before returning.
void PickUnusedEndPoint(butil::EndPoint* point) {
    butil::fd_guard listening_fd;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(point, &listening_fd));
}

class BlockingAcceptor : public brpc::Acceptor {
public:
    void BeforeRecycle(brpc::Socket* sock) override {
        const bool listening = sock->id() == _acception_id;
        brpc::Acceptor::BeforeRecycle(sock);
        if (listening) {
            notified.signal();
            resume.wait();
        }
    }

    bthread::CountdownEvent notified;
    bthread::CountdownEvent resume;
};

TEST_F(SocketTest, acceptor_join_closes_listening_fd_before_returning) {
    butil::EndPoint point;
    butil::fd_guard fd;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &fd));
    BlockingAcceptor acceptor;
    ASSERT_EQ(0, acceptor.StartAccept(fd, -1, nullptr, false));
    const int listening_fd = fd.release();

    // Keep the listener alive across StopAccept so the worker recycles it.
    brpc::SocketUniquePtr listener;
    ASSERT_EQ(0, brpc::Socket::Address(acceptor._acception_id, &listener));
    acceptor.StopAccept(0);
    std::thread worker([&listener] { listener.reset(); });
    BRPC_SCOPE_EXIT {
        acceptor.resume.signal();
        worker.join();
    };

    // Hold the worker inside BeforeRecycle until both checks are complete.
    ASSERT_EQ(0, acceptor.notified.timed_wait(butil::seconds_from_now(5)));
    acceptor.Join();
    ASSERT_EQ(-1, fcntl(listening_fd, F_GETFD));
    ASSERT_EQ(EBADF, errno);
    butil::fd_guard rebound(tcp_listen(point));
    ASSERT_GE(rebound, 0) << berror();
}

class DisconnectAcceptor : public brpc::Acceptor {
public:
    static brpc::ParseResult FailOnEOF(butil::IOBuf*, brpc::Socket* sock,
                                       bool, const void*) {
        sock->SetFailed();
        static_cast<DisconnectAcceptor*>(sock->user())->failed.signal();
        return brpc::MakeParseError(brpc::PARSE_ERROR_NOT_ENOUGH_DATA);
    }

    void BeforeRecycle(brpc::Socket* sock) override {
        if (sock->id() != _acception_id) {
            recycling.signal();
            resume.wait();
        }
        brpc::Acceptor::BeforeRecycle(sock);
    }

    bthread::CountdownEvent failed;
    bthread::CountdownEvent recycling;
    bthread::CountdownEvent resume;
};

TEST_F(SocketTest, acceptor_join_waits_for_connection_failed_before_registration) {
    butil::EndPoint point;
    butil::fd_guard fd;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &fd));
    DisconnectAcceptor acceptor;
    ASSERT_EQ(0, acceptor.AddNonProtocolHandler({
        DisconnectAcceptor::FailOnEOF, [](brpc::InputMessageBase*) {},
        nullptr, nullptr, "fail_on_eof"}));
    ASSERT_EQ(0, acceptor.StartAccept(fd, -1, nullptr, false));
    fd.release();

    // Prevent registration until the input worker has failed the connection.
    {
        BAIDU_SCOPED_LOCK(acceptor._map_mutex);
        butil::fd_guard client(tcp_connect(point, nullptr));
        ASSERT_GE(client, 0);
        client.reset(-1);
        EXPECT_EQ(0, acceptor.failed.timed_wait(butil::seconds_from_now(5)));
    }
    {
        butil::atomic<bool> joined(false);
        std::thread joiner;
        BRPC_SCOPE_EXIT {
            acceptor.resume.signal();
            if (joiner.joinable()) {
                joiner.join();
            } else {
                // The wait for recycling timed out before the joiner started.
                acceptor.StopAccept(0);
                acceptor.Join();
            }
        };

        // Wait for the worker to enter BeforeRecycle() so StopAccept() cannot
        // drop the last reference and block this thread in resume.wait().
        ASSERT_EQ(0, acceptor.recycling.timed_wait(butil::seconds_from_now(5)));
        acceptor.StopAccept(0);
        joiner = std::thread([&] {
            acceptor.Join();
            joined.store(true);
        });

        std::vector<brpc::SocketId> connections;
        acceptor.ListConnections(&connections);
        EXPECT_EQ(1u, connections.size());
        EXPECT_FALSE(joined.load());
    }
    EXPECT_EQ(0u, acceptor.ConnectionCount());
}

TEST_F(SocketTest, not_recycle_until_zero_nref) {
    std::cout << "sizeof(Socket)=" << sizeof(brpc::Socket) << std::endl;
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    brpc::SocketId id = 8888;
    butil::EndPoint dummy;
    ASSERT_EQ(0, str2endpoint("192.168.1.26:8080", &dummy));
    brpc::SocketOptions options;
    options.fd = fds[1];
    options.remote_side = dummy;
    options.user = new CheckRecycle;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    {
        brpc::SocketUniquePtr s;
        ASSERT_EQ(0, brpc::Socket::Address(id, &s));
        global_sock = s.get();
        ASSERT_TRUE(s.get());
        ASSERT_EQ(fds[1], s->fd());
        ASSERT_EQ(dummy, s->remote_side());
        ASSERT_EQ(id, s->id());
        ASSERT_EQ(0, s->SetFailed());
        ASSERT_EQ(s.get(), global_sock);
    }
    ASSERT_EQ((brpc::Socket*)nullptr, global_sock);
    close(fds[0]);

    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(-1, brpc::Socket::Address(id, &ptr));
}

butil::atomic<int> winner_count(0);
const int AUTH_ERR = -9;

void* auth_fighter(void* arg) {
    bthread_usleep(10000);
    int auth_error = 0;
    brpc::Socket* s = (brpc::Socket*)arg;
    if (s->FightAuthentication(&auth_error) == 0) {
        winner_count.fetch_add(1);
        s->SetAuthentication(AUTH_ERR);
    } else {
        EXPECT_EQ(AUTH_ERR, auth_error);        
    }
    return nullptr;
}

TEST_F(SocketTest, authentication) {
    brpc::SocketId id;
    brpc::SocketOptions options;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr s;
    ASSERT_EQ(0, brpc::Socket::Address(id, &s));
    
    bthread_t th[64];
    for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
        ASSERT_EQ(0, bthread_start_urgent(&th[i], nullptr, auth_fighter, s.get()));
    }
    for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
        ASSERT_EQ(0, bthread_join(th[i], nullptr));
    }
    // Only one fighter wins
    ASSERT_EQ(1, winner_count.load());

    // Fight after signal is OK
    int auth_error = 0;
    ASSERT_NE(0, s->FightAuthentication(&auth_error));
    ASSERT_EQ(AUTH_ERR, auth_error);
    // Socket has been `SetFailed' when authentication failed
    ASSERT_TRUE(brpc::Socket::Address(s->id(), nullptr));
}

static butil::atomic<int> g_called_seq(1);
class MyMessage : public brpc::SocketMessage {
public:
    MyMessage(const char* str, size_t len, int* called = nullptr)
        : _str(str), _len(len), _called(called) {}
private:
    butil::Status AppendAndDestroySelf(butil::IOBuf* out_buf, brpc::Socket*) {
        out_buf->append(_str, _len);
        if (_called) {
            *_called = g_called_seq.fetch_add(1, butil::memory_order_relaxed);
        }
        delete this;
        return butil::Status::OK();
    };
    const char* _str;
    size_t _len;
    int* _called;
};

class MyErrorMessage : public brpc::SocketMessage {
public:
    explicit MyErrorMessage(const butil::Status& st) : _status(st) {}
private:
    butil::Status AppendAndDestroySelf(butil::IOBuf*, brpc::Socket*) {
        butil::Status st = _status;
        delete this;
        return st;
    };
    butil::Status _status;
};

// Keep the ID alive through write cleanup so duplicate errors are observable.
static int RecordWriteError(bthread_id_t id, void* data, int error_code) {
    static_cast<std::vector<int>*>(data)->push_back(error_code);
    return bthread_id_unlock(id);
}

TEST_F(SocketTest, synchronous_write_failure_with_id_wait) {
    // The fake fd bypasses connect and fails the first writev with EBADF.
    {
        brpc::SocketOptions options;
        options.fd = brpc::Socket::STREAM_FAKE_FD;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr socket;
        ASSERT_EQ(0, brpc::Socket::Address(id, &socket));

        WaitData result;
        brpc::Socket::WriteOptions opt;
        ASSERT_EQ(0, bthread_id_create2(&opt.id_wait, &result, OnWaitIdReset));
        butil::IOBuf data;
        data.append("write");
        EXPECT_EQ(0, socket->Write(&data, &opt));
        EXPECT_TRUE(socket->Failed());
        EXPECT_EQ(EBADF, result.error_code);
        EXPECT_EQ(0, socket->_unwritten_bytes.load(butil::memory_order_relaxed));
    }

    // A write after shutdown also reports its error through id_wait.
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    butil::fd_guard peer(fds[0]);
    brpc::SocketOptions options;
    options.fd = fds[1];
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));

    brpc::Socket::WriteOptions opt;
    opt.shutdown_write = true;
    butil::IOBuf data;
    data.append("end");
    ASSERT_EQ(0, socket->Write(&data, &opt));
    ASSERT_TRUE(socket->IsWriteShutdown());

    std::vector<int> errors;
    opt.shutdown_write = false;
    ASSERT_EQ(0, bthread_id_create(&opt.id_wait, &errors, RecordWriteError));
    data.append("late");
    EXPECT_EQ(0, socket->Write(&data, &opt));
    EXPECT_EQ(std::vector<int>{brpc::ESHUTDOWNWRITE}, errors);
    EXPECT_EQ(0, bthread_id_lock(opt.id_wait, nullptr));
    EXPECT_EQ(0, bthread_id_unlock_and_destroy(opt.id_wait));
}

TEST_F(SocketTest, failed_user_message_notifies_id_wait_once) {
    for (bool notify_on_success : {false, true}) {
        SCOPED_TRACE(notify_on_success);
        int fds[2];
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        butil::fd_guard peer(fds[0]);
        brpc::SocketOptions options;
        options.fd = fds[1];
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr socket;
        ASSERT_EQ(0, brpc::Socket::Address(id, &socket));

        std::vector<int> errors;
        brpc::Socket::WriteOptions opt;
        opt.notify_on_success = notify_on_success;
        ASSERT_EQ(0, bthread_id_create(&opt.id_wait, &errors, RecordWriteError));
        brpc::SocketMessagePtr<MyErrorMessage> bad(
            new MyErrorMessage(butil::Status(EINVAL, "Invalid input")));
        EXPECT_EQ(0, socket->Write(bad, &opt));
        EXPECT_EQ(std::vector<int>{EINVAL}, errors);
        EXPECT_EQ(0, socket->_unwritten_bytes.load(butil::memory_order_relaxed));

        // The failed message must not be registered for later socket failure.
        ASSERT_EQ(0, socket->SetFailed(ECONNRESET, "Connection reset"));
        EXPECT_EQ(std::vector<int>{EINVAL}, errors);
        EXPECT_EQ(0, bthread_id_lock(opt.id_wait, nullptr));
        EXPECT_EQ(0, bthread_id_unlock_and_destroy(opt.id_wait));
    }
}

TEST_F(SocketTest, single_threaded_write) {
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    brpc::SocketId id = 8888;
    butil::EndPoint dummy;
    ASSERT_EQ(0, str2endpoint("192.168.1.26:8080", &dummy));
    brpc::SocketOptions options;
    options.fd = fds[1];
    options.remote_side = dummy;
    options.user = new CheckRecycle;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    {
        brpc::SocketUniquePtr s;
        ASSERT_EQ(0, brpc::Socket::Address(id, &s));
        global_sock = s.get();
        ASSERT_TRUE(s.get());
        ASSERT_EQ(fds[1], s->fd());
        ASSERT_EQ(dummy, s->remote_side());
        ASSERT_EQ(id, s->id());
        const int BATCH = 5;
        for (size_t i = 0; i < 20; ++i) {
            char buf[32 * BATCH];
            size_t len = snprintf(buf, sizeof(buf), "hello world! %lu", i);
            if (i % 4 == 0) {
                brpc::SocketMessagePtr<MyMessage> msg(new MyMessage(buf, len));
                ASSERT_EQ(0, s->Write(msg));
            } else if (i % 4 == 1) {
                brpc::SocketMessagePtr<MyErrorMessage> msg(
                    new MyErrorMessage(butil::Status(EINVAL, "Invalid input")));
                bthread_id_t wait_id;
                WaitData data;
                ASSERT_EQ(0, bthread_id_create2(&wait_id, &data, OnWaitIdReset));
                brpc::Socket::WriteOptions wopt;
                wopt.id_wait = wait_id;
                ASSERT_EQ(0, s->Write(msg, &wopt));
                ASSERT_EQ(0, bthread_id_join(wait_id));
                ASSERT_EQ(wait_id.value, data.id.value);
                ASSERT_EQ(EINVAL, data.error_code);
                ASSERT_EQ("Invalid input", data.error_text);
                continue;
            } else if (i % 4 == 2) {
                int seq[BATCH] = {};
                brpc::SocketMessagePtr<MyMessage> msgs[BATCH];
                // re-print the buffer.
                len = 0;
                for (int j = 0; j < BATCH; ++j) {
                    if (j % 2 == 0) {
                        // Empty message, should be skipped.
                        msgs[j].reset(new MyMessage(buf+len, 0, &seq[j]));
                    } else {
                        size_t sub_len = snprintf(
                            buf+len, sizeof(buf)-len, "hello world! %lu.%d", i, j);
                        msgs[j].reset(new MyMessage(buf+len, sub_len, &seq[j]));
                        len += sub_len;
                    }
                }
                for (size_t i = 0; i < BATCH; ++i) {
                    ASSERT_EQ(0, s->Write(msgs[i]));
                }
                for (int j = 1; j < BATCH; ++j) {
                    ASSERT_LT(seq[j-1], seq[j]) << "j=" << j;
                }
            } else {
                butil::IOBuf src;
                src.append(buf);
                ASSERT_EQ(len, src.length());
                ASSERT_EQ(0, s->Write(&src));
                ASSERT_TRUE(src.empty());
            }
            char dest[sizeof(buf)];
            ASSERT_EQ(len, (size_t)read(fds[0], dest, sizeof(dest)));
            ASSERT_EQ(0, memcmp(buf, dest, len));
        }
        ASSERT_EQ(0, s->SetFailed());
    }
    ASSERT_EQ((brpc::Socket*)nullptr, global_sock);
    close(fds[0]);
}

void EchoProcessHuluRequest(brpc::InputMessageBase* msg_base) {
    brpc::DestroyingPtr<brpc::policy::MostCommonMessage> msg(
        static_cast<brpc::policy::MostCommonMessage*>(msg_base));
    butil::IOBuf buf;
    buf.append(msg->meta);
    buf.append(msg->payload);
    ASSERT_EQ(0, msg->socket()->Write(&buf));
}

class MyConnect : public brpc::AppConnect {
public:
    MyConnect() : _done(nullptr), _data(nullptr), _called_start_connect(false) {}
    void StartConnect(const brpc::Socket*,
                      void (*done)(int err, void* data),
                      void* data) {
        LOG(INFO) << "Start application-level connect";
        _done = done;
        _data = data;
        _called_start_connect = true;
    }
    void StopConnect(brpc::Socket*) {
        LOG(INFO) << "Stop application-level connect";
    }
    void MakeConnectDone() {
        _done(0, _data);
    }
    bool is_start_connect_called() const { return _called_start_connect; }
private:
    void (*_done)(int err, void* data);
    void* _data;
    bool _called_start_connect; 
};

class PausedAppConnect : public brpc::AppConnect {
public:
    void StartConnect(const brpc::Socket*,
                      void (*callback)(int, void*), void* arg) override {
        done = callback;
        data = arg;
        started.signal();
    }
    void StopConnect(brpc::Socket*) override {}

    static void Complete(int error_code, void* arg) {
        auto self = static_cast<PausedAppConnect*>(arg);
        ++self->completed;
        self->error = error_code;
        auto callback = self->done;
        self->done = nullptr;
        if (callback) {
            callback(error_code, self->data);
        }
    }

    bthread::CountdownEvent started;
    void (*done)(int, void*) = nullptr;
    void* data = nullptr;
    int completed = 0;
    int error = 0;
};

TEST_F(SocketTest, setup_write_failure_fails_socket_and_settles_bytes) {
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    butil::fd_guard peer(fds[0]);
    brpc::SocketOptions options;
    options.fd = fds[1];
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
    BRPC_SCOPE_EXIT { socket->SetFailed(); };
    class RejectTransport : public brpc::TcpTransport {
    public:
        int SetupWrite(size_t, butil::IOBuf* data) override {
            return data->equals("bad") ? EPROTO : 0;
        }
    };
    auto* transport = new RejectTransport;
    transport->Init(socket.get(), options);
    socket->_transport.reset(transport);

    butil::IOBuf bad;
    bad.append("bad");
    ASSERT_EQ(-1, socket->Write(&bad));
    EXPECT_EQ(EPROTO, errno);
    EXPECT_TRUE(socket->Failed());
    EXPECT_EQ(EPROTO, socket->non_zero_error_code());
    EXPECT_EQ(0, socket->_unwritten_bytes.load(butil::memory_order_relaxed));
}

TEST_F(SocketTest, failed_socket_before_handshake_releases_queued_writes) {
    std::vector<brpc::SocketMode> modes;
#if BRPC_WITH_RDMA
    modes.push_back(brpc::SOCKET_MODE_RDMA);
#endif
#if BRPC_WITH_URMA
    modes.push_back(brpc::SOCKET_MODE_URMA);
#endif
#if BRPC_WITH_UBRING
    modes.push_back(brpc::SOCKET_MODE_UBRING);
#endif
    if (modes.empty()) {
        GTEST_SKIP() << "Requires RDMA, URMA or UBRING transport";
    }
    for (auto mode : modes) {
        SCOPED_TRACE(mode);
        butil::EndPoint point;
        butil::fd_guard listener;
        ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &listener));
        int connected_fd = -1;
        {
            brpc::SocketOptions options;
            options.socket_mode = mode;
            options.remote_side = point;
            brpc::SocketId id;
            ASSERT_EQ(0, brpc::Socket::Create(options, &id));
            brpc::SocketUniquePtr socket;
            ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
            auto connect = socket->_app_connect;
            auto paused = std::make_shared<PausedAppConnect>();
            socket->_app_connect = paused;
            WaitData results[2];
            auto cleanup = butil::MakeScopeGuard([&] {
                socket->SetFailed();
                if (paused->done) {
                    PausedAppConnect::Complete(brpc::EFAILEDSOCKET, paused.get());
                }
            });

            timespec deadline = butil::seconds_from_now(5);
            for (int i = 0; i < 2; ++i) {
                brpc::Socket::WriteOptions write_options;
                write_options.abstime = &deadline;
                ASSERT_EQ(0, bthread_id_create2(&write_options.id_wait,
                                               &results[i], OnWaitIdReset));
                butil::IOBuf request;
                request.append("queued handshake request");
                ASSERT_EQ(0, socket->Write(&request, &write_options));
                if (i == 0) {
                    ASSERT_EQ(0, paused->started.timed_wait(deadline));
                }
            }
            connected_fd = socket->fd();
            ASSERT_GE(connected_fd, 0);
            ASSERT_NE(nullptr, socket->_write_head.load(butil::memory_order_acquire));

            // Reproduce failure after ResetFileDescriptor but before the
            // transport handshake takes its own reference with Address().
            ASSERT_EQ(0, socket->SetFailed(ECANCELED, "Canceled before handshake"));
            connect->StartConnect(socket.get(), PausedAppConnect::Complete, paused.get());
            EXPECT_EQ(1, paused->completed);
            EXPECT_EQ(brpc::EFAILEDSOCKET, paused->error);
            EXPECT_EQ(nullptr, socket->_write_head.load(butil::memory_order_acquire));
            for (auto& result : results) {
                EXPECT_EQ(ECANCELED, result.error_code);
            }
            for (int i = 0; i < 100 && socket->nref() != 1; ++i) {
                bthread_usleep(1000);
            }
            EXPECT_EQ(1, socket->nref());
        }
        ASSERT_NO_FATAL_FAILURE(WaitForClosedFd(connected_fd));
    }
}

TEST_F(SocketTest, app_connect_success_after_socket_failure) {
    butil::EndPoint point;
    butil::fd_guard listener;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &listener));
    auto paused = std::make_shared<PausedAppConnect>();
    brpc::SocketOptions options;
    options.remote_side = point;
    options.app_connect = paused;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));

    WaitData result;
    const timespec deadline = butil::seconds_from_now(5);
    brpc::Socket::WriteOptions write_options;
    write_options.abstime = &deadline;
    ASSERT_EQ(0, bthread_id_create2(&write_options.id_wait, &result, OnWaitIdReset));
    auto cleanup = butil::MakeScopeGuard([&] {
        socket->SetFailed();
        if (paused->started.timed_wait(deadline) == 0 && paused->done) {
            PausedAppConnect::Complete(ECANCELED, paused.get());
        }
        bthread_id_cancel(write_options.id_wait);
    });

    butil::IOBuf request;
    request.append("queued application request");
    ASSERT_EQ(0, socket->Write(&request, &write_options));
    ASSERT_EQ(0, paused->started.timed_wait(deadline));

    ASSERT_EQ(0, socket->SetFailed(ECANCELED, "Canceled during application connect"));
    PausedAppConnect::Complete(0, paused.get());
    EXPECT_EQ(ECANCELED, result.error_code);
    EXPECT_EQ(nullptr, socket->_write_head.load(butil::memory_order_acquire));
}

TEST_F(SocketTest, single_threaded_connect_and_write) {
    // FIXME(gejun): Messenger has to be new otherwise quitting may crash.
    // It is intentionally never deleted; mark it so it is not a reported leak.
    brpc::Acceptor* messenger = new brpc::Acceptor;
    ANNOTATE_LEAKING_OBJECT_PTR(messenger);
    const brpc::InputMessageHandler pairs[] = {
        { brpc::policy::ParseHuluMessage, 
          EchoProcessHuluRequest, nullptr, nullptr, "dummy_hulu" }
    };

    butil::EndPoint point;
    butil::fd_guard listening_fd_guard;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &listening_fd_guard));
    // `StartAccept' takes over the fd below.
    const int listening_fd = listening_fd_guard.release();
    ASSERT_EQ(0, butil::make_non_blocking(listening_fd));
    ASSERT_EQ(0, messenger->AddHandler(pairs[0]));
    ASSERT_EQ(0, messenger->StartAccept(listening_fd, -1, nullptr, false));

    brpc::SocketId id = 8888;
    brpc::SocketOptions options;
    options.remote_side = point;
    std::shared_ptr<MyConnect> my_connect = std::make_shared<MyConnect>();
    options.app_connect = my_connect;
    options.user = new CheckRecycle;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    {
        brpc::SocketUniquePtr s;
        ASSERT_EQ(0, brpc::Socket::Address(id, &s));
        global_sock = s.get();
        ASSERT_TRUE(s.get());
        ASSERT_EQ(-1, s->fd());
        ASSERT_EQ(butil::EndPoint(), s->local_side());
        ASSERT_EQ(point, s->remote_side());
        ASSERT_EQ(id, s->id());
        for (size_t i = 0; i < 20; ++i) {
            char buf[64];
            const size_t meta_len = 4;
            *(uint32_t*)(buf + 12) = *(uint32_t*)"Meta";
            const size_t len = snprintf(buf + 12 + meta_len,
                                        sizeof(buf) - 12 - meta_len,
                                        "hello world! %lu", i);
            memcpy(buf, "HULU", 4);
            // HULU uses host byte order directly...
            *(uint32_t*)(buf + 4) = len + meta_len;
            *(uint32_t*)(buf + 8) = meta_len;

            int called = 0;
            if (i % 2 == 0) {
                brpc::SocketMessagePtr<MyMessage> msg(
                    new MyMessage(buf, 12 + meta_len + len, &called));
                ASSERT_EQ(0, s->Write(msg));
            } else {
                butil::IOBuf src;
                src.append(buf, 12 + meta_len + len);
                ASSERT_EQ(12 + meta_len + len, src.length());
                ASSERT_EQ(0, s->Write(&src));
                ASSERT_TRUE(src.empty());
            }
            if (i == 0) {
                // connection needs to be established at first time.
                // Should be intentionally blocked in app_connect.
                bthread_usleep(10000);
                ASSERT_TRUE(my_connect->is_start_connect_called());
                ASSERT_LT(0, s->fd()); // already tcp connected
                ASSERT_EQ(0, called); // request is not serialized yet.
                my_connect->MakeConnectDone();
                ASSERT_LT(0, called); // serialized
            }
            int64_t start_time = butil::cpuwide_time_us();
            while (s->fd() < 0) {
                bthread_usleep(1000);
                ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L) << "Too long!";
            }
#if defined(OS_LINUX)
            ASSERT_EQ(0, bthread_fd_wait(s->fd(), EPOLLIN));
#elif defined(OS_MACOSX)
            ASSERT_EQ(0, bthread_fd_wait(s->fd(), EVFILT_READ));
#endif
            char dest[sizeof(buf)];
            ASSERT_EQ(meta_len + len, (size_t)read(s->fd(), dest, sizeof(dest)));
            ASSERT_EQ(0, memcmp(buf + 12, dest, meta_len + len));
        }
        ASSERT_EQ(0, s->SetFailed());
    }
    ASSERT_EQ((brpc::Socket*)nullptr, global_sock);
    // The id is invalid.
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(-1, brpc::Socket::Address(id, &ptr));

    messenger->StopAccept(0);
    messenger->Join();
    ASSERT_EQ(-1, messenger->listened_fd());
    ASSERT_EQ(-1, fcntl(listening_fd, F_GETFD));
    ASSERT_EQ(EBADF, errno);

    // The socket object is likely to be reused,
    // and the local side should be initialized.
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr s;
    ASSERT_EQ(0, brpc::Socket::Address(id, &s));
    ASSERT_TRUE(s.get());
    ASSERT_EQ(-1, s->fd());
    ASSERT_EQ(butil::EndPoint(), s->local_side());
    ASSERT_EQ(point, s->remote_side());
}

#define NUMBER_WIDTH 16

struct WriterArg {
    size_t times;
    size_t offset;
    brpc::SocketId socket_id;
};

void* FailedWriter(void* void_arg) {
    WriterArg* arg = static_cast<WriterArg*>(void_arg);
    brpc::SocketUniquePtr sock;
    if (brpc::Socket::Address(arg->socket_id, &sock) < 0) {
        printf("Fail to address SocketId=%" PRIu64 "\n", arg->socket_id);
        return nullptr;
    }
    char buf[32];
    for (size_t i = 0; i < arg->times; ++i) {
        bthread_id_t id;
        EXPECT_EQ(0, bthread_id_create(&id, nullptr, nullptr));
        snprintf(buf, sizeof(buf), "%0" BAIDU_SYMBOLSTR(NUMBER_WIDTH) "lu",
                 i + arg->offset);
        butil::IOBuf src;
        src.append(buf);
        brpc::Socket::WriteOptions wopt;
        wopt.id_wait = id;
        sock->Write(&src, &wopt);
        EXPECT_EQ(0, bthread_id_join(id));
        // Only the first connect can see ECONNREFUSED and then
        // calls `SetFailed' making others' error_code=EINVAL
        //EXPECT_EQ(ECONNREFUSED, error_code);
    }
    return nullptr;
}

TEST_F(SocketTest, fail_to_connect) {
    const size_t REP = 10;
    butil::EndPoint point/*not listened*/;
    ASSERT_NO_FATAL_FAILURE(PickUnusedEndPoint(&point));
    brpc::SocketId id = 8888;
    brpc::SocketOptions options;
    options.remote_side = point;
    options.user = new CheckRecycle;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    {
        brpc::SocketUniquePtr s;
        ASSERT_EQ(0, brpc::Socket::Address(id, &s));
        global_sock = s.get();
        ASSERT_TRUE(s.get());
        ASSERT_EQ(-1, s->fd());
        ASSERT_EQ(point, s->remote_side());
        ASSERT_EQ(id, s->id());
        pthread_t th[8];
        WriterArg args[ARRAY_SIZE(th)];
        for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
            args[i].times = REP;
            args[i].offset = i * REP;
            args[i].socket_id = id;
            ASSERT_EQ(0, pthread_create(&th[i], nullptr, FailedWriter, &args[i]));
        }
        for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
            ASSERT_EQ(0, pthread_join(th[i], nullptr));
        }
        ASSERT_EQ(-1, s->SetFailed());  // already SetFailed
        ASSERT_EQ(-1, s->fd());
    }
    // KeepWrite is possibly still running.
    int64_t start_time = butil::cpuwide_time_us();
    while (global_sock != nullptr) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L) << "Too long!";
    }
    ASSERT_EQ(-1, brpc::Socket::Status(id));
    // The id is invalid.
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(-1, brpc::Socket::Address(id, &ptr));
}

// A full socketpair makes EPOLLOUT stay silent without relying on a dropped
// TCP SYN or the host's routing configuration.
class SocketConnectCancellationTest : public SocketTest {
protected:
    void SetUp() override {
        int fds[2];
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        _writer.reset(fds[0]);
        _reader.reset(fds[1]);
        ASSERT_EQ(0, butil::make_non_blocking(_writer));
        char buf[4096] = {};
        while (write(_writer, buf, sizeof(buf)) > 0) {}
        ASSERT_EQ(EAGAIN, errno);
        pollfd pfd = {_writer, POLLOUT, 0};
        ASSERT_EQ(0, poll(&pfd, 1, 0));

        brpc::SocketOptions options;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        ASSERT_EQ(0, brpc::Socket::Address(id, &_socket));
    }

    void TearDown() override {
        if (_socket) {
            _socket->SetFailed(ECANCELED, "Cancellation test finished");
        }
    }

    static void* WaitWithoutDeadline(void* arg) {
        auto* test = static_cast<SocketConnectCancellationTest*>(arg);
        test->_rc = test->_socket->WaitEpollOut(test->_writer, false, nullptr, true);
        test->_error = errno;
        test->_finished.signal();
        return nullptr;
    }

    butil::fd_guard _writer;
    butil::fd_guard _reader;
    brpc::SocketUniquePtr _socket;
    bthread::CountdownEvent _finished;
    int _rc = 0;
    int _error = 0;
};

TEST_F(SocketConnectCancellationTest, cancel_before_wait_snapshot) {
    // Reproduce cancellation after the caller's pre-check but before the wait
    // takes its butex snapshot. A timeout only bounds failures of this test.
    ASSERT_FALSE(_socket->Failed());
    ASSERT_EQ(0, _socket->SetFailed(ECANCELED, "Cancel before wait"));
    timespec deadline = butil::milliseconds_from_now(200);
    ASSERT_EQ(-1, _socket->WaitEpollOut(_writer, false, &deadline, true));
    EXPECT_EQ(ECANCELED, errno);
}

TEST_F(SocketConnectCancellationTest, cancel_wait_without_deadline) {
    bthread_t tid;
    ASSERT_EQ(0, bthread_start_background(
        &tid, nullptr, WaitWithoutDeadline, this));
    auto join_waiter = butil::MakeScopeGuard([&] {
        // Also unblock a broken implementation before joining, so this test
        // cannot leave an indefinitely parked bthread on a failed assertion.
        _reader.reset(-1);
        bthread_join(tid, nullptr);
    });
    ASSERT_EQ(ETIMEDOUT, _finished.timed_wait(butil::milliseconds_from_now(10)));
    ASSERT_EQ(0, _socket->SetFailed(ECANCELED, "Cancel pending wait"));
    ASSERT_EQ(0, _finished.timed_wait(butil::seconds_from_now(5)));
    EXPECT_EQ(-1, _rc);
    EXPECT_EQ(ECANCELED, _error);
}

TEST_F(SocketTest, synchronous_health_connect_on_failed_socket) {
    butil::EndPoint point;
    butil::fd_guard listener;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &listener));
    brpc::SocketOptions options;
    options.remote_side = point;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr s;
    ASSERT_EQ(0, brpc::Socket::Address(id, &s));
    ASSERT_EQ(0, s->SetFailed(ECANCELED, "Health check on a failed socket"));
    timespec deadline = butil::seconds_from_now(5);
    butil::fd_guard fd(s->Connect(&deadline, nullptr, nullptr));
    ASSERT_GE(fd, 0) << berror();
    EXPECT_TRUE(s->Failed());
}

TEST_F(SocketTest, not_health_check_when_nref_hits_0) {
    brpc::SocketId id = 8888;
    butil::EndPoint point/*not listened*/;
    ASSERT_NO_FATAL_FAILURE(PickUnusedEndPoint(&point));
    brpc::SocketOptions options;
    options.remote_side = point;
    options.user = new CheckRecycle;
    options.health_check_interval_s = 1/*s*/;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    {
        brpc::SocketUniquePtr s;
        ASSERT_EQ(0, brpc::Socket::Address(id, &s));
        global_sock = s.get();
        ASSERT_TRUE(s.get());
        ASSERT_EQ(-1, s->fd());
        ASSERT_EQ(point, s->remote_side());
        ASSERT_EQ(id, s->id());

        char buf[64];
        const size_t meta_len = 4;
        *(uint32_t*)(buf + 12) = *(uint32_t*)"Meta";
        const size_t len = snprintf(buf + 12 + meta_len,
                                    sizeof(buf) - 12 - meta_len,
                                    "hello world!");
        memcpy(buf, "HULU", 4);
        // HULU uses host byte order directly...
        *(uint32_t*)(buf + 4) = len + meta_len;
        *(uint32_t*)(buf + 8) = meta_len;
        butil::IOBuf src;
        src.append(buf, 12 + meta_len + len);
        ASSERT_EQ(12 + meta_len + len, src.length());
#ifdef CONNECT_IN_KEEPWRITE
        bthread_id_t wait_id;
        WaitData data;
        ASSERT_EQ(0, bthread_id_create2(&wait_id, &data, OnWaitIdReset));
        brpc::Socket::WriteOptions wopt;
        wopt.id_wait = wait_id;
        ASSERT_EQ(0, s->Write(&src, &wopt));
        ASSERT_EQ(0, bthread_id_join(wait_id));
        ASSERT_EQ(wait_id.value, data.id.value);
        ASSERT_EQ(ECONNREFUSED, data.error_code);
        ASSERT_TRUE(butil::StringPiece(data.error_text).starts_with(
                        "Fail to connect "));
#else
        ASSERT_EQ(-1, s->Write(&src));
        ASSERT_EQ(ECONNREFUSED, errno);
#endif
        ASSERT_TRUE(src.empty());
        ASSERT_EQ(-1, s->fd());
        s->ReleaseHCRelatedReference();
    }
    // StartHealthCheck is possibly still running. Spin until global_sock
    // is nullptr(set in CheckRecycle::BeforeRecycle). Notice that you should
    // not spin until Socket::Status(id) becomes -1 and assert global_sock
    // to be nullptr because invalidating id happens before calling BeforeRecycle.
    const int64_t start_time = butil::cpuwide_time_us();
    while (global_sock != nullptr) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L);
    }
    ASSERT_EQ(-1, brpc::Socket::Status(id));
}

class HealthCheckTestServiceImpl : public test::HealthCheckTestService {
public:
    HealthCheckTestServiceImpl()
        : _sleep_flag(true) {}
    virtual ~HealthCheckTestServiceImpl() {}

    virtual void default_method(google::protobuf::RpcController* cntl_base,
                                const test::HealthCheckRequest* request,
                                test::HealthCheckResponse* response,
                                google::protobuf::Closure* done) {
        brpc::ClosureGuard done_guard(done);
        brpc::Controller* cntl = (brpc::Controller*)cntl_base;
        if (_sleep_flag) {
            bthread_usleep(510000 /* 510ms, a little bit longer than the default
                                     timeout of health check rpc */);
        }
        cntl->response_attachment().append("OK");
    }

    bool _sleep_flag;
};

TEST_F(SocketTest, app_level_health_check) {
    int old_health_check_interval = brpc::FLAGS_health_check_interval;
    GFLAGS_NAMESPACE::SetCommandLineOption("health_check_path", "/HealthCheckTestService");
    GFLAGS_NAMESPACE::SetCommandLineOption("health_check_interval", "1");

    butil::EndPoint point/*not listened yet*/;
    ASSERT_NO_FATAL_FAILURE(PickUnusedEndPoint(&point));
    brpc::ChannelOptions options;
    options.protocol = "http";
    options.max_retry = 0;
    brpc::Channel channel;
    ASSERT_EQ(0, channel.Init(point, &options));
    {
        brpc::Controller cntl;
        cntl.http_request().uri() = "/";
        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        EXPECT_TRUE(cntl.Failed());
        ASSERT_EQ(ECONNREFUSED, cntl.ErrorCode());
    }

    // 2s to make sure remote is connected by HealthCheckTask and enter the
    // sending-rpc state. Because the remote is not down, so hc rpc would keep
    // sending.
    int listening_fd = tcp_listen(point);
    ASSERT_GT(listening_fd, 0) << berror();
    bthread_usleep(2000000);

    // 2s to make sure HealthCheckTask find socket is failed and correct impl
    // should trigger next round of hc
    close(listening_fd);
    bthread_usleep(2000000);
   
    brpc::Server server;
    HealthCheckTestServiceImpl hc_service;
    ASSERT_EQ(0, server.AddService(&hc_service, brpc::SERVER_DOESNT_OWN_SERVICE));
    ASSERT_EQ(0, server.Start(point, nullptr));

    for (int i = 0; i < 4; ++i) {
        // although ::connect would succeed, the stall in hc_service makes
        // the health check rpc fail.
        brpc::Controller cntl;
        cntl.http_request().uri() = "/";
        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_EQ(EHOSTDOWN, cntl.ErrorCode());
        bthread_usleep(1000000 /*1s*/);
    }
    hc_service._sleep_flag = false;
    bthread_usleep(2000000 /* a little bit longer than hc rpc timeout + hc interval */);
    // should recover now
    {
        brpc::Controller cntl;
        cntl.http_request().uri() = "/";
        channel.CallMethod(nullptr, &cntl, nullptr, nullptr, nullptr);
        ASSERT_FALSE(cntl.Failed());
        ASSERT_GT(cntl.response_attachment().size(), (size_t)0);
    }

    GFLAGS_NAMESPACE::SetCommandLineOption("health_check_path", "");
    char hc_buf[8];
    snprintf(hc_buf, sizeof(hc_buf), "%d", old_health_check_interval);
    GFLAGS_NAMESPACE::SetCommandLineOption("health_check_interval", hc_buf);
}

TEST_F(SocketTest, health_check) {
    // FIXME(gejun): Messenger has to be new otherwise quitting may crash.
    // It is intentionally never deleted; mark it so it is not a reported leak.
    brpc::Acceptor* messenger = new brpc::Acceptor;
    ANNOTATE_LEAKING_OBJECT_PTR(messenger);

    brpc::SocketId id = 8888;
    butil::EndPoint point;
    ASSERT_NO_FATAL_FAILURE(PickUnusedEndPoint(&point));
    const int kCheckInterval = 1;
    brpc::SocketOptions options;
    options.remote_side = point;
    options.user = new CheckRecycle;
    options.health_check_interval_s = kCheckInterval/*s*/;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::Socket* s = nullptr;
    {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        s = ptr.get();
    }
    global_sock = s;
    ASSERT_NE(nullptr, s);
    ASSERT_EQ(-1, s->fd());
    ASSERT_EQ(point, s->remote_side());
    ASSERT_EQ(id, s->id());
    int32_t nref = -1;
    ASSERT_EQ(0, brpc::Socket::Status(id, &nref));
    ASSERT_EQ(2, nref);

    char buf[64];
    const size_t meta_len = 4;
    *(uint32_t*)(buf + 12) = *(uint32_t*)"Meta";
    const size_t len = snprintf(buf + 12 + meta_len,
                                sizeof(buf) - 12 - meta_len,
                                "hello world!");
    memcpy(buf, "HULU", 4);
    // HULU uses host byte order directly...
    *(uint32_t*)(buf + 4) = len + meta_len;
    *(uint32_t*)(buf + 8) = meta_len;
    const bool use_my_message = (butil::fast_rand_less_than(2) == 0);
    brpc::SocketMessagePtr<MyMessage> msg;
    int appended_msg = 0;
    butil::IOBuf src;
    if (use_my_message) {
        LOG(INFO) << "Use MyMessage";
        msg.reset(new MyMessage(buf, 12 + meta_len + len, &appended_msg));
    } else {
        src.append(buf, 12 + meta_len + len);
        ASSERT_EQ(12 + meta_len + len, src.length());
    }
#ifdef CONNECT_IN_KEEPWRITE
    bthread_id_t wait_id;
    WaitData data;
    ASSERT_EQ(0, bthread_id_create2(&wait_id, &data, OnWaitIdReset));
    brpc::Socket::WriteOptions wopt;
    wopt.id_wait = wait_id;
    if (use_my_message) {
        ASSERT_EQ(0, s->Write(msg, &wopt));
    } else {
        ASSERT_EQ(0, s->Write(&src, &wopt));
    }
    ASSERT_EQ(0, bthread_id_join(wait_id));
    ASSERT_EQ(wait_id.value, data.id.value);
    ASSERT_EQ(ECONNREFUSED, data.error_code);
    ASSERT_TRUE(butil::StringPiece(data.error_text).starts_with(
                    "Fail to connect "));
    if (use_my_message) {
        ASSERT_TRUE(appended_msg);
    }
#else
    if (use_my_message) {
        ASSERT_EQ(-1, s->Write(msg));
    } else {
        ASSERT_EQ(-1, s->Write(&src));
    }
    ASSERT_EQ(ECONNREFUSED, errno);
#endif
    ASSERT_TRUE(src.empty());
    ASSERT_EQ(-1, s->fd());
    ASSERT_TRUE(global_sock);
    brpc::SocketUniquePtr invalid_ptr;
    ASSERT_EQ(-1, brpc::Socket::Address(id, &invalid_ptr));
    ASSERT_EQ(1, brpc::Socket::Status(id));

    const brpc::InputMessageHandler pairs[] = {
        { brpc::policy::ParseHuluMessage, 
          EchoProcessHuluRequest, nullptr, nullptr, "dummy_hulu" }
    };

    int listening_fd = tcp_listen(point);
    ASSERT_TRUE(listening_fd > 0);
    butil::make_non_blocking(listening_fd);
    ASSERT_EQ(0, messenger->AddHandler(pairs[0]));
    ASSERT_EQ(0, messenger->StartAccept(listening_fd, -1, nullptr, false));

    int64_t start_time = butil::cpuwide_time_us();
    nref = -1;
    while (brpc::Socket::Status(id, &nref) != 0) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(),
                  start_time + kCheckInterval * 1000000L + 100000L/*100ms*/);
    }
    //ASSERT_EQ(2, nref);
    ASSERT_TRUE(global_sock);

    int fd = 0;
    {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        ASSERT_NE(0, ptr->fd());
        fd = ptr->fd();
    }

    // SetFailed again, should reconnect and succeed soon.
    ASSERT_EQ(0, s->SetFailed());
    ASSERT_EQ(fd, s->fd());
    start_time = butil::cpuwide_time_us();
    while (brpc::Socket::Status(id) != 0) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(), start_time + 1200000L);
    }
    ASSERT_TRUE(global_sock);

    {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        ASSERT_NE(0, ptr->fd());
    }

    s->ReleaseHCRelatedReference();

    // Must stop messenger before SetFailed the id otherwise StartHealthCheck
    // still has chance to get reconnected and revive the id.
    messenger->StopAccept(0);
    messenger->Join();
    ASSERT_EQ(-1, messenger->listened_fd());
    ASSERT_EQ(-1, fcntl(listening_fd, F_GETFD));
    ASSERT_EQ(EBADF, errno);

    ASSERT_EQ(0, brpc::Socket::SetFailed(id));
    // StartHealthCheck is possibly still addressing the Socket.
    start_time = butil::cpuwide_time_us();
    while (global_sock != nullptr) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L);
    }
    nref = 0;
    ASSERT_EQ(-1, brpc::Socket::Status(id, &nref)) << "nref=" << nref;
    // The id is invalid.
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(-1, brpc::Socket::Address(id, &ptr));
}

static void DoNothingOnEdgeTriggeredEvents(brpc::Socket*) {}

TEST_F(SocketTest, input_event_uses_socket_bthread_tag) {
    class RecordingTransport : public brpc::TcpTransport {
    public:
        void ProcessEvent(bthread_attr_t attr) override {
            tag = attr.tag;
            OnEdge(_socket);
        }
        bthread_tag_t tag = BTHREAD_TAG_INVALID;
    };

    // Capture the dispatch attributes without registering an fd or starting
    // workers for the second tag.
    brpc::SocketOptions options;
    options.fd = brpc::Socket::STREAM_FAKE_FD;
    options.bthread_tag = bthread_self_tag() + 1;
    options.on_edge_triggered_events = DoNothingOnEdgeTriggeredEvents;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
    auto* transport = new RecordingTransport;
    transport->Init(socket.get(), options);
    socket->_transport.reset(transport);

    ASSERT_EQ(0, brpc::Socket::OnInputEvent(reinterpret_cast<void*>(id), 0,
                                            BTHREAD_ATTR_NORMAL));
    EXPECT_EQ(options.bthread_tag, transport->tag);
}

// Regression test for https://github.com/apache/brpc/issues/3492
// `CheckHealth` closes the fd that it probed with, thus a Socket revived by
// the health check is addressable again while its fd is still -1, until the
// next write connects it on demand. An input event of the old fd may have
// been fetched by the event dispatcher before `WaitAndReset` closed the fd,
// and get dispatched within that window. `OnInputEvent` must drop such a
// stale event instead of crashing.
TEST_F(SocketTest, input_event_on_revived_socket) {
    const int kCheckInterval = 1;
    butil::EndPoint point;
    butil::fd_guard listening_fd;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &listening_fd));

    brpc::SocketId id = 8888;
    brpc::SocketOptions options;
    options.remote_side = point;
    options.health_check_interval_s = kCheckInterval;
    // `OnInputEvent` returns early without an edge-triggered handler.
    options.on_edge_triggered_events = DoNothingOnEdgeTriggeredEvents;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));

    brpc::Socket* s = nullptr;
    {
        // `WaitAndReset' inside the health check waits until nref drops back
        // to 2, thus no SocketUniquePtr may be held across `SetFailed'.
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        s = ptr.get();
    }
    ASSERT_EQ(-1, s->fd());

    // Connect on demand so that the Socket owns a real fd watched by the
    // event dispatcher, just like a Socket serving normal traffic.
    butil::IOBuf src;
    src.append("hello");
    ASSERT_EQ(0, s->Write(&src));
    int64_t start_time = butil::cpuwide_time_us();
    while (s->fd() < 0) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L);
    }

    // `WaitAndReset` closes the fd and the health check revives the Socket
    // right after a successful probe, leaving it addressable but fd-less.
    ASSERT_EQ(0, s->SetFailed());
    start_time = butil::cpuwide_time_us();
    while (brpc::Socket::Status(id) != 0) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(),
                  start_time + kCheckInterval * 1000000L + 1000000L);
    }
    ASSERT_EQ(-1, s->fd());

    // A stale input event of the closed fd must be dropped silently.
#if defined(OS_LINUX)
    const uint32_t events = EPOLLIN;
#elif defined(OS_MACOSX)
    const uint32_t events = EVFILT_READ;
#endif
#if !BRPC_WITH_GLOG
    // LOG(FATAL) does not abort unless -crash_on_fatal_log is on, catch the
    // logs to tell a silently dropped event from a failed CHECK.
    logging::StringSink log_str;
    logging::LogSink* old_sink = logging::SetLogSink(&log_str);
#endif
    const int rc = brpc::Socket::OnInputEvent(reinterpret_cast<void*>(id),
                                              events, BTHREAD_ATTR_NORMAL);
#if !BRPC_WITH_GLOG
    ASSERT_EQ(&log_str, logging::SetLogSink(old_sink));
    ASSERT_EQ(std::string::npos, log_str.find("Check failed")) << log_str;
#endif
    ASSERT_EQ(-1, rc);
    // The Socket is left intact.
    ASSERT_EQ(0, brpc::Socket::Status(id));

    s->ReleaseHCRelatedReference();
    // Must close the listening fd before SetFailed, otherwise the health
    // check still has chance to get reconnected and revive the id.
    listening_fd.reset(-1);
    ASSERT_EQ(0, brpc::Socket::SetFailed(id));
}

TEST_F(SocketTest, client_binding_endpoint_types) {
    const char* inputs[] = {"127.0.0.1:12345", "[::1]:12345",
                            "unix:client-binding-test.sock"};
    const char* normalized[] = {"127.0.0.1:0", "[::1]:0",
                                "unix:client-binding-test.sock"};
    for (size_t i = 0; i < 3; ++i) {
        SCOPED_TRACE(inputs[i]);
        brpc::SocketOptions options;
        // No connection is made: verify propagation without requiring a real
        // network device or platform support for SO_BINDTODEVICE.
        options.device_name = "test-device";
        ASSERT_EQ(0, butil::str2endpoint(inputs[i], &options.local_side));
        butil::EndPoint expected;
        ASSERT_EQ(0, butil::str2endpoint(normalized[i], &expected));
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        ASSERT_EQ(expected, ptr->_bind_local_side);
        ASSERT_EQ(options.device_name, ptr->_device_name);
        // Normalization must not mutate a shared extended endpoint.
        ASSERT_STREQ(inputs[i], butil::endpoint2str(options.local_side).c_str());

        brpc::SocketUniquePtr short_socket;
        ASSERT_EQ(0, ptr->GetShortSocket(&short_socket));
        BRPC_SCOPE_EXIT { short_socket->SetFailed(); };
        ASSERT_EQ(expected, short_socket->_bind_local_side);
        ASSERT_EQ(options.device_name, short_socket->_device_name);
        brpc::SocketUniquePtr pooled_socket;
        ASSERT_EQ(0, ptr->GetPooledSocket(&pooled_socket));
        BRPC_SCOPE_EXIT { pooled_socket->SetFailed(); };
        ASSERT_EQ(expected, pooled_socket->_bind_local_side);
        ASSERT_EQ(options.device_name, pooled_socket->_device_name);

        ASSERT_EQ(0, ptr->SetFailed());
        ptr->_is_hc_related_ref_held = true;
        BRPC_SCOPE_EXIT { ptr->_is_hc_related_ref_held = false; };
        ASSERT_EQ(0, ptr->WaitAndReset(1));
        ASSERT_EQ(butil::EndPoint(), ptr->local_side());
        ASSERT_EQ(expected, ptr->_bind_local_side);
        ASSERT_EQ(options.device_name, ptr->_device_name);
    }
}

TEST_F(SocketTest, derived_socket_options) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_socket_keepalive = true;
    brpc::FLAGS_socket_keepalive_idle_s = 101;
    brpc::FLAGS_socket_keepalive_interval_s = 102;
    brpc::FLAGS_socket_keepalive_count = 103;
    brpc::FLAGS_socket_tcp_user_timeout_ms = 104;

    brpc::SocketOptions options;
    options.keepalive_options.emplace();
    options.keepalive_options->keepalive_idle_s = 11;
    options.keepalive_options->keepalive_interval_s = 12;
    options.keepalive_options->keepalive_count = 13;
    options.tcp_user_timeout_ms = 1400;
    // No fd is registered in this test, so a non-default tag does not require
    // starting a separate group of bthread workers.
    options.bthread_tag = bthread_self_tag() + 1;
    options.force_ssl = true;
    options.hc_option.health_check_path = "/custom-health";
    options.hc_option.health_check_timeout_ms = 1500;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));

    // Changing the caller's configuration after creation must not affect the
    // parent or any of its future sub-sockets.
    options.keepalive_options->keepalive_idle_s = 99;
    ASSERT_TRUE(ptr->_keepalive_options.has_value());
    EXPECT_EQ(11, ptr->_keepalive_options->keepalive_idle_s);

    for (int pooled = 0; pooled < 2; ++pooled) {
        SCOPED_TRACE(pooled);
        brpc::SocketUniquePtr child;
        ASSERT_EQ(0, pooled ? ptr->GetPooledSocket(&child)
                            : ptr->GetShortSocket(&child));
        BRPC_SCOPE_EXIT { child->SetFailed(); };
        ASSERT_TRUE(child->_keepalive_options.has_value());
        EXPECT_EQ(11, child->_keepalive_options->keepalive_idle_s);
        EXPECT_EQ(12, child->_keepalive_options->keepalive_interval_s);
        EXPECT_EQ(13, child->_keepalive_options->keepalive_count);
        EXPECT_EQ(options.tcp_user_timeout_ms, child->_tcp_user_timeout_ms);
        EXPECT_EQ(options.bthread_tag, child->_io_event.bthread_tag());
        EXPECT_FALSE(child->_force_ssl);
        EXPECT_TRUE(child->health_check_path().empty());
        EXPECT_EQ(brpc::HealthCheckOption().health_check_timeout_ms,
                  child->health_check_timeout_ms());
        EXPECT_FALSE(child->HCEnabled());
        EXPECT_EQ(-1, child->fd());
    }
}

TEST_F(SocketTest, derived_socket_keeps_parent_keepalive_options) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_socket_keepalive = true;
    const int defaults[][3] = {
        {-1, -1, -1}, {101, 102, 103}, {201, 202, 203}
    };

    // Unset fields are filled from gflags when sub-sockets are created.
    brpc::SocketOptions options;
    options.keepalive_options.emplace();
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));

    for (int pooled = 0; pooled < 2; ++pooled) {
        SCOPED_TRACE(pooled);
        brpc::SocketUniquePtr children[3];
        BRPC_SCOPE_EXIT {
            for (auto& child : children) {
                if (child) {
                    child->SetFailed();
                }
            }
        };
        for (size_t i = 0; i < ARRAY_SIZE(children); ++i) {
            SCOPED_TRACE(i);
            brpc::FLAGS_socket_keepalive_idle_s = defaults[i][0];
            brpc::FLAGS_socket_keepalive_interval_s = defaults[i][1];
            brpc::FLAGS_socket_keepalive_count = defaults[i][2];
            // Keep existing children in use so the pool must create a new one.
            ASSERT_EQ(0, pooled ? ptr->GetPooledSocket(&children[i])
                                : ptr->GetShortSocket(&children[i]));
            // Changing defaults for a new child must not change older siblings.
            for (size_t j = 0; j <= i; ++j) {
                ASSERT_TRUE(children[j]->_keepalive_options.has_value());
                EXPECT_EQ(defaults[j][0],
                          children[j]->_keepalive_options->keepalive_idle_s);
                EXPECT_EQ(defaults[j][1],
                          children[j]->_keepalive_options->keepalive_interval_s);
                EXPECT_EQ(defaults[j][2],
                          children[j]->_keepalive_options->keepalive_count);
            }
            // Neither the parent's stored configuration nor the caller's
            // options may be changed while filling defaults for a child.
            ASSERT_TRUE(ptr->_keepalive_options.has_value());
            EXPECT_EQ(-1, ptr->_keepalive_options->keepalive_idle_s);
            EXPECT_EQ(-1, ptr->_keepalive_options->keepalive_interval_s);
            EXPECT_EQ(-1, ptr->_keepalive_options->keepalive_count);
            EXPECT_EQ(-1, options.keepalive_options->keepalive_idle_s);
            EXPECT_EQ(-1, options.keepalive_options->keepalive_interval_s);
            EXPECT_EQ(-1, options.keepalive_options->keepalive_count);
        }
    }
}

class QuietRevival : public brpc::SocketUser {
    void AfterRevived(brpc::Socket*) override {}
};

TEST_F(SocketTest, removal_racing_with_revival) {
    QuietRevival user;
    // Exercise both orderings without depending on the health check timer.
    for (int revive_first = 0; revive_first < 2; ++revive_first) {
        SCOPED_TRACE(revive_first);
        brpc::SocketOptions options;
        options.user = &user;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
        // These two references stand in for the owner's HC reference and
        // the health check task's reference. The timer itself is disabled.
        brpc::SocketUniquePtr owner;
        brpc::SocketUniquePtr health_check;
        ASSERT_EQ(0, brpc::Socket::Address(id, &owner));
        ASSERT_EQ(0, brpc::Socket::Address(id, &health_check));
        ASSERT_EQ(0, owner->SetFailed());
        ASSERT_EQ(2, owner->nref());

        if (revive_first) {
            health_check->Revive(2);
            EXPECT_FALSE(owner->Failed());
            EXPECT_EQ(3, owner->nref());
            EXPECT_EQ(0, owner->ReleaseAdditionalReference());
        } else {
            EXPECT_EQ(-1, owner->ReleaseAdditionalReference());
            // The owner's HC reference has not been released yet: Revive(2)
            // must still reject this socket after permanent removal.
            health_check->Revive(2);
            EXPECT_TRUE(owner->Failed());
        }
        EXPECT_EQ(2, owner->nref());
        EXPECT_EQ(-1, owner->ReleaseAdditionalReference());
        EXPECT_EQ(2, owner->nref());
        owner.reset();
        health_check.reset();
        EXPECT_EQ(-1, brpc::Socket::Status(id));
    }
}

TEST_F(SocketTest, removal_before_failure_prevents_revival) {
    QuietRevival user;
    brpc::SocketOptions options;
    options.user = &user;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
    ASSERT_EQ(0, ptr->ReleaseAdditionalReference());
    ASSERT_EQ(0, ptr->SetFailed());
    ptr->Revive(1);
    EXPECT_TRUE(ptr->Failed());
    EXPECT_EQ(1, ptr->nref());
    ptr.reset();
    EXPECT_EQ(-1, brpc::Socket::Status(id));
}

struct RemovalRace {
    explicit RemovalRace(brpc::Socket* s) : socket(s), ready(2) {}
    brpc::Socket* socket;
    bthread::CountdownEvent ready;
};

static void* ReleaseAdditionalReferenceInThread(void* arg) {
    RemovalRace* race = static_cast<RemovalRace*>(arg);
    race->ready.signal();
    race->ready.wait();
    race->socket->ReleaseAdditionalReference();
    return nullptr;
}

TEST_F(SocketTest, concurrent_removal_and_revival) {
    QuietRevival user;
    for (int i = 0; i < 200; ++i) {
        SCOPED_TRACE(i);
        brpc::SocketOptions options;
        options.user = &user;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
        brpc::SocketUniquePtr owner;
        brpc::SocketUniquePtr health_check;
        ASSERT_EQ(0, brpc::Socket::Address(id, &owner));
        ASSERT_EQ(0, brpc::Socket::Address(id, &health_check));
        ASSERT_EQ(0, owner->SetFailed());
        RemovalRace race(owner.get());
        pthread_t tid;
        ASSERT_EQ(0, pthread_create(&tid, nullptr,
                                    ReleaseAdditionalReferenceInThread,
                                    &race));
        race.ready.signal();
        race.ready.wait();
        health_check->Revive(2);
        ASSERT_EQ(0, pthread_join(tid, nullptr));
        EXPECT_EQ(2, owner->nref());
        owner.reset();
        health_check.reset();
        EXPECT_EQ(-1, brpc::Socket::Status(id));
    }
}

TEST_F(SocketTest, client_binding_ipv6_connect) {
    butil::EndPoint point;
    ASSERT_EQ(0, butil::str2endpoint("[::1]:0", &point));
    butil::fd_guard listening_fd(butil::tcp_listen(point));
    ASSERT_GE(listening_fd, 0) << berror();
    ASSERT_EQ(0, butil::get_local_side(listening_fd, &point));
    brpc::SocketOptions options;
    options.remote_side = point;
    // This port is already occupied by the listener. Binding must use port 0.
    options.local_side = point;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
    for (int i = 0; i < 2; ++i) {
        const timespec deadline = butil::milliseconds_from_now(1000);
        butil::fd_guard fd(ptr->Connect(&deadline, nullptr, nullptr));
        ASSERT_GE(fd, 0) << berror();
        butil::EndPoint actual;
        ASSERT_EQ(0, butil::get_local_side(fd, &actual));
        sockaddr_storage addr{};
        ASSERT_EQ(0, butil::endpoint2sockaddr(actual, &addr));
        ASSERT_EQ(AF_INET6, addr.ss_family);
        const sockaddr_in6* in6 = reinterpret_cast<const sockaddr_in6*>(&addr);
        ASSERT_TRUE(IN6_IS_ADDR_LOOPBACK(&in6->sin6_addr));
        ASSERT_NE(0, in6->sin6_port);
    }
}

TEST_F(SocketTest, client_binding_uds_connect) {
    butil::ScopedTempDir dir;
    ASSERT_TRUE(dir.CreateUniqueTempDir());
    // Deliberately use different path lengths for bind() and connect().
    const std::string server = "unix:" + dir.path().Append("server-long.sock").value();
    const std::string client = "unix:" + dir.path().Append("c.sock").value();
    brpc::SocketOptions options;
    ASSERT_EQ(0, butil::str2endpoint(server.c_str(), &options.remote_side));
    ASSERT_EQ(0, butil::str2endpoint(client.c_str(), &options.local_side));
    butil::fd_guard listening_fd(butil::tcp_listen(options.remote_side));
    ASSERT_GE(listening_fd, 0) << berror();
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
    const timespec deadline = butil::milliseconds_from_now(1000);
    butil::fd_guard fd(ptr->Connect(&deadline, nullptr, nullptr));
    ASSERT_GE(fd, 0) << berror();
    butil::EndPoint actual;
    ASSERT_EQ(0, butil::get_local_side(fd, &actual));
    ASSERT_EQ(AF_UNIX, butil::get_endpoint_type(actual));
    ASSERT_STREQ(client.c_str(), butil::endpoint2str(actual).c_str());
}

#if defined(OS_LINUX)
TEST_F(SocketTest, keep_client_bind_after_revive) {
    int kCheckInterval = 1;
    butil::EndPoint point;
    butil::fd_guard listening_fd;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &listening_fd));

    butil::EndPoint bind_point;
    // A distinct loopback source address (127.0.0.2) is used so that
    // getsockname() can tell whether the explicit bind() actually happened: the
    // kernel would pick 127.0.0.1 as the source for a 127.0.0.1 destination when
    // no bind() is performed. This relies on the whole 127/8 being loopback,
    // which is Linux specific.
    ASSERT_EQ(0, str2endpoint("127.0.0.2:0", &bind_point));

    brpc::SocketId id = 8888;
    brpc::SocketOptions options;
    options.remote_side = point;
    // The explicitly configured client source address (ChannelOptions::client_host).
    options.local_side = bind_point;
    options.health_check_interval_s = kCheckInterval;
    options.on_edge_triggered_events = DoNothingOnEdgeTriggeredEvents;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));

    brpc::Socket* s = nullptr;
    {
        // `WaitAndReset' inside the health check waits until nref drops back
        // to 2, thus no SocketUniquePtr may be held across `SetFailed'.
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        s = ptr.get();
    }
    ASSERT_EQ(-1, s->fd());

    // First connection: must bind to the configured source IP.
    butil::IOBuf src;
    src.append("hello");
    ASSERT_EQ(0, s->Write(&src));
    int64_t start_time = butil::cpuwide_time_us();
    while (s->fd() < 0) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L);
    }
    ASSERT_EQ(bind_point.ip, s->local_side().ip);

    // Fail the Socket and wait for the health check to revive it. This runs
    // `WaitAndReset` which clears the runtime endpoint, not the binding config.
    ASSERT_EQ(0, s->SetFailed());
    start_time = butil::cpuwide_time_us();
    while (brpc::Socket::Status(id) != 0) {
        bthread_usleep(1000);
        ASSERT_LT(butil::cpuwide_time_us(),
                  start_time + kCheckInterval * 1000000L + 1000000L);
    }

    ASSERT_EQ(butil::EndPoint(), s->local_side());
    ASSERT_EQ(bind_point, s->_bind_local_side);

    // Reconnect on demand and verify the explicit source IP is still bound.
    butil::EndPoint local_after_revive;
    {
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        butil::IOBuf src2;
        src2.append("world");
        ASSERT_EQ(0, ptr->Write(&src2));
        start_time = butil::cpuwide_time_us();
        while (ptr->fd() < 0) {
            bthread_usleep(1000);
            ASSERT_LT(butil::cpuwide_time_us(), start_time + 1000000L);
        }
        local_after_revive = ptr->local_side();
    }
    ASSERT_EQ(bind_point.ip, local_after_revive.ip);

    s->ReleaseHCRelatedReference();
    // Must close the listening fd before SetFailed, otherwise the health
    // check still has chance to get reconnected and revive the id.
    listening_fd.reset(-1);
    ASSERT_EQ(0, brpc::Socket::SetFailed(id));
}
#endif  // OS_LINUX

void* Writer(void* void_arg) {
    WriterArg* arg = static_cast<WriterArg*>(void_arg);
    brpc::SocketUniquePtr sock;
    if (brpc::Socket::Address(arg->socket_id, &sock) < 0) {
        printf("Fail to address SocketId=%" PRIu64 "\n", arg->socket_id);
        return nullptr;
    }
    char buf[32];
    for (size_t i = 0; i < arg->times; ++i) {
        snprintf(buf, sizeof(buf), "%0" BAIDU_SYMBOLSTR(NUMBER_WIDTH) "lu",
                 i + arg->offset);
        butil::IOBuf src;
        src.append(buf);
        if (sock->Write(&src) != 0) {
            if (errno == brpc::EOVERCROWDED) {
                // The buf is full, sleep a while and retry.
                bthread_usleep(1000);
                --i;
                continue;
            }
            printf("Fail to write into SocketId=%" PRIu64 ", %s\n",
                   arg->socket_id, berror());
            break;
        }
    }
    return nullptr;
}

TEST_F(SocketTest, multi_threaded_write) {
    const size_t REP = 20000;
    int fds[2];
    for (int k = 0; k < 2; ++k) {
        printf("Round %d\n", k + 1);
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        pthread_t th[8];
        WriterArg args[ARRAY_SIZE(th)];
        std::vector<size_t> result;
        result.reserve(ARRAY_SIZE(th) * REP);

        brpc::SocketId id = 8888;
        butil::EndPoint dummy;
        ASSERT_EQ(0, str2endpoint("192.168.1.26:8080", &dummy));
        brpc::SocketOptions options;
        options.fd = fds[1];
        options.remote_side = dummy;
        options.user = new CheckRecycle;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr s;
        ASSERT_EQ(0, brpc::Socket::Address(id, &s));    
        s->_ssl_state = brpc::SSL_OFF;
        global_sock = s.get();
        ASSERT_TRUE(s.get());
        ASSERT_EQ(fds[1], s->fd());
        ASSERT_EQ(dummy, s->remote_side());
        ASSERT_EQ(id, s->id());
        butil::make_non_blocking(fds[0]);

        for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
            args[i].times = REP;
            args[i].offset = i * REP;
            args[i].socket_id = id;
            ASSERT_EQ(0, pthread_create(&th[i], nullptr, Writer, &args[i]));
        }

        if (k == 1) {
            printf("sleep 100ms to block writers\n");
            bthread_usleep(100000);
        }
        
        butil::IOPortal dest;
        const int64_t start_time = butil::cpuwide_time_us();
        for (;;) {
            ssize_t nr = dest.append_from_file_descriptor(fds[0], 32768);
            if (nr < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if (EAGAIN != errno) {
                    ASSERT_EQ(EAGAIN, errno) << berror();
                }
                bthread_usleep(1000);
                if (butil::cpuwide_time_us() >= start_time + 2000000L) {
                    LOG(FATAL) << "Wait too long!";
                    break;
                }
                continue;
            }
            while (dest.length() >= NUMBER_WIDTH) {
                char buf[NUMBER_WIDTH + 1];
                dest.copy_to(buf, NUMBER_WIDTH);
                buf[sizeof(buf)-1] = 0;
                result.push_back(strtol(buf, nullptr, 10));
                dest.pop_front(NUMBER_WIDTH);
            }
            if (result.size() >= REP * ARRAY_SIZE(th)) {
                break;
            }
        }
        for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
            ASSERT_EQ(0, pthread_join(th[i], nullptr));
        }
        ASSERT_TRUE(dest.empty());
        bthread::g_task_control->print_rq_sizes(std::cout);
        std::cout << std::endl;

        ASSERT_EQ(REP * ARRAY_SIZE(th), result.size()) 
            << "write_head=" << s->_write_head;
        std::sort(result.begin(), result.end());
        result.resize(std::unique(result.begin(),
                                  result.end()) - result.begin());
        ASSERT_EQ(REP * ARRAY_SIZE(th), result.size());
        ASSERT_EQ(0UL, *result.begin());
        ASSERT_EQ(REP * ARRAY_SIZE(th) - 1, *(result.end() - 1));

        ASSERT_EQ(0, s->SetFailed());
        s.release()->Dereference();
        ASSERT_EQ((brpc::Socket*)nullptr, global_sock);
        close(fds[0]);
    }
}

struct SocketHandoffState {
    unsigned next = 0;
    unsigned mismatches = 0;
};

class HandoffMessage : public brpc::SocketMessage {
public:
    HandoffMessage(SocketHandoffState* state, unsigned expected)
        : _state(state), _expected(expected) {}

    butil::Status AppendAndDestroySelf(
        butil::IOBuf*, brpc::Socket* socket) override {
        if (socket) {
            _state->mismatches += (_state->next != _expected);
            ++_state->next;
        }
        delete this;
        return butil::Status();
    }

private:
    SocketHandoffState* _state;
    unsigned _expected;
};

TEST_F(SocketTest, idle_writer_handoff) {
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    butil::fd_guard peer(fds[0]);
    brpc::SocketOptions options;
    options.fd = fds[1];
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));

    SocketHandoffState state;
    const unsigned rounds = 1000;
    butil::atomic<unsigned> turn(0);
    bool succeeded[2] = {true, true};
    std::thread writers[2];
    for (unsigned p = 0; p < 2; ++p) {
        writers[p] = std::thread([&, p] {
            for (unsigned i = 0; i < rounds; ++i) {
                // This schedules successive writers without synchronizing
                // their callback state; the write queue must publish it.
                while (turn.load(butil::memory_order_relaxed) != p) {
                    std::this_thread::yield();
                }
                // An empty message keeps the write synchronous, so each
                // writer takes over an empty queue from the previous writer.
                brpc::SocketMessagePtr<> message(
                    new HandoffMessage(&state, 2 * i + p));
                succeeded[p] &= (socket->Write(message) == 0);
                turn.store(1 - p, butil::memory_order_relaxed);
            }
        });
    }
    for (auto& writer : writers) {
        writer.join();
    }
    EXPECT_TRUE(succeeded[0]);
    EXPECT_TRUE(succeeded[1]);
    EXPECT_EQ(2 * rounds, state.next);
    EXPECT_EQ(0u, state.mismatches);
    EXPECT_EQ(nullptr, socket->_write_head.load(butil::memory_order_relaxed));
    ASSERT_EQ(0, socket->SetFailed());
}

void* FastWriter(void* void_arg) {
    WriterArg* arg = static_cast<WriterArg*>(void_arg);
    brpc::SocketUniquePtr sock;
    if (brpc::Socket::Address(arg->socket_id, &sock) < 0) {
        printf("Fail to address SocketId=%" PRIu64 "\n", arg->socket_id);
        return nullptr;
    }
    char buf[] = "hello reader side!";
    int64_t begin_ts = butil::cpuwide_time_us();
    int64_t nretry = 0;
    size_t c = 0;
    for (; c < arg->times; ++c) {
        butil::IOBuf src;
        src.append(buf, 16);
        if (sock->Write(&src) != 0) {
            if (errno == brpc::EOVERCROWDED) {
                // The buf is full, sleep a while and retry.
                bthread_usleep(1000);
                --c;
                ++nretry;
                continue;
            }
            printf("Fail to write into SocketId=%" PRIu64 ", %s\n",
                   arg->socket_id, berror());
            break;
        }
    }
    int64_t end_ts = butil::cpuwide_time_us();
    int64_t total_time = end_ts - begin_ts;
    printf("total=%ld count=%ld nretry=%ld\n",
           (long)total_time * 1000/ c, (long)c, (long)nretry);
    return nullptr;
}

struct ReaderArg {
    int fd;
    size_t nread;
};

void* reader(void* void_arg) {
    ReaderArg* arg = static_cast<ReaderArg*>(void_arg);
    const size_t LEN = 32768;
    char* buf = (char*)malloc(LEN);
    while (1) {
        ssize_t nr = read(arg->fd, buf, LEN);
        if (nr < 0) {
            printf("Fail to read, %m\n");
            break;
        } else if (nr == 0) {
            printf("Far end closed\n");
            break;
        }
        arg->nread += nr;
    }
    free(buf);
    return nullptr;
}

TEST_F(SocketTest, multi_threaded_write_perf) {
    const size_t REP = 1000000000;
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    bthread_t th[3];
    WriterArg args[ARRAY_SIZE(th)];

    brpc::SocketId id = 8888;
    butil::EndPoint dummy;
    ASSERT_EQ(0, str2endpoint("192.168.1.26:8080", &dummy));
    brpc::SocketOptions options;
    options.fd = fds[1];
    options.remote_side = dummy;
    options.user = new CheckRecycle;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr s;
    ASSERT_EQ(0, brpc::Socket::Address(id, &s));
    s->_ssl_state = brpc::SSL_OFF;
    ASSERT_EQ(2, brpc::NRefOfVRef(s->_versioned_ref));
    global_sock = s.get();
    ASSERT_TRUE(s.get());
    ASSERT_EQ(fds[1], s->fd());
    ASSERT_EQ(dummy, s->remote_side());
    ASSERT_EQ(id, s->id());

    for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
        args[i].times = REP;
        args[i].offset = i * REP;
        args[i].socket_id = id;
        bthread_start_background(&th[i], nullptr, FastWriter, &args[i]);
    }

    pthread_t rth;
    ReaderArg reader_arg = { fds[0], 0 };
    pthread_create(&rth, nullptr, reader, &reader_arg);

    butil::Timer tm;
    ProfilerStart("write.prof");
    const uint64_t old_nread = reader_arg.nread;
    tm.start();
    sleep(2);
    tm.stop();
    const uint64_t new_nread = reader_arg.nread;
    ProfilerStop();

    printf("tp=%" PRIu64 "M/s\n", (new_nread - old_nread) / tm.u_elapsed());
    
    for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
        args[i].times = 0;
    }
    for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
        ASSERT_EQ(0, bthread_join(th[i], nullptr));
    }
    ASSERT_EQ(0, s->SetFailed());
    s.release()->Dereference();
    pthread_join(rth, nullptr);
    ASSERT_EQ((brpc::Socket*)nullptr, global_sock);
    close(fds[0]);
}

void GetKeepaliveValue(int fd,
                       int& keepalive,
                       int& keepalive_idle,
                       int& keepalive_interval,
                       int& keepalive_count) {
    {
        socklen_t len = sizeof(keepalive);
        ASSERT_EQ(0, getsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, &len));

    }

    {
        socklen_t len = sizeof(keepalive_idle);
#if defined(OS_MACOSX)
        ASSERT_EQ(0, getsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &keepalive_idle, &len));
#elif defined(OS_LINUX)
        ASSERT_EQ(0, getsockopt(fd, SOL_TCP, TCP_KEEPIDLE, &keepalive_idle, &len));
#endif
    }

    {
        socklen_t len = sizeof(keepalive_interval);
#if defined(OS_MACOSX)
        ASSERT_EQ(0, getsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &keepalive_interval, &len));
#elif defined(OS_LINUX)
        ASSERT_EQ(0, getsockopt(fd, SOL_TCP, TCP_KEEPINTVL, &keepalive_interval, &len));
#endif
    }

    {
        socklen_t len = sizeof(keepalive_count);
#if defined(OS_MACOSX)
        ASSERT_EQ(0, getsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &keepalive_count, &len));
#elif defined(OS_LINUX)
        ASSERT_EQ(0, getsockopt(fd, SOL_TCP, TCP_KEEPCNT, &keepalive_count, &len));
#endif
    }
}

void CheckNoKeepalive(int fd) {
    int keepalive = -1;
    socklen_t len = sizeof(keepalive);
    ASSERT_EQ(0, getsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, &len));
    ASSERT_EQ(0, keepalive);
}

void CheckKeepalive(int fd,
                    bool expected_keepalive,
                    int expected_keepalive_idle,
                    int expected_keepalive_interval,
                    int expected_keepalive_count) {

    int keepalive = -1;
    int keepalive_idle = -1;
    int keepalive_interval = -1;
    int keepalive_count = -1;
    GetKeepaliveValue(fd, keepalive, keepalive_idle,
                      keepalive_interval, keepalive_count);
    if (expected_keepalive) {
        ASSERT_LT(0, keepalive);
    } else {
        ASSERT_EQ(0, keepalive);
        return;
    }
    ASSERT_EQ(expected_keepalive_idle, keepalive_idle);
    ASSERT_EQ(expected_keepalive_interval, keepalive_interval);
    ASSERT_EQ(expected_keepalive_count, keepalive_count);
}

TEST_F(SocketTest, derived_socket_connection_options) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_socket_keepalive = true;
    brpc::FLAGS_socket_keepalive_idle_s = 101;
    brpc::FLAGS_socket_keepalive_interval_s = 102;
    brpc::FLAGS_socket_keepalive_count = 103;
    brpc::FLAGS_socket_tcp_user_timeout_ms = 104;
    brpc::SocketOptions options;
    butil::fd_guard listening_fd;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&options.remote_side, &listening_fd));
    options.keepalive_options.emplace();
    options.keepalive_options->keepalive_idle_s = 11;
    options.keepalive_options->keepalive_interval_s = 12;
    options.keepalive_options->keepalive_count = 13;
    options.tcp_user_timeout_ms = 1400;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
    for (int pooled = 0; pooled < 2; ++pooled) {
        SCOPED_TRACE(pooled);
        brpc::SocketUniquePtr child;
        ASSERT_EQ(0, pooled ? ptr->GetPooledSocket(&child)
                            : ptr->GetShortSocket(&child));
        BRPC_SCOPE_EXIT { child->SetFailed(); };
        const timespec deadline = butil::milliseconds_from_now(1000);
        butil::fd_guard fd(child->Connect(&deadline, nullptr, nullptr));
        ASSERT_GE(fd, 0) << berror();
        ASSERT_EQ(0, child->ResetFileDescriptor(fd.release()));
        ASSERT_NO_FATAL_FAILURE(CheckKeepalive(child->fd(), true, 11, 12, 13));
#if defined(OS_LINUX)
        int timeout_ms = 0;
        socklen_t len = sizeof(timeout_ms);
        ASSERT_EQ(0, getsockopt(child->fd(), IPPROTO_TCP, TCP_USER_TIMEOUT,
                               &timeout_ms, &len));
        EXPECT_EQ(options.tcp_user_timeout_ms, timeout_ms);
#endif
    }
}

struct SocketBufferValues {
    int recv_buffer;
    int send_buffer;

    SocketBufferValues() : recv_buffer(0), send_buffer(0) {}
};

void GetSocketBufferValues(int fd, SocketBufferValues* values) {
    socklen_t len = sizeof(values->recv_buffer);
    ASSERT_EQ(0, getsockopt(fd, SOL_SOCKET, SO_RCVBUF,
                            &values->recv_buffer, &len));
    len = sizeof(values->send_buffer);
    ASSERT_EQ(0, getsockopt(fd, SOL_SOCKET, SO_SNDBUF,
                            &values->send_buffer, &len));
}

void SetReferenceSocketBufferValues(int fd, int buffer_size) {
    if (buffer_size <= 0) {
        return;
    }
    ASSERT_EQ(0, setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer_size,
                            sizeof(buffer_size)));
    ASSERT_EQ(0, setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer_size,
                            sizeof(buffer_size)));
}

struct SocketBufferReference {
    SocketBufferValues listener;
    SocketBufferValues client;
    SocketBufferValues accepted;
};

void GetExpectedSocketBufferValues(int listener_buffer_size,
                                   int client_buffer_size,
                                   SocketBufferReference* expected) {
    // Compare sockets at the same TCP lifecycle stage. On macOS, the kernel
    // can adjust buffer sizes when a connection is established, so an unused
    // socket's getsockopt() values are not a valid connected-socket baseline.
    butil::fd_guard listener(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_GE(listener, 0);
    ASSERT_NO_FATAL_FAILURE(
        SetReferenceSocketBufferValues(listener, listener_buffer_size));
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(0, bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)));
    ASSERT_EQ(0, listen(listener, 1));
    socklen_t addr_len = sizeof(addr);
    ASSERT_EQ(0, getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &addr_len));
    ASSERT_NO_FATAL_FAILURE(GetSocketBufferValues(listener, &expected->listener));

    butil::fd_guard client(socket(AF_INET, SOCK_STREAM, 0));
    ASSERT_GE(client, 0);
    ASSERT_NO_FATAL_FAILURE(
        SetReferenceSocketBufferValues(client, client_buffer_size));
    ASSERT_EQ(0, connect(client, reinterpret_cast<sockaddr*>(&addr), addr_len));
    butil::fd_guard accepted(accept(listener, nullptr, nullptr));
    ASSERT_GE(accepted, 0);
    ASSERT_NO_FATAL_FAILURE(GetSocketBufferValues(client, &expected->client));
    ASSERT_NO_FATAL_FAILURE(GetSocketBufferValues(accepted, &expected->accepted));
}

void CheckSocketBufferValues(int fd, const SocketBufferValues& expected) {
    SocketBufferValues actual;
    GetSocketBufferValues(fd, &actual);
    ASSERT_EQ(expected.recv_buffer, actual.recv_buffer);
    ASSERT_EQ(expected.send_buffer, actual.send_buffer);
}

TEST_F(SocketTest, keepalive) {
    int default_keepalive = 0;
    int default_keepalive_idle = 0;
    int default_keepalive_interval = 0;
    int default_keepalive_count = 0;
    {
        butil::fd_guard sockfd(socket(AF_INET, SOCK_STREAM, 0));
        ASSERT_GT(sockfd, 0);
        GetKeepaliveValue(sockfd, default_keepalive, default_keepalive_idle,
                          default_keepalive_interval, default_keepalive_count);
    }

    // Disable keepalive.
    {
        int sockfd = socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_GT(sockfd, 0);
        brpc::SocketOptions options;
        options.fd = sockfd;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckNoKeepalive(ptr->fd());
        ASSERT_EQ(0, ptr->SetFailed());
    }

    int keepalive_idle = 1;
    int keepalive_interval = 2;
    int keepalive_count = 2;
    // Enable keepalive.
    {
        int sockfd = socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_GT(sockfd, 0);
        brpc::SocketOptions options;
        options.fd = sockfd;
        options.keepalive_options.emplace();
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckKeepalive(ptr->fd(), true, default_keepalive_idle,
                       default_keepalive_interval, default_keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    // Enable keepalive and set keepalive idle.
    {
        int sockfd = socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_GT(sockfd, 0);
        brpc::SocketOptions options;
        options.fd = sockfd;
        options.keepalive_options.emplace();
        options.keepalive_options->keepalive_idle_s = keepalive_idle;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckKeepalive(ptr->fd(), true, keepalive_idle,
                       default_keepalive_interval,
                       default_keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    // Enable keepalive and set keepalive interval.
    {
        int sockfd = socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_GT(sockfd, 0);
        brpc::SocketOptions options;
        options.fd = sockfd;
        options.keepalive_options.emplace();
        options.keepalive_options->keepalive_interval_s = keepalive_interval;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckKeepalive(ptr->fd(), true, default_keepalive_idle,
                       keepalive_interval, default_keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    // Enable keepalive and set keepalive count.
    {
        int sockfd = socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_GT(sockfd, 0);
        brpc::SocketOptions options;
        options.fd = sockfd;
        options.keepalive_options.emplace();
        options.keepalive_options->keepalive_count = keepalive_count;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckKeepalive(ptr->fd(), true, default_keepalive_idle,
                       default_keepalive_interval, keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    // Enable keepalive and set keepalive idle, interval, count.
    {
        int sockfd = socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_GT(sockfd, 0);
        brpc::SocketOptions options;
        options.fd = sockfd;
        options.keepalive_options.emplace();
        options.keepalive_options->keepalive_idle_s = keepalive_idle;
        options.keepalive_options->keepalive_interval_s = keepalive_interval;
        options.keepalive_options->keepalive_count = keepalive_count;
        brpc::SocketId id;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckKeepalive(ptr->fd(), true, keepalive_idle,
                       keepalive_interval, keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }
}

TEST_F(SocketTest, keepalive_input_message) {
    // It is intentionally never deleted; mark it so it is not a reported leak.
    brpc::Acceptor* messenger = new brpc::Acceptor;
    ANNOTATE_LEAKING_OBJECT_PTR(messenger);
    butil::EndPoint point;
    butil::fd_guard listening_fd_guard;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &listening_fd_guard));
    // `StartAccept' takes over the fd below.
    const int listening_fd = listening_fd_guard.release();
    ASSERT_EQ(0, butil::make_non_blocking(listening_fd));
    ASSERT_EQ(0, messenger->StartAccept(listening_fd, -1, nullptr, false));

    int default_keepalive = 0;
    int default_keepalive_idle = 0;
    int default_keepalive_interval = 0;
    int default_keepalive_count = 0;
    {
        butil::fd_guard sockfd(socket(AF_INET, SOCK_STREAM, 0));
        ASSERT_GT(sockfd, 0);
        GetKeepaliveValue(sockfd, default_keepalive, default_keepalive_idle,
                          default_keepalive_interval, default_keepalive_count);
    }

    // Disable keepalive.
    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;
        ASSERT_GT(ptr->fd(), 0);
        CheckNoKeepalive(ptr->fd());
        ASSERT_EQ(0, ptr->SetFailed());
    }

    // Enable keepalive.
    brpc::FLAGS_socket_keepalive = true;
    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;
        ASSERT_GT(ptr->fd(), 0);
        CheckKeepalive(ptr->fd(), true, default_keepalive_idle,
                       default_keepalive_interval, default_keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    // Enable keepalive and set keepalive idle.
    brpc::FLAGS_socket_keepalive_idle_s = 10;
    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;
        ASSERT_GT(ptr->fd(), 0);
        CheckKeepalive(ptr->fd(), true, brpc::FLAGS_socket_keepalive_idle_s,
                       default_keepalive_interval, default_keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    // Enable keepalive and set keepalive idle, interval.
    brpc::FLAGS_socket_keepalive_interval_s = 10;
    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;
        ASSERT_GT(ptr->fd(), 0);
        CheckKeepalive(ptr->fd(), true, brpc::FLAGS_socket_keepalive_idle_s,
                       brpc::FLAGS_socket_keepalive_interval_s, default_keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    // Enable keepalive and set keepalive idle, interval, count.
    brpc::FLAGS_socket_keepalive_count = 10;
    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;
        ASSERT_GT(ptr->fd(), 0);
        CheckKeepalive(ptr->fd(), true, brpc::FLAGS_socket_keepalive_idle_s,
                       brpc::FLAGS_socket_keepalive_interval_s,
                       brpc::FLAGS_socket_keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    // Options of keepalive set by user have priority over Gflags.
    int keepalive_idle = 2;
    int keepalive_interval = 2;
    int keepalive_count = 2;
    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        options.keepalive_options.emplace();
        options.keepalive_options->keepalive_idle_s = keepalive_idle;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;
        ASSERT_GT(ptr->fd(), 0);
        CheckKeepalive(ptr->fd(), true, keepalive_idle,
                       brpc::FLAGS_socket_keepalive_interval_s,
                       brpc::FLAGS_socket_keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        options.keepalive_options.emplace();
        options.keepalive_options->keepalive_interval_s = keepalive_interval;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;
        ASSERT_GT(ptr->fd(), 0);
        CheckKeepalive(ptr->fd(), true, brpc::FLAGS_socket_keepalive_idle_s,
                       keepalive_interval, brpc::FLAGS_socket_keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        options.keepalive_options.emplace();
        options.keepalive_options->keepalive_count = keepalive_count;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;
        ASSERT_GT(ptr->fd(), 0);
        CheckKeepalive(ptr->fd(), true, brpc::FLAGS_socket_keepalive_idle_s,
                       brpc::FLAGS_socket_keepalive_interval_s, keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        options.keepalive_options.emplace();
        options.keepalive_options->keepalive_idle_s = keepalive_idle;
        options.keepalive_options->keepalive_interval_s = keepalive_interval;
        options.keepalive_options->keepalive_count = keepalive_count;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;
        ASSERT_GT(ptr->fd(), 0);
        CheckKeepalive(ptr->fd(), true, keepalive_idle,
                       keepalive_interval, keepalive_count);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    messenger->StopAccept(0);
    messenger->Join();
    ASSERT_EQ(-1, messenger->listened_fd());
    ASSERT_EQ(-1, fcntl(listening_fd, F_GETFD));
    ASSERT_EQ(EBADF, errno);
}

TEST_F(SocketTest, socket_buffer_options_before_connect) {
    gflags::FlagSaver flag_saver;
    const int buffer_size = 256 * 1024;
    brpc::FLAGS_socket_recv_buffer_size = buffer_size;
    brpc::FLAGS_socket_send_buffer_size = buffer_size;

    SocketBufferReference expected;
    ASSERT_NO_FATAL_FAILURE(GetExpectedSocketBufferValues(0, buffer_size, &expected));

    butil::EndPoint point;
    butil::fd_guard listening_fd;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &listening_fd));

    brpc::SocketOptions options;
    options.remote_side = point;
    brpc::SocketId id = brpc::INVALID_SOCKET_ID;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));

    brpc::SocketUniquePtr ptr;
    ASSERT_EQ(0, brpc::Socket::Address(id, &ptr)) << "id=" << id;

    const timespec duetime = butil::milliseconds_from_now(1000);
    butil::fd_guard connected_fd(ptr->Connect(&duetime, nullptr, nullptr));
    ASSERT_GT(connected_fd, 0);
    CheckSocketBufferValues(connected_fd, expected.client);

    ASSERT_EQ(0, ptr->SetFailed());
}

TEST_F(SocketTest, socket_buffer_options_before_accept) {
    gflags::FlagSaver flag_saver;
    const int buffer_size = 256 * 1024;
    brpc::FLAGS_socket_recv_buffer_size = buffer_size;
    brpc::FLAGS_socket_send_buffer_size = buffer_size;

    SocketBufferReference expected;
    ASSERT_NO_FATAL_FAILURE(
        GetExpectedSocketBufferValues(buffer_size, buffer_size / 2, &expected));

    butil::EndPoint point;
    ASSERT_EQ(0, str2endpoint("127.0.0.1:0", &point));
    brpc::Server server;
    ASSERT_EQ(0, server.Start(point, nullptr));
    point = server.listen_address();

    brpc::Acceptor* messenger =
        brpc::ServerPrivateAccessor(&server).acceptor();
    ASSERT_TRUE(messenger != nullptr);
    ASSERT_GT(messenger->listened_fd(), 0);
    CheckSocketBufferValues(messenger->listened_fd(), expected.listener);

    // Accepted sockets should inherit the listener's buffer sizes, not use
    // the flags at accept time.
    brpc::FLAGS_socket_recv_buffer_size = buffer_size / 2;
    brpc::FLAGS_socket_send_buffer_size = buffer_size / 2;

    brpc::SocketOptions options;
    options.remote_side = point;
    options.connect_on_create = true;
    brpc::SocketId id = brpc::INVALID_SOCKET_ID;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));

    // ConnectionCount includes reserved slots before the accepted sockets
    // have been inserted into the connection map. Wait for publication, not
    // just for the connection slot to be acquired.
    std::vector<brpc::SocketId> connections;
    int64_t deadline = butil::cpuwide_time_us() + 5000000L;
    for (;;) {
        messenger->ListConnections(&connections);
        if (!connections.empty()) {
            break;
        }
        ASSERT_LT(butil::cpuwide_time_us(), deadline)
            << "Timed out waiting for the accepted socket to be published";
        bthread_usleep(1000);
    }
    ASSERT_EQ(1ul, connections.size());

    {
        brpc::SocketUniquePtr accepted_socket;
        ASSERT_EQ(0, brpc::Socket::Address(connections[0], &accepted_socket));
        ASSERT_GT(accepted_socket->fd(), 0);
        CheckSocketBufferValues(accepted_socket->fd(), expected.accepted);
        ASSERT_EQ(0, accepted_socket->SetFailed());
    }

    {
        brpc::SocketUniquePtr client_socket;
        ASSERT_EQ(0, brpc::Socket::Address(id, &client_socket));
        ASSERT_EQ(0, client_socket->SetFailed());
    }
    server.Stop(0);
    server.Join();
}

#if defined(OS_LINUX)
void CheckTCPUserTimeout(int fd, int expect_tcp_user_timeout) {
    int tcp_user_timeout = 0;
    socklen_t len = sizeof(tcp_user_timeout);
    ASSERT_EQ(0, getsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &tcp_user_timeout, &len) );
    ASSERT_EQ(tcp_user_timeout, expect_tcp_user_timeout);
}

TEST_F(SocketTest, tcp_user_timeout) {
    // It is intentionally never deleted; mark it so it is not a reported leak.
    brpc::Acceptor* messenger = new brpc::Acceptor;
    ANNOTATE_LEAKING_OBJECT_PTR(messenger);
    butil::EndPoint point;
    butil::fd_guard listening_fd_guard;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&point, &listening_fd_guard));
    // `StartAccept' takes over the fd below.
    const int listening_fd = listening_fd_guard.release();
    ASSERT_EQ(0, butil::make_non_blocking(listening_fd));
    ASSERT_EQ(0, messenger->StartAccept(listening_fd, -1, nullptr, false));

    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckTCPUserTimeout(ptr->fd(), 0);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    {
        int tcp_user_timeout_ms = 1000;
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        options.tcp_user_timeout_ms = tcp_user_timeout_ms;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::Socket::Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckTCPUserTimeout(ptr->fd(), tcp_user_timeout_ms);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    brpc::FLAGS_socket_tcp_user_timeout_ms = 2000;
    {
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckTCPUserTimeout(ptr->fd(), brpc::FLAGS_socket_tcp_user_timeout_ms);
        ASSERT_EQ(0, ptr->SetFailed());
    }
    {
        int tcp_user_timeout_ms = 3000;
        brpc::SocketOptions options;
        options.remote_side = point;
        options.connect_on_create = true;
        options.tcp_user_timeout_ms = tcp_user_timeout_ms;
        brpc::SocketId id = brpc::INVALID_SOCKET_ID;
        ASSERT_EQ(0, brpc::get_or_new_client_side_messenger()->Create(options, &id));
        brpc::SocketUniquePtr ptr;
        ASSERT_EQ(0, brpc::Socket::Address(id, &ptr));
        CheckTCPUserTimeout(ptr->fd(), tcp_user_timeout_ms);
        ASSERT_EQ(0, ptr->SetFailed());
    }

    messenger->StopAccept(0);
    messenger->Join();
    ASSERT_EQ(-1, messenger->listened_fd());
    ASSERT_EQ(-1, fcntl(listening_fd, F_GETFD));
    ASSERT_EQ(EBADF, errno);
}
#endif

int HandleSocketSuccessWrite(bthread_id_t id, void* data, int error_code,
    const std::string& error_text) {
    auto success_count = static_cast<size_t*>(data);
    EXPECT_NE(nullptr, success_count);
    EXPECT_EQ(0, error_code);
    ++(*success_count);
    CHECK_EQ(0, bthread_id_unlock_and_destroy(id));
    return 0;
}

TEST_F(SocketTest, notify_on_success) {
    const size_t REP = 10000;
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));

    brpc::SocketId id = 8888;
    butil::EndPoint dummy;
    ASSERT_EQ(0, str2endpoint("192.168.1.26:8080", &dummy));
    brpc::SocketOptions options;
    options.fd = fds[1];
    options.remote_side = dummy;
    options.user = new CheckRecycle;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr s;
    ASSERT_EQ(0, brpc::Socket::Address(id, &s));
    s->_ssl_state = brpc::SSL_OFF;
    ASSERT_EQ(2, brpc::NRefOfVRef(s->_versioned_ref));
    global_sock = s.get();
    ASSERT_TRUE(s.get());
    ASSERT_EQ(fds[1], s->fd());
    ASSERT_EQ(dummy, s->remote_side());
    ASSERT_EQ(id, s->id());

    pthread_t rth;
    ReaderArg reader_arg = { fds[0], 0 };
    pthread_create(&rth, nullptr, reader, &reader_arg);

    size_t success_count = 0;
    char buf[] = "hello reader side!";
    for (size_t c = 0; c < REP; ++c) {
        bthread_id_t write_id;
        ASSERT_EQ(0, bthread_id_create2(&write_id, &success_count,
            HandleSocketSuccessWrite));
        brpc::Socket::WriteOptions wopt;
        wopt.id_wait = write_id;
        wopt.notify_on_success = true;
        butil::IOBuf src;
        src.append(buf, 16);
        if (s->Write(&src, &wopt) != 0) {
            if (errno == brpc::EOVERCROWDED) {
                // The buf is full, sleep a while and retry.
                bthread_usleep(1000);
                --c;
                continue;
            }
            PLOG(ERROR) << "Fail to write into SocketId=" << id;
            break;
        }
    }
    bthread_usleep(1000 * 1000);

    ASSERT_EQ(0, s->SetFailed());
    s.release()->Dereference();
    pthread_join(rth, nullptr);
    ASSERT_EQ(REP, success_count);
    ASSERT_EQ((brpc::Socket*)nullptr, global_sock);
    close(fds[0]);
}

TEST_F(SocketTest, write_after_shutdown) {
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    butil::fd_guard peer(fds[0]);
    brpc::SocketOptions options;
    options.fd = fds[1];
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));

    brpc::Socket::WriteOptions opt;
    opt.shutdown_write = true;
    butil::IOBuf data;
    data.append("end");
    ASSERT_EQ(0, socket->Write(&data, &opt));
    ASSERT_TRUE(socket->IsWriteShutdown());

    data.append("late");
    EXPECT_EQ(-1, socket->Write(&data));
    EXPECT_EQ(brpc::ESHUTDOWNWRITE, errno);
    EXPECT_FALSE(socket->Failed());
}

TEST_F(SocketTest, write_shutdown_resets_on_revival) {
    brpc::SocketOptions options;
    butil::fd_guard listener;
    ASSERT_NO_FATAL_FAILURE(ListenOnFreePort(&options.remote_side, &listener));
    options.connect_on_create = true;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));

    brpc::Socket::WriteOptions opt;
    opt.shutdown_write = true;
    butil::IOBuf data;
    data.append("end");
    ASSERT_EQ(0, socket->Write(&data, &opt));
    ASSERT_TRUE(socket->IsWriteShutdown());

    // Drive the health check reset and revival without starting a timer.
    ASSERT_EQ(0, socket->SetFailed());
    socket->_is_hc_related_ref_held = true;
    ASSERT_EQ(0, socket->WaitAndReset(1));
    socket->_is_hc_related_ref_held = false;
    socket->Revive(1);
    EXPECT_FALSE(socket->IsWriteShutdown());

    WaitData result;
    opt.shutdown_write = false;
    opt.notify_on_success = true;
    ASSERT_EQ(0, bthread_id_create2(&opt.id_wait, &result, OnWaitIdReset));
    data.append("again");
    ASSERT_EQ(0, socket->Write(&data, &opt));
    ASSERT_EQ(0, bthread_id_join(opt.id_wait));
    EXPECT_EQ(0, result.error_code);
}

TEST_F(SocketTest, blocked_shutdown_write_with_queued_followers) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_socket_max_unwritten_bytes = 12;
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    butil::fd_guard peer(fds[0]);
    ASSERT_EQ(0, butil::make_non_blocking(peer));
    brpc::SocketOptions options;
    options.fd = fds[1];
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    BRPC_SCOPE_EXIT { brpc::Socket::SetFailed(id); };
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));

    class TrackingTransport : public brpc::TcpTransport {
    public:
        int SetupWrite(size_t read_bulk_size, butil::IOBuf*) override {
            bulk_sizes.push_back(read_bulk_size);
            return 0;
        }
        std::vector<size_t> bulk_sizes;
    };
    auto* transport = new TrackingTransport;
    transport->Init(socket.get(), options);
    socket->_transport.reset(transport);

    // Block the writer so KeepWrite must discover shutdown in the queue.
    char buf[4096] = {};
    size_t padding = 0;
    ssize_t n;
    while ((n = HANDLE_EINTR(write(socket->fd(), buf, sizeof(buf)))) > 0) {
        padding += n;
    }
    ASSERT_EQ(EAGAIN, errno);
    butil::IOBuf data;
    data.push_back('s');
    ASSERT_EQ(0, socket->Write(&data));
    brpc::Socket::WriteOptions opt;
    opt.shutdown_write = true;
    opt.pipelined_count = 1;
    opt.read_bulk_size = 2;
    data.append("end");
    ASSERT_EQ(0, socket->Write(&data, &opt));

    // Make KeepWrite prepare the shutdown request in a separate pass.
    const int64_t deadline = butil::cpuwide_time_us() + 5000000L;
    while (socket->_unwritten_bytes.load(butil::memory_order_relaxed) != 4) {
        ASSERT_LT(butil::cpuwide_time_us(), deadline);
        bthread_usleep(1000);
    }

    WaitData first;
    WaitData last;
    opt.shutdown_write = false;
    opt.notify_on_success = true;
    opt.pipelined_count = 2;
    opt.read_bulk_size = 3;
    ASSERT_EQ(0, bthread_id_create2(&opt.id_wait, &first, OnWaitIdReset));
    data.append("late");
    ASSERT_EQ(0, socket->Write(&data, &opt));
    opt.read_bulk_size = 0;
    ASSERT_EQ(0, bthread_id_create2(&opt.id_wait, &last, OnWaitIdReset));
    brpc::SocketMessagePtr<MyMessage> msg(new MyMessage("last", 4));
    ASSERT_EQ(0, socket->Write(msg, &opt));

    // Even the unsendable writes count towards backpressure until shutdown.
    for (int i = 0; i < 500 && !socket->is_overcrowded(); ++i) {
        bthread_usleep(10000);
    }
    EXPECT_EQ(12, socket->_unwritten_bytes.load(butil::memory_order_relaxed));
    data.append("more");
    EXPECT_EQ(-1, socket->Write(&data));
    EXPECT_EQ(brpc::EOVERCROWDED, errno);

    // Drain just the padding, leaving the actual writes for verification.
    while (padding > 0) {
        n = HANDLE_EINTR(read(peer, buf, std::min(padding, sizeof(buf))));
        ASSERT_GT(n, 0);
        padding -= n;
    }
    ASSERT_EQ(0, bthread_id_join(opt.id_wait));
    EXPECT_EQ(brpc::ESHUTDOWNWRITE, first.error_code);
    EXPECT_EQ(brpc::ESHUTDOWNWRITE, last.error_code);
    EXPECT_EQ(0, socket->_unwritten_bytes.load(butil::memory_order_relaxed));
    std::string received;
    while ((n = HANDLE_EINTR(read(peer, buf, sizeof(buf)))) > 0) {
        received.append(buf, n);
    }
    EXPECT_EQ("send", received);
    // Only the first two writes may publish READ sources.
    EXPECT_EQ((std::vector<size_t>{0, 2}), transport->bulk_sizes);
    brpc::PipelinedInfo pi;
    ASSERT_TRUE(socket->PopPipelinedInfo(&pi));
    EXPECT_EQ(1u, pi.count);
    EXPECT_FALSE(socket->PopPipelinedInfo(&pi));
    EXPECT_TRUE(socket->IsWriteShutdown());
    EXPECT_FALSE(socket->Failed());
}

struct ShutdownWriterArg {
    size_t times;
    brpc::SocketId socket_id;
    bthread::CountdownEvent* done;
    butil::atomic<int> total_count;
    butil::atomic<int> success_count;
};

int HandleSocketShutdownWrite(bthread_id_t id, void* data, int error_code,
    const std::string& error_text) {
    auto arg = static_cast<ShutdownWriterArg*>(data);
    EXPECT_NE(nullptr, arg);
    EXPECT_TRUE(0 == error_code || brpc::ESHUTDOWNWRITE == error_code) << error_code;
    ++arg->total_count;
    if (0 == error_code) {
        ++arg->success_count;
    }
    CHECK_EQ(0, bthread_id_unlock_and_destroy(id));
    arg->done->signal();
    return 0;
}

void* ShutdownWriter(void* void_arg) {
    auto arg = static_cast<ShutdownWriterArg*>(void_arg);
    brpc::SocketUniquePtr sock;
    if (brpc::Socket::Address(arg->socket_id, &sock) < 0) {
        LOG(INFO) << "Fail to address SocketId=" << arg->socket_id;
        return nullptr;
    }
    for (size_t c = 0; c < arg->times; ++c) {
        bthread_id_t write_id;
        EXPECT_EQ(0, bthread_id_create2(&write_id, arg,
            HandleSocketShutdownWrite));
        brpc::Socket::WriteOptions wopt;
        wopt.id_wait = write_id;
        wopt.notify_on_success = true;
        wopt.shutdown_write = true;
        butil::IOBuf src;
        src.push_back('a');
        if (sock->Write(&src, &wopt) != 0) {
            if (errno == brpc::EOVERCROWDED) {
                // The buf is full, sleep a while and retry.
                bthread_usleep(1000);
                --c;
                continue;
            }
        }
    }
    return nullptr;
}

void TestShutdownWrite() {
    const size_t REP = 100;
    int fds[2];
    ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));

    brpc::SocketId id = 8888;
    butil::EndPoint dummy;
    ASSERT_EQ(0, str2endpoint("192.168.1.26:8080", &dummy));
    brpc::SocketOptions options;
    options.fd = fds[1];
    options.remote_side = dummy;
    options.user = new CheckRecycle;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr s;
    ASSERT_EQ(0, brpc::Socket::Address(id, &s));
    s->_ssl_state = brpc::SSL_OFF;
    ASSERT_EQ(2, brpc::NRefOfVRef(s->_versioned_ref));
    global_sock = s.get();
    ASSERT_TRUE(s.get());
    ASSERT_EQ(fds[1], s->fd());
    ASSERT_EQ(dummy, s->remote_side());
    ASSERT_EQ(id, s->id());
    ASSERT_FALSE(s->IsWriteShutdown());

    pthread_t rth;
    ReaderArg reader_arg = { fds[0], 0 };
    pthread_create(&rth, nullptr, reader, &reader_arg);

    bthread_t th[3];
    const size_t expected_count = REP * ARRAY_SIZE(th);
    bthread::CountdownEvent done(expected_count);
    ShutdownWriterArg args[ARRAY_SIZE(th)];
    for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
        args[i].times = REP;
        args[i].socket_id = id;
        args[i].done = &done;
        args[i].total_count = 0;
        args[i].success_count = 0;
        bthread_start_background(&th[i], nullptr, ShutdownWriter, &args[i]);
    }

    for (size_t i = 0; i < ARRAY_SIZE(th); ++i) {
        ASSERT_EQ(0, bthread_join(th[i], nullptr));
    }
    const int wait_result = done.timed_wait(butil::seconds_from_now(5));
    if (wait_result == 0) {
        EXPECT_TRUE(s->IsWriteShutdown());
        EXPECT_FALSE(s->Failed());
        EXPECT_EQ(0, s->SetFailed());
    } else {
        s->SetFailed();
        done.wait();
    }
    s.release()->Dereference();
    pthread_join(rth, nullptr);
    ASSERT_EQ((brpc::Socket*)nullptr, global_sock);
    close(fds[0]);

    size_t total_count = 0;
    size_t success_count = 0;
    for (const auto& arg : args) {
        total_count += arg.total_count;
        success_count += arg.success_count;
    }
    ASSERT_EQ(0, wait_result);
    ASSERT_EQ(expected_count, total_count);
    EXPECT_EQ((size_t)1, reader_arg.nread);
    EXPECT_EQ((size_t)1, success_count);
}

TEST_F(SocketTest, shutdown_write) {
    for (int i = 0; i < 100; ++i) {
        TestShutdownWrite();
        if (::testing::Test::HasFailure()) {
            return;
        }
    }
}

// A parsing context taking a while to be described, during which the bthread
// parsing messages of the socket may reset the context.
class SlowDescribedContext : public brpc::Destroyable, public brpc::Describable {
public:
    SlowDescribedContext(bthread::CountdownEvent* describing,
                         butil::atomic<int>* ndestroyed)
        : _describing(describing)
        , _ndestroyed(ndestroyed)
        , _name("SlowDescribedContext") {}

    void Describe(std::ostream& os, const brpc::DescribeOptions&) const override {
        _describing->signal();
        // Not bthread_usleep(): DebugSocket() describes under a pthread mutex.
        usleep(100000);
        os << _name;
    }

    void Destroy() override {
        _ndestroyed->fetch_add(1);
        delete this;
    }

private:
    bthread::CountdownEvent* _describing;
    butil::atomic<int>* _ndestroyed;
    std::string _name;
};

struct DebugSocketArg {
    brpc::SocketId id;
    bthread::CountdownEvent* describing;
    std::string description;
    int reset_error;
};

void* DescribeSocket(void* void_arg) {
    DebugSocketArg* arg = static_cast<DebugSocketArg*>(void_arg);
    std::ostringstream os;
    brpc::Socket::DebugSocket(os, arg->id);
    arg->description = os.str();
    return nullptr;
}

void* ResetParsingContextWhileDescribing(void* void_arg) {
    DebugSocketArg* arg = static_cast<DebugSocketArg*>(void_arg);
    brpc::SocketUniquePtr s;
    arg->reset_error = arg->describing->wait();
    if (arg->reset_error == 0) {
        arg->reset_error = brpc::Socket::Address(arg->id, &s);
    }
    if (arg->reset_error == 0) {
        // What InputMessenger does before trying other protocols.
        s->reset_parsing_context(nullptr);
    }
    return nullptr;
}

TEST_F(SocketTest, debug_socket_keeps_parsing_context_alive) {
    brpc::SocketId id;
    brpc::SocketOptions options;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr s;
    ASSERT_EQ(0, brpc::Socket::Address(id, &s));

    bthread::CountdownEvent describing(1);
    butil::atomic<int> ndestroyed(0);
    s->reset_parsing_context(new SlowDescribedContext(&describing, &ndestroyed));

    DebugSocketArg arg = { id, &describing, "", 0 };
    bthread_t describer;
    ASSERT_EQ(0, bthread_start_background(&describer, nullptr, DescribeSocket, &arg));
    // Reset in a pthread: signaling a bthread in Describe() would switch to
    // it on the worker of the describer, which holds a pthread mutex.
    pthread_t resetter;
    ASSERT_EQ(0, pthread_create(&resetter, nullptr,
                                ResetParsingContextWhileDescribing, &arg));
    ASSERT_EQ(0, bthread_join(describer, nullptr));
    ASSERT_EQ(0, pthread_join(resetter, nullptr));

    ASSERT_EQ(0, arg.reset_error);
    ASSERT_NE(std::string::npos, arg.description.find("parsing_context="))
        << arg.description;
    ASSERT_NE(std::string::npos, arg.description.find("SlowDescribedContext"))
        << arg.description;
    ASSERT_EQ(1, ndestroyed.load());
    ASSERT_EQ(nullptr, s->parsing_context());
    ASSERT_EQ(0, s->SetFailed());
}

TEST_F(SocketTest, packed_ptr) {
    brpc::PackedPtr<int> ptr;
    ASSERT_EQ(nullptr, ptr.get());
    ASSERT_EQ(0, ptr.extra());

    int a = 1;
    uint16_t b = 2;
    ptr.set(&a);
    ASSERT_EQ(&a, ptr.get());
    *ptr.get() = b;
    ASSERT_EQ(a, b);
    ptr.set_extra(b);
    ASSERT_EQ(b, ptr.extra());
    ptr.reset();
    ptr.reset_extra();
    ASSERT_EQ(nullptr, ptr.get());
    ASSERT_EQ(0, ptr.extra());

    int c = 3;
    uint16_t d = 4;
    ptr.set_ptr_and_extra(&c, d);
    ASSERT_EQ(&c, ptr.get());
    ASSERT_EQ(d, ptr.extra());
    ptr.reset_ptr_and_extra();
    ASSERT_EQ(nullptr, ptr.get());
    ASSERT_EQ(0, ptr.extra());

    const uint64_t tagged_size = (uint64_t{UINT32_MAX} << 1) | 1;
    ptr.set_extra(0xc005);
    ptr.set_value(tagged_size);
    ASSERT_EQ(tagged_size, ptr.value());
    ASSERT_EQ(0xc005, ptr.extra());
    ptr.reset();
    ASSERT_EQ(0u, ptr.value());
    ASSERT_EQ(0xc005, ptr.extra());
}
