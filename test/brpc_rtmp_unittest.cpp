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

// Date: Fri May 20 15:52:22 CST 2016

#include <functional>
#include <limits>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <gtest/gtest.h>
#include <gflags/gflags.h>
#include <google/protobuf/descriptor.h>
#include <google/protobuf/io/zero_copy_stream_impl_lite.h>
#include "butil/time.h"
#include "butil/macros.h"
#include "butil/fd_guard.h"
#include "butil/file_util.h"
#include "butil/posix/eintr_wrapper.h"
#include "brpc/policy/rtmp_protocol.h"
#include "brpc/socket.h"
#include "brpc/acceptor.h"
#include "brpc/server.h"
#include "brpc/controller.h"
#include "brpc/rtmp.h"
#include "brpc/ts.h"
#include "brpc/amf.h"

namespace brpc {
DECLARE_int32(amf_max_depth);
DECLARE_int32(amf_max_string_size);
DECLARE_int32(amf_max_array_size);
}

int main(int argc, char* argv[]) {
    testing::InitGoogleTest(&argc, argv);
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true);
    return RUN_ALL_TESTS();
}

namespace {
class ScopedAMFMaxDepth {
public:
    explicit ScopedAMFMaxDepth(int32_t depth) : _old_depth(brpc::FLAGS_amf_max_depth) {
        brpc::FLAGS_amf_max_depth = depth;
    }
    ~ScopedAMFMaxDepth() {
        brpc::FLAGS_amf_max_depth = _old_depth;
    }

private:
    int32_t _old_depth;
};

class ScopedAMFLimit {
public:
    ScopedAMFLimit(int32_t* flag, int32_t value) : _flag(flag), _old_value(*flag) {
        *_flag = value;
    }
    ~ScopedAMFLimit() {
        *_flag = _old_value;
    }

private:
    int32_t* _flag;
    int32_t _old_value;
};

void AppendAMFStrictArrayHeader(std::string* out, uint32_t count) {
    out->push_back((char)brpc::AMF_MARKER_STRICT_ARRAY);
    out->push_back((char)((count >> 24) & 0xFF));
    out->push_back((char)((count >> 16) & 0xFF));
    out->push_back((char)((count >> 8) & 0xFF));
    out->push_back((char)(count & 0xFF));
}

void AppendAMFObjectHeader(std::string* out) {
    out->push_back((char)brpc::AMF_MARKER_OBJECT);
}

void AppendAMFEcmaArrayHeader(std::string* out, uint32_t count) {
    out->push_back((char)brpc::AMF_MARKER_ECMA_ARRAY);
    out->push_back((char)((count >> 24) & 0xFF));
    out->push_back((char)((count >> 16) & 0xFF));
    out->push_back((char)((count >> 8) & 0xFF));
    out->push_back((char)(count & 0xFF));
}

void AppendAMFShortStringBody(std::string* out, const char* name) {
    const uint16_t len = strlen(name);
    out->push_back((char)((len >> 8) & 0xFF));
    out->push_back((char)(len & 0xFF));
    out->append(name, len);
}

void AppendAMFLongStringHeader(std::string* out, uint32_t len) {
    out->push_back((char)brpc::AMF_MARKER_LONG_STRING);
    out->push_back((char)((len >> 24) & 0xFF));
    out->push_back((char)((len >> 16) & 0xFF));
    out->push_back((char)((len >> 8) & 0xFF));
    out->push_back((char)(len & 0xFF));
}

void AppendAMFObjectEnd(std::string* out) {
    AppendAMFShortStringBody(out, "");
    out->push_back((char)brpc::AMF_MARKER_OBJECT_END);
}

std::string MakeNestedAMFObject(int depth) {
    std::string out;
    AppendAMFObjectHeader(&out);
    for (int i = 0; i < depth; ++i) {
        AppendAMFShortStringBody(&out, "x");
        AppendAMFObjectHeader(&out);
    }
    for (int i = 0; i <= depth; ++i) {
        AppendAMFObjectEnd(&out);
    }
    return out;
}

std::string MakeNestedAMFEcmaArray(int depth) {
    std::string out;
    AppendAMFEcmaArrayHeader(&out, depth == 0 ? 0 : 1);
    for (int i = 0; i < depth; ++i) {
        AppendAMFShortStringBody(&out, "x");
        AppendAMFEcmaArrayHeader(&out, i + 1 == depth ? 0 : 1);
    }
    return out;
}
}  // namespace

class TestRtmpClientStream : public brpc::RtmpClientStream {
public:
    TestRtmpClientStream()
        : _called_on_stop(0)
        , _called_on_first_message(0)
        , _nvideomsg(0)
        , _naudiomsg(0) {
        LOG(INFO) << __FUNCTION__;
    }
    ~TestRtmpClientStream() {
        LOG(INFO) << __FUNCTION__;
        assertions_on_stop();
    }
    void assertions_on_stop() {
        ASSERT_EQ(1, _called_on_stop);
    }
    void assertions_on_successful_play() {
        ASSERT_EQ(1, _called_on_first_message);
        ASSERT_LT(0, _nvideomsg);
        ASSERT_LT(0, _naudiomsg);
    }
    void assertions_on_failure() {
        ASSERT_EQ(0, _called_on_first_message);
        ASSERT_EQ(0, _nvideomsg);
        ASSERT_EQ(0, _naudiomsg);
        assertions_on_stop();
    }
    void OnFirstMessage() {
        ++_called_on_first_message;
    }
    void OnStop() {
        ++_called_on_stop;
    }
    void OnVideoMessage(brpc::RtmpVideoMessage* msg) {
        ++_nvideomsg;
        // video data is ascii in UT, print it out.
        LOG(INFO) << remote_side() << "|stream=" << stream_id()
                  << ": Got " << *msg << " data=" << msg->data;
    }
    void OnAudioMessage(brpc::RtmpAudioMessage* msg) {
        ++_naudiomsg;
        // audio data is ascii in UT, print it out.
        LOG(INFO) << remote_side() << "|stream=" << stream_id()
                  << ": Got " << *msg << " data=" << msg->data;
    }
private:
    int _called_on_stop;
    int _called_on_first_message;
    int _nvideomsg;
    int _naudiomsg;
};

class TestRtmpRetryingClientStream
    : public brpc::RtmpRetryingClientStream {
public:
    TestRtmpRetryingClientStream()
        : _called_on_stop(0)
        , _called_on_first_message(0)
        , _called_on_playable(0) {
        LOG(INFO) << __FUNCTION__;
    }
    ~TestRtmpRetryingClientStream() {
        LOG(INFO) << __FUNCTION__;
        assertions_on_stop();
    }
    void assertions_on_stop() {
        ASSERT_EQ(1, _called_on_stop);
    }
    void OnStop() {
        ++_called_on_stop;
    }
    void OnFirstMessage() {
        ++_called_on_first_message;
    }
    void OnPlayable() {
        ++_called_on_playable;
    }

    void OnVideoMessage(brpc::RtmpVideoMessage* msg) {
        // video data is ascii in UT, print it out.
        LOG(INFO) << remote_side() << "|stream=" << stream_id()
                  << ": Got " << *msg << " data=" << msg->data;
    }
    void OnAudioMessage(brpc::RtmpAudioMessage* msg) {
        // audio data is ascii in UT, print it out.
        LOG(INFO) << remote_side() << "|stream=" << stream_id()
                  << ": Got " << *msg << " data=" << msg->data;
    }
private:
    int _called_on_stop;
    int _called_on_first_message;
    int _called_on_playable;
};

const char* UNEXIST_NAME = "unexist_stream";

class PlayingDummyStream : public brpc::RtmpServerStream {
public:
    enum State {
        STATE_UNPLAYING,
        STATE_PLAYING,
        STATE_STOPPED
    };
    PlayingDummyStream(int64_t sleep_ms)
        : _state(STATE_UNPLAYING), _sleep_ms(sleep_ms) {
        LOG(INFO) << __FUNCTION__ << "(" << this << ")";
    }
    ~PlayingDummyStream() {
        LOG(INFO) << __FUNCTION__ << "(" << this << ")";
    }
    void OnPlay(const brpc::RtmpPlayOptions& opt,
                butil::Status* status,
                google::protobuf::Closure* done) {
        brpc::ClosureGuard done_guard(done);
        LOG(INFO) << remote_side() << "|stream=" << stream_id()
                  << ": Got play{stream_name=" << opt.stream_name
                  << " start=" << opt.start
                  << " duration=" << opt.duration
                  << " reset=" << opt.reset << '}';
        if (opt.stream_name == UNEXIST_NAME) {
            status->set_error(EPERM, "Unexist stream");
            return;
        }
        if (_sleep_ms > 0) {
            LOG(INFO) << "Sleep " << _sleep_ms
                      << " ms before responding play request";
            bthread_usleep(_sleep_ms * 1000L);
        }
        // Reserve a reference for the sender bthread, keeping the stream alive
        // until SendData() returns, even if a failed send synchronously runs
        // OnStop() and releases the framework's references. The reference
        // belongs to the sender from the moment it is acquired, so only the
        // failed creation path gives it back.
        AddRefManually();
        int rc = bthread_start_background(&_play_thread, nullptr,
                                          RunSendData, this);
        if (rc) {
            RemoveRefManually();
            status->set_error(rc, "Fail to create thread");
            return;
        }
        State expected = STATE_UNPLAYING;
        if (!_state.compare_exchange_strong(expected, STATE_PLAYING)) {
            if (expected == STATE_STOPPED) {
                bthread_stop(_play_thread);
                bthread_join(_play_thread, nullptr);
            } else {
                CHECK(false) << "Impossible";
            }
        }
    }

    void OnStop() {
        LOG(INFO) << "OnStop of PlayingDummyStream=" << this;
        if (_state.exchange(STATE_STOPPED) == STATE_PLAYING) {
            // A send failure can invoke this callback on the sender bthread
            // itself. bthread_stop() only sets the stop flag that SendData's
            // loop checks, so it must be called on the current bthread too,
            // otherwise the sender loops and sleeps forever while holding its
            // stream reference. Only joining the current bthread is unsafe, so
            // skip just the join on the self-callback path; the sender's own
            // reference keeps the stream alive until SendData returns.
            bthread_stop(_play_thread);
            if (_play_thread != bthread_self()) {
                bthread_join(_play_thread, nullptr);
            }
        }
    }

    void SendData();
    
private:
    static void* RunSendData(void* arg) {
        // Adopt the reference acquired before starting this bthread.
        butil::intrusive_ptr<PlayingDummyStream> stream(
            static_cast<PlayingDummyStream*>(arg), false);
        stream->SendData();
        return nullptr;
    }

    butil::atomic<State> _state;
    bthread_t _play_thread;
    int64_t _sleep_ms;
};

void PlayingDummyStream::SendData() {
    LOG(INFO) << "Enter SendData of PlayingDummyStream=" << this;

    brpc::RtmpVideoMessage vmsg;
    brpc::RtmpAudioMessage amsg;

    vmsg.timestamp = 1000;
    amsg.timestamp = 1000;
    for (int i = 0; !bthread_stopped(bthread_self()); ++i) {
        vmsg.timestamp += 20;
        amsg.timestamp += 20;

        vmsg.frame_type = brpc::FLV_VIDEO_FRAME_KEYFRAME;
        vmsg.codec = brpc::FLV_VIDEO_AVC;
        vmsg.data.clear();
        vmsg.data.append(butil::string_printf("video_%d(ms_id=%u)",
                                             i, stream_id()));
        //failing to send is possible
        SendVideoMessage(vmsg);

        amsg.codec = brpc::FLV_AUDIO_AAC;
        amsg.rate = brpc::FLV_SOUND_RATE_44100HZ;
        amsg.bits = brpc::FLV_SOUND_16BIT;
        amsg.type = brpc::FLV_SOUND_STEREO;
        amsg.data.clear();
        amsg.data.append(butil::string_printf("audio_%d(ms_id=%u)",
                                             i, stream_id()));
        SendAudioMessage(amsg);

        bthread_usleep(1000000);
    }

    LOG(INFO) << "Quit SendData of PlayingDummyStream=" << this;
}

// Regression test for a use-after-free where a send failure synchronously ran
// OnStop() on the sender bthread and dropped the framework's reference while
// SendData() was still using the stream. This reproduces the ordering
// deterministically without a socket: the sender bthread runs OnStop() itself,
// which releases the framework's reference, and then keeps touching the stream.
class SelfStopStream : public brpc::RtmpServerStream {
public:
    SelfStopStream(butil::atomic<bool>* destroyed,
                   butil::atomic<bool>* alive_after_stop,
                   butil::atomic<bool>* stop_on_sender)
        : _destroyed(destroyed)
        , _alive_after_stop(alive_after_stop)
        , _stop_on_sender(stop_on_sender)
        , _sender_ready(false) {}
    ~SelfStopStream() override {
        _destroyed->store(true, butil::memory_order_relaxed);
    }

    void OnStop() override {
        _stop_on_sender->store(_sender == bthread_self(),
                               butil::memory_order_relaxed);
        // Drop the framework's reference from within OnStop(), exactly like
        // RtmpServerStream::RunOnFailed does on the sender bthread.
        _framework_ref.reset();
    }

    // Starts the sender bthread and returns its id. The framework keeps one
    // reference until OnStop() drops it; a second reference is reserved for
    // the sender bthread, exactly like PlayingDummyStream::OnPlay does.
    bthread_t Start() {
        _framework_ref.reset(this);
        AddRefManually();
        CHECK_EQ(0, bthread_start_background(
                        &_sender, nullptr, RunSender, this));
        // Publish _sender before the sender bthread reads it in OnStop().
        _sender_ready.store(true, butil::memory_order_release);
        return _sender;
    }

private:
    static void* RunSender(void* arg) {
        butil::intrusive_ptr<SelfStopStream> self(
            static_cast<SelfStopStream*>(arg), false);
        while (!self->_sender_ready.load(butil::memory_order_acquire)) {
            bthread_usleep(100);
        }
        // Run OnStop() on this very bthread, releasing the framework reference.
        self->OnStop();
        // The stream must still be alive here, kept by the sender's reference.
        self->_alive_after_stop->store(
            !self->_destroyed->load(butil::memory_order_relaxed) &&
                self->ref_count() >= 1,
            butil::memory_order_relaxed);
        return nullptr;
    }

    butil::atomic<bool>* _destroyed;
    butil::atomic<bool>* _alive_after_stop;
    butil::atomic<bool>* _stop_on_sender;
    butil::atomic<bool> _sender_ready;
    bthread_t _sender;
    butil::intrusive_ptr<SelfStopStream> _framework_ref;
};

TEST(RtmpTest, on_stop_on_sender_bthread_keeps_stream_alive) {
    butil::atomic<bool> destroyed(false);
    butil::atomic<bool> alive_after_stop(false);
    butil::atomic<bool> stop_on_sender(false);
    bthread_t sender;
    {
        butil::intrusive_ptr<SelfStopStream> stream(
            new SelfStopStream(&destroyed, &alive_after_stop, &stop_on_sender));
        sender = stream->Start();
        ASSERT_EQ(0, bthread_join(sender, nullptr));
        // OnStop ran on the sender bthread and the stream survived it.
        ASSERT_TRUE(stop_on_sender.load(butil::memory_order_relaxed));
        ASSERT_TRUE(alive_after_stop.load(butil::memory_order_relaxed));
        // The sender's reference is gone but the test still holds one.
        ASSERT_FALSE(destroyed.load(butil::memory_order_relaxed));
    }
    // The last reference is gone now, the stream must be destroyed.
    ASSERT_TRUE(destroyed.load(butil::memory_order_relaxed));
}

class PlayingDummyService : public brpc::RtmpService {
public:
    PlayingDummyService(int64_t sleep_ms = 0) : _sleep_ms(sleep_ms) {}

private:
    // Called to create a server-side stream.
    virtual brpc::RtmpServerStream* NewStream(
        const brpc::RtmpConnectRequest&) {
        return new PlayingDummyStream(_sleep_ms);
    }
    int64_t _sleep_ms;
};

class RejectingRtmpService : public brpc::RtmpService {
private:
    brpc::RtmpServerStream* NewStream(
        const brpc::RtmpConnectRequest&) override {
        return nullptr;
    }
};

class PublishStream : public brpc::RtmpServerStream {
public:
    PublishStream(int64_t sleep_ms)
        : _sleep_ms(sleep_ms)
        , _called_on_stop(0)
        , _called_on_first_message(0)
        , _nvideomsg(0)
        , _naudiomsg(0) {
        LOG(INFO) << __FUNCTION__ << "(" << this << ")";
    }
    ~PublishStream() {
        LOG(INFO) << __FUNCTION__ << "(" << this << ")";
        assertions_on_stop();
    }
    void assertions_on_stop() {
        ASSERT_EQ(1, _called_on_stop);
    }
    void OnPublish(const std::string& stream_name,
                   brpc::RtmpPublishType publish_type,
                   butil::Status* status,
                   google::protobuf::Closure* done) {
        brpc::ClosureGuard done_guard(done);
        LOG(INFO) << remote_side() << "|stream=" << stream_id()
                  << ": Got publish{stream_name=" << stream_name
                  << " type=" << brpc::RtmpPublishType2Str(publish_type)
                  << '}';
        if (stream_name == UNEXIST_NAME) {
            status->set_error(EPERM, "Unexist stream");
            return;
        }
        if (_sleep_ms > 0) {
            LOG(INFO) << "Sleep " << _sleep_ms
                      << " ms before responding play request";
            bthread_usleep(_sleep_ms * 1000L);
        }
    }
    void OnFirstMessage() {
        ++_called_on_first_message;
    }
    void OnStop() {
        LOG(INFO) << "OnStop of PublishStream=" << this;
        ++_called_on_stop;
    }
    void OnVideoMessage(brpc::RtmpVideoMessage* msg) {
        ++_nvideomsg;
        // video data is ascii in UT, print it out.
        LOG(INFO) << remote_side() << "|stream=" << stream_id()
                  << ": Got " << *msg << " data=" << msg->data;
    }
    void OnAudioMessage(brpc::RtmpAudioMessage* msg) {
        ++_naudiomsg;
        // audio data is ascii in UT, print it out.
        LOG(INFO) << remote_side() << "|stream=" << stream_id()
                  << ": Got " << *msg << " data=" << msg->data;
    }
private:
    int64_t _sleep_ms;
    int _called_on_stop;
    int _called_on_first_message;
    int _nvideomsg;
    int _naudiomsg;
};

class PublishService : public brpc::RtmpService {
public:
    PublishService(int64_t sleep_ms = 0) : _sleep_ms(sleep_ms) {
        pthread_mutex_init(&_mutex, nullptr);
    }
    ~PublishService() {
        pthread_mutex_destroy(&_mutex);
    }
    void move_created_streams(
        std::vector<butil::intrusive_ptr<PublishStream> >* out) {
        out->clear();
        BAIDU_SCOPED_LOCK(_mutex);
        out->swap(_created_streams);
    }

private:
    // Called to create a server-side stream.
    virtual brpc::RtmpServerStream* NewStream(
        const brpc::RtmpConnectRequest&) {
        PublishStream* stream = new PublishStream(_sleep_ms);
        {
            BAIDU_SCOPED_LOCK(_mutex);
            _created_streams.push_back(stream);
        }
        return stream;
    }
    int64_t _sleep_ms;
    pthread_mutex_t _mutex;
    std::vector<butil::intrusive_ptr<PublishStream> > _created_streams;
};

class RtmpSubStream : public brpc::RtmpClientStream {
public:
    explicit RtmpSubStream(brpc::RtmpMessageHandler* mh)
        : _message_handler(mh) {}
    // @RtmpStreamBase
    void OnMetaData(brpc::RtmpMetaData*, const butil::StringPiece&);
    void OnSharedObjectMessage(brpc::RtmpSharedObjectMessage* msg);
    void OnAudioMessage(brpc::RtmpAudioMessage* msg);
    void OnVideoMessage(brpc::RtmpVideoMessage* msg);
    void OnFirstMessage();
    void OnStop();
private:
    std::unique_ptr<brpc::RtmpMessageHandler> _message_handler;
};

void RtmpSubStream::OnFirstMessage() {
    _message_handler->OnPlayable();
}

void RtmpSubStream::OnMetaData(brpc::RtmpMetaData* obj, const butil::StringPiece& name) {
    _message_handler->OnMetaData(obj, name);
}

void RtmpSubStream::OnSharedObjectMessage(brpc::RtmpSharedObjectMessage* msg) {
    _message_handler->OnSharedObjectMessage(msg);
}

void RtmpSubStream::OnAudioMessage(brpc::RtmpAudioMessage* msg) {
    _message_handler->OnAudioMessage(msg);
}

void RtmpSubStream::OnVideoMessage(brpc::RtmpVideoMessage* msg) {
    _message_handler->OnVideoMessage(msg);
}

void RtmpSubStream::OnStop() {
    _message_handler->OnSubStreamStop(this);
}


class RtmpSubStreamCreator : public brpc::SubStreamCreator {
public:
    RtmpSubStreamCreator(const brpc::RtmpClient* client);

    ~RtmpSubStreamCreator();

    // @SubStreamCreator
    void NewSubStream(brpc::RtmpMessageHandler* message_handler,
                      butil::intrusive_ptr<brpc::RtmpStreamBase>* sub_stream);
    void LaunchSubStream(brpc::RtmpStreamBase* sub_stream,
                         brpc::RtmpRetryingClientStreamOptions* options);

private:
    const brpc::RtmpClient* _client;
};

RtmpSubStreamCreator::RtmpSubStreamCreator(const brpc::RtmpClient* client)
    : _client(client) {}

RtmpSubStreamCreator::~RtmpSubStreamCreator() {}
 
void RtmpSubStreamCreator::NewSubStream(brpc::RtmpMessageHandler* message_handler,
                                        butil::intrusive_ptr<brpc::RtmpStreamBase>* sub_stream) {
    if (sub_stream) { 
        (*sub_stream).reset(new RtmpSubStream(message_handler));
    }
    return;
}

void RtmpSubStreamCreator::LaunchSubStream(
    brpc::RtmpStreamBase* sub_stream, 
    brpc::RtmpRetryingClientStreamOptions* options) {
    brpc::RtmpClientStreamOptions client_options = *options;
    dynamic_cast<RtmpSubStream*>(sub_stream)->Init(_client, client_options);
}

TEST(RtmpTest, parse_rtmp_url) {
    butil::StringPiece host;
    butil::StringPiece vhost;
    butil::StringPiece port;
    butil::StringPiece app;
    butil::StringPiece stream_name;

    brpc::ParseRtmpURL("rtmp://HOST/APP/STREAM",
                             &host, &vhost, &port, &app, &stream_name);
    ASSERT_EQ("HOST", host);
    ASSERT_TRUE(vhost.empty());
    ASSERT_EQ("1935", port);
    ASSERT_EQ("APP", app);
    ASSERT_EQ("STREAM", stream_name);

    brpc::ParseRtmpURL("HOST/APP/STREAM",
                             &host, &vhost, &port, &app, &stream_name);
    ASSERT_EQ("HOST", host);
    ASSERT_TRUE(vhost.empty());
    ASSERT_EQ("1935", port);
    ASSERT_EQ("APP", app);
    ASSERT_EQ("STREAM", stream_name);

    brpc::ParseRtmpURL("rtmp://HOST:8765//APP?vhost=abc///STREAM?queries",
                             &host, &vhost, &port, &app, &stream_name);
    ASSERT_EQ("HOST", host);
    ASSERT_EQ("abc", vhost);
    ASSERT_EQ("8765", port);
    ASSERT_EQ("APP", app);
    ASSERT_EQ("STREAM?queries", stream_name);

    brpc::ParseRtmpURL("HOST:8765//APP?vhost=abc///STREAM?queries",
                             &host, &vhost, &port, &app, &stream_name);
    ASSERT_EQ("HOST", host);
    ASSERT_EQ("abc", vhost);
    ASSERT_EQ("8765", port);
    ASSERT_EQ("APP", app);
    ASSERT_EQ("STREAM?queries", stream_name);

    brpc::ParseRtmpURL("HOST:8765//APP?vhost=abc///STREAM?queries/",
                             &host, &vhost, &port, &app, &stream_name);
    ASSERT_EQ("HOST", host);
    ASSERT_EQ("abc", vhost);
    ASSERT_EQ("8765", port);
    ASSERT_EQ("APP", app);
    ASSERT_EQ("STREAM?queries/", stream_name);

    brpc::ParseRtmpURL("HOST:8765/APP?vhost=abc",
                             &host, &vhost, &port, &app, &stream_name);
    ASSERT_EQ("HOST", host);
    ASSERT_EQ("abc", vhost);
    ASSERT_EQ("8765", port);
    ASSERT_EQ("APP", app);
    ASSERT_TRUE(stream_name.empty());
}

TEST(RtmpTest, amf) {
    std::string req_buf;
    brpc::RtmpInfo info;
    brpc::AMFObject obj;
    std::string dummy = "_result";
    {
        google::protobuf::io::StringOutputStream zc_stream(&req_buf);
        brpc::AMFOutputStream ostream(&zc_stream);
        brpc::WriteAMFString(dummy, &ostream);
        brpc::WriteAMFUint32(17, &ostream);
        info.set_code("NetConnection.Connect"); // TODO
        info.set_level("error");
        info.set_description("heheda hello foobar");
        brpc::WriteAMFObject(info, &ostream);
        ASSERT_TRUE(ostream.good());
        obj.SetString("code", "foo");
        obj.SetString("level", "bar");
        obj.SetString("description", "heheda");
        brpc::WriteAMFObject(obj, &ostream);
        ASSERT_TRUE(ostream.good());
    }

    google::protobuf::io::ArrayInputStream zc_stream(req_buf.data(), req_buf.size());
    brpc::AMFInputStream istream(&zc_stream);
    std::string result;
    ASSERT_TRUE(brpc::ReadAMFString(&result, &istream));
    ASSERT_EQ(dummy, result);
    uint32_t num = 0;
    ASSERT_TRUE(brpc::ReadAMFUint32(&num, &istream));
    ASSERT_EQ(17u, num);
    brpc::RtmpInfo info2;
    ASSERT_TRUE(brpc::ReadAMFObject(&info2, &istream));
    ASSERT_EQ(info.code(), info2.code());
    ASSERT_EQ(info.level(), info2.level());
    ASSERT_EQ(info.description(), info2.description());
    brpc::RtmpInfo info3;
    ASSERT_TRUE(brpc::ReadAMFObject(&info3, &istream));
    ASSERT_EQ("foo", info3.code());
    ASSERT_EQ("bar", info3.level());
    ASSERT_EQ("heheda", info3.description());
}

TEST(RtmpTest, amf_rejects_out_of_range_uint32) {
    // Each value below encodes legally in an AMF0 number but has no uint32
    // representation; the cast in ReadAMFUint32 was undefined for them.
    const double bad_values[] = { -1.0, 4294967296.0, 1e30, -1e30,
                                  std::numeric_limits<double>::infinity(),
                                  std::numeric_limits<double>::quiet_NaN() };
    for (size_t i = 0; i < arraysize(bad_values); ++i) {
        std::string buf;
        {
            google::protobuf::io::StringOutputStream zc_stream(&buf);
            brpc::AMFOutputStream ostream(&zc_stream);
            brpc::WriteAMFNumber(bad_values[i], &ostream);
            ASSERT_TRUE(ostream.good());
        }
        google::protobuf::io::ArrayInputStream zc_stream(buf.data(), buf.size());
        brpc::AMFInputStream istream(&zc_stream);
        uint32_t val = 0;
        EXPECT_FALSE(brpc::ReadAMFUint32(&val, &istream)) << "i=" << i;
    }

    const double good_values[] = { 0.0, 42.5, 4294967295.0 };
    const uint32_t expected_values[] = { 0, 42, 4294967295u };
    for (size_t i = 0; i < arraysize(good_values); ++i) {
        std::string buf;
        {
            google::protobuf::io::StringOutputStream zc_stream(&buf);
            brpc::AMFOutputStream ostream(&zc_stream);
            brpc::WriteAMFNumber(good_values[i], &ostream);
            ASSERT_TRUE(ostream.good());
        }
        google::protobuf::io::ArrayInputStream zc_stream(buf.data(), buf.size());
        brpc::AMFInputStream istream(&zc_stream);
        uint32_t val = 0;
        ASSERT_TRUE(brpc::ReadAMFUint32(&val, &istream)) << "i=" << i;
        ASSERT_EQ(expected_values[i], val);
    }
}

TEST(RtmpTest, amf_rejects_oversized_string_before_growing_output) {
    std::string req_buf;
    AppendAMFLongStringHeader(&req_buf, 16);
    req_buf.append("short", 5);

    google::protobuf::io::ArrayInputStream zc_stream(req_buf.data(), req_buf.size());
    brpc::AMFInputStream istream(&zc_stream);
    std::string result = "unchanged";
    EXPECT_FALSE(brpc::ReadAMFString(&result, &istream));
    EXPECT_TRUE(result.empty());

    ScopedAMFLimit scoped_limit(&brpc::FLAGS_amf_max_string_size, 4);
    std::string capped_buf;
    AppendAMFLongStringHeader(&capped_buf, 5);
    capped_buf.append("hello", 5);

    google::protobuf::io::ArrayInputStream zc_stream2(capped_buf.data(),
                                                     capped_buf.size());
    brpc::AMFInputStream istream2(&zc_stream2);
    EXPECT_FALSE(brpc::ReadAMFString(&result, &istream2));
}

TEST(RtmpTest, amf_rejects_oversized_ecma_array_count) {
    ScopedAMFLimit scoped_limit(&brpc::FLAGS_amf_max_array_size, 1);

    std::string req_buf;
    AppendAMFEcmaArrayHeader(&req_buf, 2);
    AppendAMFShortStringBody(&req_buf, "x");
    req_buf.push_back((char)brpc::AMF_MARKER_NULL);

    google::protobuf::io::ArrayInputStream zc_stream(req_buf.data(), req_buf.size());
    brpc::AMFInputStream istream(&zc_stream);
    brpc::AMFObject obj;
    EXPECT_FALSE(brpc::ReadAMFObject(&obj, &istream));
}

TEST(RtmpTest, amf_truncated_long_string_does_not_allocate_declared_size) {
    // Regression: a tiny message declaring a huge (but under-the-cap)
    // string length must not cause the declared size to be allocated
    // before the bytes are actually available in the stream.
    const uint32_t declared_len = 8 * 1024 * 1024;
    std::string req_buf;
    AppendAMFLongStringHeader(&req_buf, declared_len);
    req_buf.append("only-a-few-bytes", 16);

    google::protobuf::io::ArrayInputStream zc_stream(req_buf.data(), req_buf.size());
    brpc::AMFInputStream istream(&zc_stream);
    std::string result;
    EXPECT_FALSE(brpc::ReadAMFString(&result, &istream));
    EXPECT_TRUE(result.empty());
    // Reading is chunked, so a truncated stream leaves at most one chunk
    // of capacity behind instead of the full declared length.
    EXPECT_LT(result.capacity(), (size_t)declared_len);
}

TEST(RtmpTest, amf_reads_long_string_larger_than_one_chunk) {
    const std::string big(200 * 1024, 'x');
    std::string req_buf;
    {
        google::protobuf::io::StringOutputStream zc_stream(&req_buf);
        brpc::AMFOutputStream ostream(&zc_stream);
        brpc::WriteAMFString(big, &ostream);
        ASSERT_TRUE(ostream.good());
    }
    google::protobuf::io::ArrayInputStream zc_stream(req_buf.data(), req_buf.size());
    brpc::AMFInputStream istream(&zc_stream);
    std::string result;
    ASSERT_TRUE(brpc::ReadAMFString(&result, &istream));
    ASSERT_EQ(big, result);
}

TEST(RtmpTest, chunk_stream_rejects_message_length_over_max_body_size) {
    int pipe_fds[2];
    ASSERT_EQ(0, pipe(pipe_fds));
    butil::fd_guard guard0(pipe_fds[0]);   // read end, closed by this guard
    butil::fd_guard guard1(pipe_fds[1]);   // write end, handed over to Socket

    brpc::SocketId id;
    brpc::SocketOptions options;
    options.fd = guard1.release();         // Socket takes ownership of the fd
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr sock;
    ASSERT_EQ(0, brpc::Socket::Address(id, &sock));

    brpc::policy::RtmpContext ctx(nullptr, nullptr);
    ctx.SetState(sock->remote_side(),
                 brpc::policy::RtmpContext::STATE_RECEIVED_C2);

    // The message length declared by a chunk header is remote-controlled and
    // was never bounded: with repeated mid-message headers a connection's
    // reassembly buffer could grow without limit. A type-0 header declaring
    // a length above -max_body_size must be rejected up front.
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::FLAGS_max_body_size = 1024;

    std::string chunk;
    chunk.push_back((char)0x02);   // basic header: fmt=0, cs_id=2
    chunk.append(3, '\0');         // timestamp = 0
    chunk.push_back('\0');         // message_length (3 bytes) = 4096
    chunk.push_back((char)0x10);
    chunk.push_back('\0');
    chunk.push_back((char)0x02);   // message_type = Abort
    chunk.append(4, '\0');         // stream_id = 0 (little endian)
    chunk.append(128, '\0');       // one full chunk of payload

    butil::IOBuf buf;
    buf.append(chunk);
    ASSERT_EQ(brpc::PARSE_ERROR_TOO_BIG_DATA,
              ctx.Feed(&buf, sock.get()).error());
}


TEST(RtmpTest, amf_rejects_oversized_strict_array_count) {
    ScopedAMFLimit scoped_limit(&brpc::FLAGS_amf_max_array_size, 1);

    std::string req_buf;
    AppendAMFStrictArrayHeader(&req_buf, 2);
    req_buf.push_back((char)brpc::AMF_MARKER_NULL);

    google::protobuf::io::ArrayInputStream zc_stream(req_buf.data(), req_buf.size());
    brpc::AMFInputStream istream(&zc_stream);
    brpc::AMFArray arr;
    EXPECT_FALSE(brpc::ReadAMFArray(&arr, &istream));
    EXPECT_EQ(0u, arr.size());
}

TEST(RtmpTest, amf_rejects_invalid_value) {
    // A value position must reject a stray object-end marker (0x09), any
    // marker that AMF0 does not define (0x12 and up), and a typed object
    // whose class name is longer than the limit.
    ScopedAMFLimit scoped_limit(&brpc::FLAGS_amf_max_string_size, 4);
    std::string typed_object(1, (char)brpc::AMF_MARKER_TYPED_OBJECT);
    AppendAMFShortStringBody(&typed_object, "hello");
    AppendAMFObjectEnd(&typed_object);
    const std::string values[] = {
        std::string(1, (char)brpc::AMF_MARKER_OBJECT_END),
        std::string(1, (char)0x12),
        std::string(1, (char)0xff),
        typed_object,
    };
    for (size_t i = 0; i < arraysize(values); ++i) {
        {
            // As the value of a field in a generic object.
            std::string req_buf;
            AppendAMFObjectHeader(&req_buf);
            AppendAMFShortStringBody(&req_buf, "a");
            req_buf.append(values[i]);
            AppendAMFObjectEnd(&req_buf);

            google::protobuf::io::ArrayInputStream zc_stream(req_buf.data(), req_buf.size());
            brpc::AMFInputStream istream(&zc_stream);
            brpc::AMFObject obj;
            EXPECT_FALSE(brpc::ReadAMFObject(&obj, &istream)) << "i=" << i;
        }
        {
            // As an item of a strict array.
            std::string req_buf;
            AppendAMFStrictArrayHeader(&req_buf, 1);
            req_buf.append(values[i]);

            google::protobuf::io::ArrayInputStream zc_stream(req_buf.data(), req_buf.size());
            brpc::AMFInputStream istream(&zc_stream);
            brpc::AMFArray arr;
            EXPECT_FALSE(brpc::ReadAMFArray(&arr, &istream)) << "i=" << i;
        }
        {
            // As the value of a field mapped to a protobuf message.
            std::string req_buf;
            AppendAMFObjectHeader(&req_buf);
            AppendAMFShortStringBody(&req_buf, "code");
            req_buf.append(values[i]);
            AppendAMFObjectEnd(&req_buf);

            google::protobuf::io::ArrayInputStream zc_stream(req_buf.data(), req_buf.size());
            brpc::AMFInputStream istream(&zc_stream);
            brpc::RtmpInfo info;
            EXPECT_FALSE(brpc::ReadAMFObject(&info, &istream)) << "i=" << i;
        }
    }
}

TEST(RtmpTest, amf_skips_object_value_of_non_message_field) {
    // {code: {level: "inner"}, description: "outer"}: code is a string.
    std::string req_buf;
    AppendAMFObjectHeader(&req_buf);
    AppendAMFShortStringBody(&req_buf, "code");
    AppendAMFObjectHeader(&req_buf);
    AppendAMFShortStringBody(&req_buf, "level");
    req_buf.push_back((char)brpc::AMF_MARKER_STRING);
    AppendAMFShortStringBody(&req_buf, "inner");
    AppendAMFObjectEnd(&req_buf);
    AppendAMFShortStringBody(&req_buf, "description");
    req_buf.push_back((char)brpc::AMF_MARKER_STRING);
    AppendAMFShortStringBody(&req_buf, "outer");
    AppendAMFObjectEnd(&req_buf);

    google::protobuf::io::ArrayInputStream zc_stream(req_buf.data(), req_buf.size());
    brpc::AMFInputStream istream(&zc_stream);
    brpc::RtmpInfo info;
    ASSERT_TRUE(brpc::ReadAMFObject(&info, &istream));
    EXPECT_FALSE(info.has_level());
    EXPECT_EQ("outer", info.description());
}

TEST(RtmpTest, amf_rejects_truncated_object) {
    // An object body ends with an empty name followed by the object-end
    // marker. Running out of input before that terminator is a truncated
    // object, not a complete one with the remaining fields missing.
    std::string field_without_end;
    AppendAMFObjectHeader(&field_without_end);
    AppendAMFShortStringBody(&field_without_end, "a");
    field_without_end.push_back((char)brpc::AMF_MARKER_NULL);

    std::string nested_without_outer_end;
    AppendAMFObjectHeader(&nested_without_outer_end);
    AppendAMFShortStringBody(&nested_without_outer_end, "a");
    AppendAMFObjectHeader(&nested_without_outer_end);
    AppendAMFShortStringBody(&nested_without_outer_end, "b");
    nested_without_outer_end.push_back((char)brpc::AMF_MARKER_NULL);
    AppendAMFObjectEnd(&nested_without_outer_end);

    std::string partial_name_length(1, (char)brpc::AMF_MARKER_OBJECT);
    partial_name_length.push_back((char)0);

    const std::string truncated[] = {
        std::string(1, (char)brpc::AMF_MARKER_OBJECT),
        field_without_end,
        nested_without_outer_end,
        partial_name_length,
    };
    for (size_t i = 0; i < arraysize(truncated); ++i) {
        {
            google::protobuf::io::ArrayInputStream zc_stream(
                truncated[i].data(), truncated[i].size());
            brpc::AMFInputStream istream(&zc_stream);
            brpc::AMFObject obj;
            EXPECT_FALSE(brpc::ReadAMFObject(&obj, &istream)) << "i=" << i;
        }
        {
            google::protobuf::io::ArrayInputStream zc_stream(
                truncated[i].data(), truncated[i].size());
            brpc::AMFInputStream istream(&zc_stream);
            brpc::RtmpInfo info;
            EXPECT_FALSE(brpc::ReadAMFObject(&info, &istream)) << "i=" << i;
        }
    }

    // The same applies to an object skipped as the value of a field that
    // is not a message: code is a string, so the inner object is skipped.
    // The outer container is an ECMA array of count 1, so it ends by
    // count rather than by an end marker; only the skipped inner object
    // is truncated, which isolates the skip path.
    {
        std::string req_buf;
        AppendAMFEcmaArrayHeader(&req_buf, 1);
        AppendAMFShortStringBody(&req_buf, "code");
        AppendAMFObjectHeader(&req_buf);
        AppendAMFShortStringBody(&req_buf, "level");
        req_buf.push_back((char)brpc::AMF_MARKER_STRING);
        AppendAMFShortStringBody(&req_buf, "inner");

        google::protobuf::io::ArrayInputStream zc_stream(req_buf.data(), req_buf.size());
        brpc::AMFInputStream istream(&zc_stream);
        brpc::RtmpInfo info;
        EXPECT_FALSE(brpc::ReadAMFObject(&info, &istream));
    }

    // A terminated object still reads as before.
    {
        std::string req_buf = field_without_end;
        AppendAMFObjectEnd(&req_buf);

        google::protobuf::io::ArrayInputStream zc_stream(req_buf.data(), req_buf.size());
        brpc::AMFInputStream istream(&zc_stream);
        brpc::AMFObject obj;
        ASSERT_TRUE(brpc::ReadAMFObject(&obj, &istream));
        ASSERT_NE(nullptr, obj.Find("a"));
        EXPECT_EQ(brpc::AMF_MARKER_NULL, obj.Find("a")->type());
    }
}

// A _result for the connect transaction (id 1) whose properties object
// is truncated must fail the pending connect callback instead of
// leaving it pending: the message is consumed and Feed still returns
// PARSE_OK, so nothing else would ever complete the connection attempt.
TEST(RtmpTest, truncated_connect_result_fails_connect_callback) {
    int pipe_fds[2];
    ASSERT_EQ(0, pipe(pipe_fds));
    butil::fd_guard guard0(pipe_fds[0]);   // read end, closed by this guard
    butil::fd_guard guard1(pipe_fds[1]);   // write end, handed over to Socket

    brpc::SocketId id;
    brpc::SocketOptions options;
    options.fd = guard1.release();         // Socket takes ownership of the fd
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr sock;
    ASSERT_EQ(0, brpc::Socket::Address(id, &sock));

    brpc::policy::RtmpContext ctx(nullptr, nullptr);
    ctx.SetState(sock->remote_side(),
                 brpc::policy::RtmpContext::STATE_RECEIVED_C2);

    struct ConnectResult {
        int calls;
        int error_code;
    } result = { 0, 0 };
    ctx.SetConnectCallback(
        [](int error_code, void* arg) {
            ConnectResult* r = static_cast<ConnectResult*>(arg);
            ++r->calls;
            r->error_code = error_code;
        },
        &result);
    ASSERT_TRUE(ctx.unconnected());

    // AMF0 command body: "_result", transaction id 1, then a properties
    // object consisting of only the object marker (0x03).
    std::string body;
    {
        google::protobuf::io::StringOutputStream zc_stream(&body);
        brpc::AMFOutputStream ostream(&zc_stream);
        brpc::WriteAMFString("_result", &ostream);
        brpc::WriteAMFUint32(1, &ostream);
        ASSERT_TRUE(ostream.good());
    }
    body.push_back((char)brpc::AMF_MARKER_OBJECT);

    // One fmt-0 chunk on chunk stream 3 carrying the body as an AMF0
    // command message (type 20) on message stream 0. The body is well
    // under the initial inbound chunk size, so a single chunk suffices.
    std::string chunk;
    chunk.push_back((char)0x03);   // basic header: fmt=0, cs_id=3
    chunk.append(3, '\0');         // timestamp = 0
    chunk.push_back((char)((body.size() >> 16) & 0xFF));
    chunk.push_back((char)((body.size() >> 8) & 0xFF));
    chunk.push_back((char)(body.size() & 0xFF));
    chunk.push_back((char)20);     // message_type = CommandMessage_AMF0
    chunk.append(4, '\0');         // stream_id = 0 (little endian)
    chunk.append(body);

    butil::IOBuf buf;
    buf.append(chunk);
    ASSERT_EQ(brpc::PARSE_OK, ctx.Feed(&buf, sock.get()).error());
    EXPECT_EQ(1, result.calls);
    EXPECT_NE(0, result.error_code);
    EXPECT_FALSE(ctx.unconnected());

    // A duplicate _result must not invoke the callback again.
    butil::IOBuf buf2;
    buf2.append(chunk);
    ASSERT_EQ(brpc::PARSE_OK, ctx.Feed(&buf2, sock.get()).error());
    EXPECT_EQ(1, result.calls);
}

TEST(RtmpTest, amf_rejects_deep_nested_arrays) {
    ScopedAMFMaxDepth scoped_depth(4);

    std::string req_buf;
    for (int i = 0; i <= brpc::FLAGS_amf_max_depth + 1; ++i) {
        AppendAMFStrictArrayHeader(&req_buf, 1);
    }
    req_buf.push_back((char)brpc::AMF_MARKER_NULL);

    google::protobuf::io::ArrayInputStream zc_stream(req_buf.data(), req_buf.size());
    brpc::AMFInputStream istream(&zc_stream);
    brpc::AMFArray arr;
    EXPECT_FALSE(brpc::ReadAMFArray(&arr, &istream));

    req_buf.clear();
    for (int i = 0; i < brpc::FLAGS_amf_max_depth; ++i) {
        AppendAMFStrictArrayHeader(&req_buf, 1);
    }
    req_buf.push_back((char)brpc::AMF_MARKER_NULL);

    google::protobuf::io::ArrayInputStream zc_stream2(req_buf.data(), req_buf.size());
    brpc::AMFInputStream istream2(&zc_stream2);
    brpc::AMFArray valid_arr;
    EXPECT_TRUE(brpc::ReadAMFArray(&valid_arr, &istream2));
}

TEST(RtmpTest, amf_rejects_deep_nested_objects) {
    ScopedAMFMaxDepth scoped_depth(4);

    std::string req_buf = MakeNestedAMFObject(brpc::FLAGS_amf_max_depth + 1);
    google::protobuf::io::ArrayInputStream zc_stream(req_buf.data(), req_buf.size());
    brpc::AMFInputStream istream(&zc_stream);
    brpc::AMFObject obj;
    EXPECT_FALSE(brpc::ReadAMFObject(&obj, &istream));

    req_buf = MakeNestedAMFObject(brpc::FLAGS_amf_max_depth);
    google::protobuf::io::ArrayInputStream zc_stream2(req_buf.data(), req_buf.size());
    brpc::AMFInputStream istream2(&zc_stream2);
    brpc::AMFObject valid_obj;
    EXPECT_TRUE(brpc::ReadAMFObject(&valid_obj, &istream2));
}

TEST(RtmpTest, amf_rejects_deep_nested_ecma_arrays) {
    ScopedAMFMaxDepth scoped_depth(4);

    std::string req_buf = MakeNestedAMFEcmaArray(brpc::FLAGS_amf_max_depth + 1);
    google::protobuf::io::ArrayInputStream zc_stream(req_buf.data(), req_buf.size());
    brpc::AMFInputStream istream(&zc_stream);
    brpc::AMFObject obj;
    EXPECT_FALSE(brpc::ReadAMFObject(&obj, &istream));

    req_buf = MakeNestedAMFEcmaArray(brpc::FLAGS_amf_max_depth);
    google::protobuf::io::ArrayInputStream zc_stream2(req_buf.data(), req_buf.size());
    brpc::AMFInputStream istream2(&zc_stream2);
    brpc::AMFObject valid_obj;
    EXPECT_TRUE(brpc::ReadAMFObject(&valid_obj, &istream2));
}

// Create() copies the record into a non-NUL-terminated buffer, so the SPS must
// be parsed with an explicitly-sized view. A crafted sequence header whose SPS
// body has no zero byte used to make ParseSPS run strlen off the end of that
// buffer (an out-of-bounds read, caught here under ASan).
TEST(RtmpTest, avc_seq_header_sps_without_zero_byte) {
    const uint16_t sps_length = 70; // keep the record above the small-array cap
    butil::IOBuf buf;
    const char head[6] = { 0x01, 0x64, 0x00, 0x28, (char)0xff, (char)0xe1 };
    buf.append(head, sizeof(head)); // version/profile/level, lengthSizeMinus1=3, numSPS=1
    const char len_be[2] = { (char)(sps_length >> 8), (char)(sps_length & 0xff) };
    buf.append(len_be, sizeof(len_be));
    std::string sps(sps_length, (char)0x67); // NAL header 0x67 then non-zero filler
    buf.append(sps);

    brpc::AVCDecoderConfigurationRecord avc;
    // Only requirement: the call must not read past the copied record.
    avc.Create(buf);
}

// The Exp-Golomb decoder used by ParseSPS placed every value bit at the same
// shift (leadingZeroBits-1) instead of the descending (leadingZeroBits-1-i)
// position, so any ue(v) code with leadingZeroBits>=2 decoded to the wrong
// number (and a crafted code could overflow the int32 accumulator). Here the
// SPS encodes pic_width/pic_height as ue(4); the old code decoded 5 (width 96),
// the correct value is 4 (width 80).
TEST(RtmpTest, avc_seq_header_sps_exp_golomb) {
    butil::IOBuf buf;
    // configurationVersion, profile, compat, level, lengthSizeMinusOne=3, numSPS=1
    const char head[6] = { 0x01, 0x42, 0x00, 0x1E, (char)0xff, (char)0xe1 };
    buf.append(head, sizeof(head));
    // Baseline SPS (profile_idc=66 skips the chroma block). The bitstream after
    // profile/flags/level encodes: seq_parameter_set_id=0, log2_max_frame_num=0,
    // pic_order_cnt_type=2, max_num_ref_frames=0, gaps_flag=0, then
    // pic_width_in_mbs_minus1=ue(4) and pic_height_in_map_units_minus1=ue(4).
    const char sps[7] = { 0x67, 0x42, 0x00, 0x1E, (char)0xdc, 0x52, (char)0xc0 };
    const char len_be[2] = { 0x00, (char)sizeof(sps) };
    buf.append(len_be, sizeof(len_be));
    buf.append(sps, sizeof(sps));
    buf.push_back('\0'); // numPPS=0

    brpc::AVCDecoderConfigurationRecord avc;
    ASSERT_TRUE(avc.Create(buf).ok());
    ASSERT_EQ(80, avc.width);
    ASSERT_EQ(80, avc.height);
}

// Create() wrote fields of the record (lengthSizeMinusOne, profile, level,
// SPS/PPS lists) before all of its checks had passed, so a rejected sequence
// header clobbered a record that had been parsed successfully before.
// TsWriter keeps muxing with its record after a rejected header, and
// AVCNaluIterator then trips CHECK_NE(_length_size_minus1, 2u) on the next
// video frame. A rejected header must leave the record untouched.
TEST(RtmpTest, avc_seq_header_rejected_length_size_keeps_record) {
    // Same baseline SPS as the exp-golomb test above, lengthSizeMinusOne=3.
    const char sps[7] = { 0x67, 0x42, 0x00, 0x1E, (char)0xdc, 0x52, (char)0xc0 };
    const char sps_len_be[2] = { 0x00, (char)sizeof(sps) };
    const char pps[4] = { 0x68, (char)0xce, 0x38, (char)0x80 };
    const char pps_len_be[2] = { 0x00, (char)sizeof(pps) };
    butil::IOBuf good;
    const char good_head[6] = { 0x01, 0x42, 0x00, 0x1E, (char)0xff, (char)0xe1 };
    good.append(good_head, sizeof(good_head));
    good.append(sps_len_be, sizeof(sps_len_be));
    good.append(sps, sizeof(sps));
    good.push_back('\1'); // numPPS=1
    good.append(pps_len_be, sizeof(pps_len_be));
    good.append(pps, sizeof(pps));

    brpc::AVCDecoderConfigurationRecord avc;
    ASSERT_TRUE(avc.Create(good).ok());
    ASSERT_EQ(3, avc.length_size_minus1);
    ASSERT_EQ(brpc::AVC_PROFILE_BASELINE, avc.avc_profile);
    ASSERT_EQ(1u, avc.sps_list.size());
    ASSERT_EQ(1u, avc.pps_list.size());

    // The same record with lengthSizeMinusOne=2, which Create() rejects.
    butil::IOBuf bad;
    const char bad_head[6] = { 0x01, 0x4d, 0x00, 0x1F, (char)0xfe, (char)0xe1 };
    bad.append(bad_head, sizeof(bad_head));
    bad.append(sps_len_be, sizeof(sps_len_be));
    bad.append(sps, sizeof(sps));
    bad.push_back('\0'); // numPPS=0

    ASSERT_FALSE(avc.Create(bad).ok());
    ASSERT_EQ(3, avc.length_size_minus1);
    ASSERT_EQ(brpc::AVC_PROFILE_BASELINE, avc.avc_profile);
    ASSERT_EQ(1u, avc.sps_list.size());
    ASSERT_EQ(1u, avc.pps_list.size());

    // A valid lengthSizeMinusOne=1 but truncated before numPPS, so Create()
    // fails after the SPS has been parsed.
    butil::IOBuf truncated;
    const char trunc_head[6] = { 0x01, 0x4d, 0x00, 0x1F, (char)0xfd, (char)0xe1 };
    truncated.append(trunc_head, sizeof(trunc_head));
    truncated.append(sps_len_be, sizeof(sps_len_be));
    truncated.append(sps, sizeof(sps));

    ASSERT_FALSE(avc.Create(truncated).ok());
    ASSERT_EQ(3, avc.length_size_minus1);
    ASSERT_EQ(brpc::AVC_PROFILE_BASELINE, avc.avc_profile);
    ASSERT_EQ(1u, avc.sps_list.size());
    ASSERT_EQ(1u, avc.pps_list.size());
    ASSERT_EQ(std::string(pps, sizeof(pps)), avc.pps_list[0]);
}

// pic_width_in_mbs_minus1 is a ue(v) that decodes up to 2^31-2, and ParseSPS
// computed (pic_width_in_mbs_minus1 + 1) * 16 in int. Here it is
// ue(268435454), so the product overflowed (UB, width came out as -16) and the
// record was accepted. It must be rejected instead.
TEST(RtmpTest, avc_seq_header_sps_oversized_picture) {
    butil::IOBuf buf;
    const char head[6] = { 0x01, 0x42, 0x00, 0x1E, (char)0xff, (char)0xe1 };
    buf.append(head, sizeof(head));
    // Same fields as avc_seq_header_sps_exp_golomb, except that
    // pic_width_in_mbs_minus1 = ue(2^28-2) and pic_height_in_map_units_minus1 = ue(0).
    const char sps[12] = { 0x67, 0x42, 0x00, 0x1E, (char)0xdc, 0x00, 0x00, 0x00,
                           0x3f, (char)0xff, (char)0xff, (char)0xff };
    const char len_be[2] = { 0x00, (char)sizeof(sps) };
    buf.append(len_be, sizeof(len_be));
    buf.append(sps, sizeof(sps));
    buf.push_back('\0'); // numPPS=0

    brpc::AVCDecoderConfigurationRecord avc;
    ASSERT_FALSE(avc.Create(buf).ok());
}

static void AppendBigEndian3Bytes(std::string* s, uint32_t v) {
    s->push_back((char)((v >> 16) & 0xFF));
    s->push_back((char)((v >> 8) & 0xFF));
    s->push_back((char)(v & 0xFF));
}

// Build an FLV stream header followed by a single tag of `tag_type' whose
// DataSize field is set to `data_size'. No tag body is appended, so a valid
// tag needs data_size==0 to be rejected before any body is consumed.
static std::string MakeFlvTagWithDataSize(char tag_type, uint32_t data_size) {
    std::string s;
    const char header[] = { 'F', 'L', 'V', 0x01, 0x05, 0, 0, 0, 0x09 };
    s.append(header, sizeof(header));
    s.append(4, '\0');  // PreviousTagSize0
    s.push_back(tag_type);
    AppendBigEndian3Bytes(&s, data_size);  // DataSize
    s.append(3, '\0');  // Timestamp
    s.push_back('\0');  // TimestampExtended
    s.append(3, '\0');  // StreamID
    s.append(4, '\0');  // PreviousTagSize
    return s;
}

TEST(RtmpTest, flv_reader_rejects_zero_datasize_video_tag) {
    std::string flv = MakeFlvTagWithDataSize((char)brpc::FLV_TAG_VIDEO, 0);
    butil::IOBuf buf;
    buf.append(flv);

    brpc::FlvReader reader(&buf);
    brpc::FlvTagType type;
    ASSERT_TRUE(reader.PeekMessageType(&type).ok());
    ASSERT_EQ(brpc::FLV_TAG_VIDEO, type);
    const size_t before = buf.size();

    brpc::RtmpVideoMessage vmsg;
    // A DataSize of 0 used to underflow `msg_size - 1' and drain the whole
    // buffer; it must now be rejected without consuming the tag.
    ASSERT_FALSE(reader.Read(&vmsg).ok());
    ASSERT_EQ(before, buf.size());
}

TEST(RtmpTest, flv_reader_rejects_zero_datasize_audio_tag) {
    std::string flv = MakeFlvTagWithDataSize((char)brpc::FLV_TAG_AUDIO, 0);
    butil::IOBuf buf;
    buf.append(flv);

    brpc::FlvReader reader(&buf);
    brpc::FlvTagType type;
    ASSERT_TRUE(reader.PeekMessageType(&type).ok());
    ASSERT_EQ(brpc::FLV_TAG_AUDIO, type);
    const size_t before = buf.size();

    brpc::RtmpAudioMessage amsg;
    ASSERT_FALSE(reader.Read(&amsg).ok());
    ASSERT_EQ(before, buf.size());
}

static brpc::RtmpAudioMessage MakeAACMessage(brpc::FlvAACPacketType type,
                                             const std::string& payload) {
    brpc::RtmpAudioMessage msg;
    msg.timestamp = 0;
    msg.codec = brpc::FLV_AUDIO_AAC;
    msg.rate = brpc::FLV_SOUND_RATE_44100HZ;
    msg.bits = brpc::FLV_SOUND_16BIT;
    msg.type = brpc::FLV_SOUND_STEREO;
    msg.data.push_back((char)type);
    msg.data.append(payload);
    return msg;
}

// Returns the 13-bit frame_length of the first ADTS header in `ts', or -1.
static int FindADTSFrameLength(const butil::IOBuf& ts) {
    const std::string s = ts.to_string();
    for (size_t i = 0; i + 7 <= s.size(); ++i) {
        if ((uint8_t)s[i] == 0xff && (uint8_t)s[i + 1] == 0xf9) {
            return (((uint8_t)s[i + 3] & 0x03) << 11) |
                ((uint8_t)s[i + 4] << 3) | ((uint8_t)s[i + 5] >> 5);
        }
    }
    return -1;
}

TEST(RtmpTest, ts_writer_aac_frame_length_fits_adts_header) {
    butil::IOBuf out;
    brpc::TsWriter writer(&out);
    // AudioSpecificConfig: AAC-LC, 44.1kHz, stereo.
    ASSERT_TRUE(writer.Write(MakeAACMessage(
        brpc::FLV_AAC_PACKET_SEQUENCE_HEADER, std::string("\x12\x10", 2))).ok());

    // ADTS frame_length is 13 bits and includes the 7-byte header, so the
    // largest raw AAC frame that can be framed is 8191 - 7 = 8184 bytes.
    ASSERT_TRUE(writer.Write(MakeAACMessage(
        brpc::FLV_AAC_PACKET_RAW, std::string(8184, '\0'))).ok());
    ASSERT_EQ(8191, FindADTSFrameLength(out));

    // One byte more used to wrap frame_length to 0, writing an ADTS header
    // shorter than itself.
    out.clear();
    ASSERT_FALSE(writer.Write(MakeAACMessage(
        brpc::FLV_AAC_PACKET_RAW, std::string(8185, '\0'))).ok());
    ASSERT_FALSE(writer.Write(MakeAACMessage(
        brpc::FLV_AAC_PACKET_RAW, std::string(0x1fff, '\0'))).ok());
    ASSERT_TRUE(out.empty());
}

// Abort discards an incomplete message without deleting the chunk stream,
// whether it names the stream carrying the Abort or a different stream.
TEST(RtmpTest, abort_message_preserves_chunk_stream_state) {
    int pipe_fds[2];
    ASSERT_EQ(0, pipe(pipe_fds));
    butil::fd_guard guard0(pipe_fds[0]);   // read end, closed by this guard
    butil::fd_guard guard1(pipe_fds[1]);   // write end, handed over to Socket

    brpc::SocketId id;
    brpc::SocketOptions options;
    options.fd = guard1.release();         // Socket takes ownership of the fd
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr sock;
    ASSERT_EQ(0, brpc::Socket::Address(id, &sock));

    brpc::policy::RtmpContext ctx(nullptr, nullptr);
    ctx.SetState(sock->remote_side(),
                 brpc::policy::RtmpContext::STATE_RECEIVED_C2);

    // fmt0 chunk on chunk stream 2 carrying an Abort message (type 2) whose
    // payload is the same chunk stream id (2).
    std::string chunk;
    chunk.push_back((char)0x02);   // basic header: fmt=0, cs_id=2
    chunk.append(3, '\0');         // timestamp = 0
    chunk.push_back('\0');         // message_length (3 bytes) = 4
    chunk.push_back('\0');
    chunk.push_back((char)0x04);
    chunk.push_back((char)0x02);   // message_type = Abort
    chunk.append(4, '\0');         // stream_id = 0 (little endian)
    chunk.push_back('\0');         // payload: cs_id = 2 (big endian)
    chunk.push_back('\0');
    chunk.push_back('\0');
    chunk.push_back((char)0x02);

    butil::IOBuf buf;
    buf.append(chunk);
    ASSERT_EQ(brpc::PARSE_OK, ctx.Feed(&buf, sock.get()).error());

    // A following type-1 chunk inherits the message header from the previous
    // message on the same stream. If the abort had wrongly deleted the chunk
    // stream, the freshly recreated stream would have no last header and this
    // chunk would be rejected; instead it must be parsed successfully.
    std::string cont;
    cont.push_back((char)0x42);   // basic header: fmt=1, cs_id=2
    cont.append(3, '\0');         // timestamp delta = 0
    cont.push_back('\0');         // message_length (3 bytes) = 4
    cont.push_back('\0');
    cont.push_back((char)0x04);
    cont.push_back((char)0x03);   // message_type = Ack
    cont.append(4, '\0');         // payload: bytes_received = 0
    butil::IOBuf buf2;
    buf2.append(cont);
    ASSERT_EQ(brpc::PARSE_OK, ctx.Feed(&buf2, sock.get()).error());

    // Reduce the inbound chunk size to split four-byte control messages.
    std::string set_chunk_size;
    set_chunk_size.push_back((char)0x02);  // fmt=0, cs_id=2
    set_chunk_size.append(3, '\0');        // timestamp = 0
    AppendBigEndian3Bytes(&set_chunk_size, 4);
    set_chunk_size.push_back((char)0x01);  // message_type = SetChunkSize
    set_chunk_size.append(4, '\0');        // stream_id = 0
    set_chunk_size.append(3, '\0');
    set_chunk_size.push_back((char)0x02);  // new chunk size = 2
    butil::IOBuf set_chunk_size_buf;
    set_chunk_size_buf.append(set_chunk_size);
    ASSERT_EQ(brpc::PARSE_OK,
              ctx.Feed(&set_chunk_size_buf, sock.get()).error());

    // Start an Ack on chunk stream 3, leaving half of its body incomplete.
    std::string partial_ack;
    partial_ack.push_back((char)0x03);     // fmt=0, cs_id=3
    partial_ack.append(3, '\0');           // timestamp = 0
    AppendBigEndian3Bytes(&partial_ack, 4);
    partial_ack.push_back((char)0x03);     // message_type = Ack
    partial_ack.append(4, '\0');           // stream_id = 0
    partial_ack.append(2, '\0');           // first two body bytes
    butil::IOBuf partial_ack_buf;
    partial_ack_buf.append(partial_ack);
    ASSERT_EQ(brpc::PARSE_OK,
              ctx.Feed(&partial_ack_buf, sock.get()).error());

    // Abort chunk stream 3. The Abort itself is split over two chunks because
    // the inbound chunk size is now two bytes.
    std::string abort_first;
    abort_first.push_back((char)0x02);     // fmt=0, cs_id=2
    abort_first.append(3, '\0');           // timestamp = 0
    AppendBigEndian3Bytes(&abort_first, 4);
    abort_first.push_back((char)0x02);     // message_type = Abort
    abort_first.append(4, '\0');           // stream_id = 0
    abort_first.append(2, '\0');           // first two bytes of cs_id
    butil::IOBuf abort_first_buf;
    abort_first_buf.append(abort_first);
    ASSERT_EQ(brpc::PARSE_OK,
              ctx.Feed(&abort_first_buf, sock.get()).error());

    const char abort_last[] = { (char)0xC2, 0, 3 };  // fmt=3, cs_id=2
    butil::IOBuf abort_last_buf;
    abort_last_buf.append(abort_last, sizeof(abort_last));
    ASSERT_EQ(brpc::PARSE_OK,
              ctx.Feed(&abort_last_buf, sock.get()).error());

    // A type-3 chunk starts a new message using stream 3's previous header.
    // Deleting the stream on Abort would lose that header and reject this.
    const char ack_part[] = { (char)0xC3, 0, 0 };  // fmt=3, cs_id=3
    butil::IOBuf ack_part1_buf;
    ack_part1_buf.append(ack_part, sizeof(ack_part));
    ASSERT_EQ(brpc::PARSE_OK,
              ctx.Feed(&ack_part1_buf, sock.get()).error());
}

TEST(RtmpTest, rejected_create_stream_with_response_write_failure) {
    RejectingRtmpService rtmp_service;
    brpc::Server server;
    brpc::ServerOptions server_options;
    server_options.rtmp_service = &rtmp_service;
    ASSERT_EQ(0, server.Start(0, &server_options));

    brpc::SocketId socket_id;
    brpc::SocketOptions socket_options;
    ASSERT_EQ(0, brpc::Socket::Create(socket_options, &socket_id));
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(socket_id, &socket));
    ASSERT_EQ(0, socket->SetFailed());

    brpc::policy::RtmpContext ctx(nullptr, &server);
    brpc::policy::RtmpChunkStream chunk_stream(
        &ctx, brpc::policy::RTMP_CONTROL_CHUNK_STREAM_ID);

    std::string request;
    google::protobuf::io::StringOutputStream zc_stream(&request);
    brpc::AMFOutputStream ostream(&zc_stream);
    brpc::WriteAMFNumber(1, &ostream);
    brpc::AMFObject command;
    brpc::WriteAMFObject(command, &ostream);
    ASSERT_TRUE(ostream.good());

    google::protobuf::io::ArrayInputStream input(
        request.data(), request.size());
    brpc::AMFInputStream istream(&input);
    brpc::policy::RtmpMessageHeader message_header;
    ASSERT_FALSE(chunk_stream.OnCreateStream(
        message_header, &istream, socket.get()));

    server.Stop(0);
    server.Join();
}

class MyServerAuthenticator : public brpc::Authenticator {
public:
    int GenerateCredential(std::string*) const override { return 0; }
    int VerifyCredential(const std::string&, const butil::EndPoint&,
                         brpc::AuthContext*) const override { return 0; }
};

TEST(RtmpTest, reject_unauthenticated_connection) {
    PlayingDummyService rtmp_service;
    MyServerAuthenticator auth;
    brpc::Server server;
    brpc::ServerOptions server_opt;
    server_opt.rtmp_service = &rtmp_service;
    server_opt.auth = &auth;
    ASSERT_EQ(0, server.Start(0, &server_opt));

    brpc::SocketId socket_id;
    brpc::SocketOptions socket_options;
    ASSERT_EQ(0, brpc::Socket::Create(socket_options, &socket_id));
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(socket_id, &socket));

    // RTMP messages are handled inside the parser and never reach
    // InputMessenger's authentication hook. With ServerOptions.auth set the
    // connection must be rejected before any handshaking happens.
    std::string c0c1(1 + 1536, '\0');  // simple handshaking
    c0c1[0] = '\x03';                  // C0 (version)
    butil::IOBuf buf;
    buf.append(c0c1.data(), c0c1.size());
    brpc::ParseResult pr = brpc::policy::ParseRtmpMessage(
        &buf, socket.get(), false, &server);
    ASSERT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG, pr.error());
    ASSERT_EQ(nullptr, socket->parsing_context());

    server.Stop(0);
    server.Join();
}

// Create a socket for ParseRtmpMessage to respond the handshaking on. The
// returned fd is the peer end which receives the responses.
static brpc::SocketId CreatePairedSocket(int* peer_fd) {
    int fds[2];
    EXPECT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
    *peer_fd = fds[0];
    brpc::SocketId socket_id;
    brpc::SocketOptions socket_options;
    socket_options.fd = fds[1];
    EXPECT_EQ(0, brpc::Socket::Create(socket_options, &socket_id));
    return socket_id;
}

class DeferredPublishStream : public PublishStream {
public:
    DeferredPublishStream() : PublishStream(0) {}

    void OnPublish(const std::string&, brpc::RtmpPublishType,
                   butil::Status* status,
                   google::protobuf::Closure* done) override {
        publish_status = status;
        publish_done = done;
    }

    void OnMetaData(brpc::RtmpMetaData*, const butil::StringPiece&) override {
        ++metadata_count;
    }

    int SendStopMessage(const butil::StringPiece& error) override {
        std::function<void()> hook;
        hook.swap(before_stop_message);
        if (hook) {
            hook();
        }
        return RtmpServerStream::SendStopMessage(error);
    }

    std::function<void()> before_stop_message;
    butil::Status* publish_status{nullptr};
    google::protobuf::Closure* publish_done{nullptr};
    int metadata_count{0};
};

class DeferredPublishService : public brpc::RtmpService {
public:
    brpc::RtmpServerStream* NewStream(
        const brpc::RtmpConnectRequest&) override {
        streams.emplace_back(new DeferredPublishStream);
        return streams.back().get();
    }

    std::vector<butil::intrusive_ptr<DeferredPublishStream>> streams;
};

TEST(RtmpTest, multiplexed_publish_dispatches_media_only_after_acceptance) {
    DeferredPublishService service;
    int peer_fd = -1;
    brpc::SocketId id = CreatePairedSocket(&peer_fd);
    butil::fd_guard peer_guard(peer_fd);
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
    auto ctx = new brpc::policy::RtmpContext(nullptr, nullptr);
    socket->reset_parsing_context(ctx);
    ctx->_service = &service;
    ctx->_connect_req.set_stream_multiplexing(true);
    brpc::policy::RtmpChunkStream chunk(ctx, 3);

    for (int i = 0; i < 2; ++i) {
        butil::IOBuf request;
        {
            butil::IOBufAsZeroCopyOutputStream output(&request);
            brpc::AMFOutputStream out(&output);
            brpc::WriteAMFNumber(i + 2, &out);
            brpc::AMFObject command;
            command.SetString("CommandName", "publish");
            command.SetString("StreamName", i == 0 ? "rejected" : "accepted");
            brpc::WriteAMFObject(command, &out);
            ASSERT_TRUE(out.good());
        }
        butil::IOBufAsZeroCopyInputStream input(request);
        brpc::AMFInputStream in(&input);
        ASSERT_TRUE(chunk.OnCreateStream(brpc::policy::RtmpMessageHeader(),
                                         &in, socket.get()));
    }
    ASSERT_EQ(2u, service.streams.size());
    DeferredPublishStream* rejected = service.streams[0].get();
    DeferredPublishStream* accepted = service.streams[1].get();
    ASSERT_NE(nullptr, rejected->publish_done);
    ASSERT_NE(nullptr, accepted->publish_done);

    auto dispatch = [&](DeferredPublishStream* stream) {
        brpc::policy::RtmpMessageHeader header;
        header.stream_id = stream->stream_id();
        butil::IOBuf audio;
        audio.append("\xaf\x01", 2);
        chunk.OnAudioMessage(header, &audio, socket.get());
        butil::IOBuf video;
        video.append("\x17\x01", 2);
        chunk.OnVideoMessage(header, &video, socket.get());
        butil::IOBuf data;
        {
            butil::IOBufAsZeroCopyOutputStream output(&data);
            brpc::AMFOutputStream out(&output);
            brpc::WriteAMFString("onMetaData", &out);
            brpc::WriteAMFObject(brpc::AMFObject(), &out);
        }
        chunk.OnDataMessageAMF0(header, &data, socket.get());
    };

    // Keep the connection open without relying on client-side cleanup.
    rejected->publish_status->set_error(EPERM, "Rejected");
    rejected->publish_done->Run();
    EXPECT_FALSE(socket->Failed());
    butil::intrusive_ptr<brpc::RtmpStreamBase> found;
    EXPECT_TRUE(ctx->FindMessageStream(rejected->stream_id(), &found));
    EXPECT_EQ(rejected, found.get());
    dispatch(rejected);
    EXPECT_FALSE(rejected->has_data_ever());
    EXPECT_EQ(0, rejected->_called_on_first_message);
    EXPECT_EQ(0, rejected->_naudiomsg);
    EXPECT_EQ(0, rejected->_nvideomsg);
    EXPECT_EQ(0, rejected->metadata_count);

    dispatch(accepted);
    EXPECT_FALSE(accepted->has_data_ever());
    accepted->publish_done->Run();
    dispatch(accepted);
    EXPECT_EQ(1, accepted->_called_on_first_message);
    EXPECT_EQ(1, accepted->_naudiomsg);
    EXPECT_EQ(1, accepted->_nvideomsg);
    EXPECT_EQ(1, accepted->metadata_count);
    ASSERT_EQ(0, socket->SetFailed());
    rejected->assertions_on_stop();
    accepted->assertions_on_stop();
}

TEST(RtmpTest, publish_response_keeps_original_chunk_stream) {
    DeferredPublishService service;
    int peer_fd = -1;
    brpc::SocketId id = CreatePairedSocket(&peer_fd);
    butil::fd_guard peer_guard(peer_fd);
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
    auto ctx = new brpc::policy::RtmpContext(nullptr, nullptr);
    socket->reset_parsing_context(ctx);
    ctx->_service = &service;
    ctx->_connect_req.set_stream_multiplexing(true);
    brpc::policy::RtmpMessageHeader header;
    auto command = [&](uint32_t chunk_id, const std::string& name) {
        butil::IOBuf request;
        {
            butil::IOBufAsZeroCopyOutputStream output(&request);
            brpc::AMFOutputStream out(&output);
            brpc::WriteAMFString(name, &out);
            brpc::WriteAMFUint32(name == "createStream" ? 2 : 0, &out);
            brpc::WriteAMFNull(&out);
            if (name != "createStream") {
                brpc::WriteAMFString("stream", &out);
            }
            if (name == "publish") {
                brpc::WriteAMFString("live", &out);
            }
            EXPECT_TRUE(out.good());
        }
        return ctx->GetChunkStream(chunk_id)->OnCommandMessageAMF0(
            header, &request, socket.get());
    };
    ASSERT_TRUE(command(2, "createStream"));
    ASSERT_EQ(1u, service.streams.size());
    DeferredPublishStream* stream = service.streams[0].get();
    header.stream_id = stream->stream_id();
    ASSERT_TRUE(command(3, "publish"));
    ASSERT_NE(nullptr, stream->publish_done);

    // Interleave new commands exactly when the rejection is about to read
    // the chunk stream ID, without depending on thread scheduling.
    bool attempted = false;
    stream->before_stop_message = [&] {
        attempted = true;
        EXPECT_FALSE(command(4, "publish"));
        EXPECT_FALSE(command(5, "play"));
        EXPECT_EQ(3u, stream->chunk_stream_id());
    };
    stream->publish_status->set_error(EPERM, "Rejected");
    stream->publish_done->Run();
    EXPECT_TRUE(attempted);
    EXPECT_FALSE(socket->Failed());

    // The ID can change again once the rejection has been submitted.
    ASSERT_TRUE(command(4, "publish"));
    EXPECT_EQ(4u, stream->chunk_stream_id());
    stream->publish_done->Run();
    ASSERT_EQ(0, socket->SetFailed());
    stream->assertions_on_stop();
}

TEST(RtmpTest, payload_starting_with_c0_version_tries_others) {
    PlayingDummyService rtmp_service;
    brpc::Server server;
    brpc::ServerOptions server_opt;
    server_opt.rtmp_service = &rtmp_service;
    ASSERT_EQ(0, server.Start(0, &server_opt));

    int peer_fd = -1;
    const brpc::SocketId socket_id = CreatePairedSocket(&peer_fd);
    butil::fd_guard peer_guard(peer_fd);
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(socket_id, &socket));

    // A frame of another protocol sharing the port, which starts with the rtmp
    // version by accident, must not be captured by rtmp.
    butil::IOBuf buf;
    std::string payload(1 + 1536, '\x03');
    buf.append(payload.data(), payload.size());
    brpc::ParseResult pr = brpc::policy::ParseRtmpMessage(
        &buf, socket.get(), false, &server);
    ASSERT_EQ(brpc::PARSE_ERROR_TRY_OTHERS, pr.error());
    ASSERT_EQ(nullptr, socket->parsing_context());

    // A single 0x03 byte is not enough to tell whether it is rtmp.
    butil::IOBuf shorter;
    shorter.append("\x03", 1);
    pr = brpc::policy::ParseRtmpMessage(&shorter, socket.get(), false, &server);
    ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
    ASSERT_EQ(nullptr, socket->parsing_context());

    // The version field of C1 is checked as soon as it is available, so a
    // non-rtmp payload shorter than C0+C1 falls through without waiting for
    // all of them to arrive.
    butil::IOBuf partial;
    std::string partial_payload(100, '\x03');
    partial.append(partial_payload.data(), partial_payload.size());
    pr = brpc::policy::ParseRtmpMessage(&partial, socket.get(), false, &server);
    ASSERT_EQ(brpc::PARSE_ERROR_TRY_OTHERS, pr.error());
    ASSERT_EQ(nullptr, socket->parsing_context());

    ASSERT_EQ(0, socket->SetFailed());
    socket.reset();
    server.Stop(0);
    server.Join();
}

TEST(RtmpTest, simple_handshake_accepted_after_c0c1_complete) {
    PlayingDummyService rtmp_service;
    brpc::Server server;
    brpc::ServerOptions server_opt;
    server_opt.rtmp_service = &rtmp_service;
    ASSERT_EQ(0, server.Start(0, &server_opt));

    int peer_fd = -1;
    const brpc::SocketId socket_id = CreatePairedSocket(&peer_fd);
    butil::fd_guard peer_guard(peer_fd);
    timeval tv = { 2, 0 };
    ASSERT_EQ(0, setsockopt(peer_guard, SOL_SOCKET, SO_RCVTIMEO,
                            &tv, sizeof(tv)));
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(socket_id, &socket));

    // Simple handshaking: C0(version) + C1(time, zero-version, random)
    std::string c0c1(1 + 1536, '\0');
    c0c1[0] = '\x03';

    // A fragmented C0+C1 must not claim the connection.
    butil::IOBuf buf;
    buf.append(c0c1.data(), 100);
    brpc::ParseResult pr = brpc::policy::ParseRtmpMessage(
        &buf, socket.get(), false, &server);
    ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
    ASSERT_EQ(nullptr, socket->parsing_context());

    // The connection is accepted once C0+C1 is completed, and S0+S1+S2 is
    // written back. ParseRtmpMessage still waits for C2 at this moment.
    buf.append(c0c1.data() + 100, c0c1.size() - 100);
    pr = brpc::policy::ParseRtmpMessage(&buf, socket.get(), false, &server);
    ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error());
    ASSERT_NE(nullptr, socket->parsing_context());

    char s0s1s2[1 + 1536 + 1536];
    size_t nread = 0;
    while (nread < sizeof(s0s1s2)) {
        const ssize_t nr = HANDLE_EINTR(read(
            peer_guard, s0s1s2 + nread, sizeof(s0s1s2) - nread));
        ASSERT_GT(nr, 0);
        nread += nr;
    }
    ASSERT_EQ(0x03, (uint8_t)s0s1s2[0]);

    ASSERT_EQ(0, socket->SetFailed());
    socket.reset();
    server.Stop(0);
    server.Join();
}

TEST(RtmpTest, complex_handshake_c1_is_accepted) {
    PlayingDummyService rtmp_service;
    brpc::Server server;
    brpc::ServerOptions server_opt;
    server_opt.rtmp_service = &rtmp_service;
    ASSERT_EQ(0, server.Start(0, &server_opt));

    int peer_fd = -1;
    const brpc::SocketId socket_id = CreatePairedSocket(&peer_fd);
    butil::fd_guard peer_guard(peer_fd);
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(socket_id, &socket));

    // C1 of the complex handshaking is verified by adobe_hs::C1::Load after
    // the connection is claimed, sniffing only checks its version field.
    // The all-zero C1 fails the verification and falls back to the simple
    // handshaking, which is not relevant here.
    std::string c0c1(1 + 1536, '\0');
    c0c1[0] = '\x03';                        // C0 (version)
    char* const version = &c0c1[1 + 4];      // C1.version
    version[0] = '\x80';
    version[1] = '\x00';
    version[2] = '\x07';
    version[3] = '\x02';                     // adobe_hs::FP_VERSION

    butil::IOBuf buf;
    buf.append(c0c1.data(), c0c1.size());
    const brpc::ParseResult pr = brpc::policy::ParseRtmpMessage(
        &buf, socket.get(), false, &server);
    ASSERT_NE(nullptr, socket->parsing_context());
    ASSERT_EQ(brpc::PARSE_ERROR_NOT_ENOUGH_DATA, pr.error()); // waiting C2

    ASSERT_EQ(0, socket->SetFailed());
    socket.reset();
    server.Stop(0);
    server.Join();
}

class RejectAllAuthenticator : public brpc::Authenticator {
public:
    int GenerateCredential(std::string*) const override { return 0; }
    int VerifyCredential(const std::string&, const butil::EndPoint&,
                         brpc::AuthContext*) const override { return -1; }
};

// Returns a port nothing is listening on, or -1.
static int PickUnusedPort() {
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

TEST(RtmpTest, not_served_on_internal_port) {
    PlayingDummyService rtmp_service;
    RejectAllAuthenticator auth;
    brpc::Server server;
    brpc::ServerOptions server_opt;
    server_opt.rtmp_service = &rtmp_service;
    server_opt.auth = &auth;
    bool started = false;
    for (int i = 0; i < 10 && !started; ++i) {
        server_opt.internal_port = PickUnusedPort();
        started = (server_opt.internal_port >= 0 &&
                   0 == server.Start("127.0.0.1:0", &server_opt));
    }
    ASSERT_TRUE(started);

    butil::EndPoint internal_point;
    ASSERT_EQ(0, butil::str2endpoint(
        "127.0.0.1", server_opt.internal_port, &internal_point));
    butil::fd_guard fd(butil::tcp_connect(internal_point, nullptr));
    ASSERT_GE(fd, 0);
    timeval tv = { 2, 0 };
    ASSERT_EQ(0, setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)));

    // Builtin services on internal_port pass authentication without any
    // credential, which latches the connection as authenticated.
    const std::string http_req =
        "GET /version HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
    ASSERT_EQ((int)http_req.size(), butil::WriteFileDescriptor(
        fd, http_req.data(), http_req.size()));
    // The reply may arrive in several segments, read until the status
    // line prefix is complete.
    const char status_prefix[] = "HTTP/1.1 200";
    const size_t prefix_len = sizeof(status_prefix) - 1;
    char resp[1024];
    size_t nread = 0;
    while (nread < prefix_len) {
        const ssize_t n =
            HANDLE_EINTR(read(fd, resp + nread, sizeof(resp) - nread));
        ASSERT_GT(n, 0);
        nread += n;
    }
    ASSERT_EQ(0, memcmp(resp, status_prefix, prefix_len));

    // internal_port serves builtin and Tabbed services only, an RTMP
    // handshake on the same connection must not reach rtmp_service. No
    // protocol accepts the bytes there, so the server closes the connection
    // and read() sees EOF. S0 (1 byte) means rtmp_service answered and -1
    // is the receive timeout, i.e. the connection was left open; both fail.
    char c0c1[1 + 1536];
    memset(c0c1, 0, sizeof(c0c1));
    c0c1[0] = 0x03;
    ASSERT_EQ((int)sizeof(c0c1),
              butil::WriteFileDescriptor(fd, c0c1, sizeof(c0c1)));
    char s0 = 0;
    const ssize_t n = HANDLE_EINTR(read(fd, &s0, 1));
    const int saved_errno = errno;
    ASSERT_EQ(0, n) << "n=" << n << " errno=" << saved_errno;

    server.Stop(0);
    server.Join();
}

TEST(RtmpTest, successfully_play_streams) {
    PlayingDummyService rtmp_service;
    brpc::Server server;
    brpc::ServerOptions server_opt;
    server_opt.rtmp_service = &rtmp_service;
    ASSERT_EQ(0, server.Start(0, &server_opt));

    brpc::RtmpClientOptions rtmp_opt;
    rtmp_opt.app = "hello";
    rtmp_opt.swfUrl = "anything";
    rtmp_opt.tcUrl = "rtmp://heheda";
    brpc::RtmpClient rtmp_client;
    ASSERT_EQ(0, rtmp_client.Init(server.listen_address(), rtmp_opt));

    // Create multiple streams.
    const int NSTREAM = 2;
    brpc::DestroyingPtr<TestRtmpClientStream> cstreams[NSTREAM];
    for (int i = 0; i < NSTREAM; ++i) {
        cstreams[i].reset(new TestRtmpClientStream);
        brpc::RtmpClientStreamOptions opt;
        opt.play_name = butil::string_printf("play_name_%d", i);
        //opt.publish_name = butil::string_printf("pub_name_%d", i);
        opt.wait_until_play_or_publish_is_sent = true;
        cstreams[i]->Init(&rtmp_client, opt);
    }
    sleep(5);
    for (int i = 0; i < NSTREAM; ++i) {
        cstreams[i]->assertions_on_successful_play();
    }
    LOG(INFO) << "Quiting program...";
}

TEST(RtmpTest, fail_to_play_streams) {
    PlayingDummyService rtmp_service;
    brpc::Server server;
    brpc::ServerOptions server_opt;
    server_opt.rtmp_service = &rtmp_service;
    ASSERT_EQ(0, server.Start(0, &server_opt));

    brpc::RtmpClientOptions rtmp_opt;
    rtmp_opt.app = "hello";
    rtmp_opt.swfUrl = "anything";
    rtmp_opt.tcUrl = "rtmp://heheda";
    brpc::RtmpClient rtmp_client;
    ASSERT_EQ(0, rtmp_client.Init(server.listen_address(), rtmp_opt));

    // Create multiple streams.
    const int NSTREAM = 2;
    brpc::DestroyingPtr<TestRtmpClientStream> cstreams[NSTREAM];
    for (int i = 0; i < NSTREAM; ++i) {
        cstreams[i].reset(new TestRtmpClientStream);
        brpc::RtmpClientStreamOptions opt;
        opt.play_name = UNEXIST_NAME;
        opt.wait_until_play_or_publish_is_sent = true;
        cstreams[i]->Init(&rtmp_client, opt);
    }
    sleep(1);
    for (int i = 0; i < NSTREAM; ++i) {
        cstreams[i]->assertions_on_failure();
    }
    LOG(INFO) << "Quiting program...";
}

TEST(RtmpTest, successfully_publish_streams) {
    PublishService rtmp_service;
    brpc::Server server;
    brpc::ServerOptions server_opt;
    server_opt.rtmp_service = &rtmp_service;
    ASSERT_EQ(0, server.Start(0, &server_opt));

    brpc::RtmpClientOptions rtmp_opt;
    rtmp_opt.app = "hello";
    rtmp_opt.swfUrl = "anything";
    rtmp_opt.tcUrl = "rtmp://heheda";
    brpc::RtmpClient rtmp_client;
    ASSERT_EQ(0, rtmp_client.Init(server.listen_address(), rtmp_opt));

    // Create multiple streams.
    const int NSTREAM = 2;
    brpc::DestroyingPtr<TestRtmpClientStream> cstreams[NSTREAM];
    for (int i = 0; i < NSTREAM; ++i) {
        cstreams[i].reset(new TestRtmpClientStream);
        brpc::RtmpClientStreamOptions opt;
        opt.publish_name = butil::string_printf("pub_name_%d", i);
        opt.wait_until_play_or_publish_is_sent = true;
        cstreams[i]->Init(&rtmp_client, opt);
    }
    const int REP = 5;
    for (int i = 0; i < REP; ++i) {
        brpc::RtmpVideoMessage vmsg;
        vmsg.timestamp = 1000 + i * 20;
        vmsg.frame_type = brpc::FLV_VIDEO_FRAME_KEYFRAME;
        vmsg.codec = brpc::FLV_VIDEO_AVC;
        vmsg.data.append(butil::string_printf("video_%d", i));
        for (int j = 0; j < NSTREAM; j += 2) {
            ASSERT_EQ(0, cstreams[j]->SendVideoMessage(vmsg));
        }
        
        brpc::RtmpAudioMessage amsg;
        amsg.timestamp = 1000 + i * 20;
        amsg.codec = brpc::FLV_AUDIO_AAC;
        amsg.rate = brpc::FLV_SOUND_RATE_44100HZ;
        amsg.bits = brpc::FLV_SOUND_16BIT;
        amsg.type = brpc::FLV_SOUND_STEREO;
        amsg.data.append(butil::string_printf("audio_%d", i));
        for (int j = 1; j < NSTREAM; j += 2) {
            ASSERT_EQ(0, cstreams[j]->SendAudioMessage(amsg));
        }
        
        bthread_usleep(500000);
    }
    std::vector<butil::intrusive_ptr<PublishStream> > created_streams;
    rtmp_service.move_created_streams(&created_streams);
    ASSERT_EQ(NSTREAM, (int)created_streams.size());
    for (int i = 0; i < NSTREAM; ++i) {
        EXPECT_EQ(1, created_streams[i]->_called_on_first_message);
    }
    for (int j = 0; j < NSTREAM; j += 2) {
        ASSERT_EQ(REP, created_streams[j]->_nvideomsg);
    }
    for (int j = 1; j < NSTREAM; j += 2) {
        ASSERT_EQ(REP, created_streams[j]->_naudiomsg);
    }
    LOG(INFO) << "Quiting program...";
}

TEST(RtmpTest, failed_to_publish_streams) {
    PublishService rtmp_service;
    brpc::Server server;
    brpc::ServerOptions server_opt;
    server_opt.rtmp_service = &rtmp_service;
    ASSERT_EQ(0, server.Start(0, &server_opt));

    brpc::RtmpClientOptions rtmp_opt;
    rtmp_opt.app = "hello";
    rtmp_opt.swfUrl = "anything";
    rtmp_opt.tcUrl = "rtmp://heheda";
    brpc::RtmpClient rtmp_client;
    ASSERT_EQ(0, rtmp_client.Init(server.listen_address(), rtmp_opt));

    // Create multiple streams.
    const int NSTREAM = 2;
    brpc::DestroyingPtr<TestRtmpClientStream> cstreams[NSTREAM];
    for (int i = 0; i < NSTREAM; ++i) {
        cstreams[i].reset(new TestRtmpClientStream);
        brpc::RtmpClientStreamOptions opt;
        opt.publish_name = UNEXIST_NAME;
        opt.wait_until_play_or_publish_is_sent = true;
        cstreams[i]->Init(&rtmp_client, opt);
    }
    sleep(1);
    for (int i = 0; i < NSTREAM; ++i) {
        cstreams[i]->assertions_on_failure();
    }
    std::vector<butil::intrusive_ptr<PublishStream> > created_streams;
    rtmp_service.move_created_streams(&created_streams);
    ASSERT_EQ(NSTREAM, (int)created_streams.size());
    for (int i = 0; i < NSTREAM; ++i) {
        ASSERT_EQ(0, created_streams[i]->_called_on_first_message);
        ASSERT_EQ(0, created_streams[i]->_nvideomsg);
        ASSERT_EQ(0, created_streams[i]->_naudiomsg);
    }
    LOG(INFO) << "Quiting program...";
}

TEST(RtmpTest, failed_to_connect_client_streams) {
    brpc::RtmpClientOptions rtmp_opt;
    rtmp_opt.app = "hello";
    rtmp_opt.swfUrl = "anything";
    rtmp_opt.tcUrl = "rtmp://heheda";
    brpc::RtmpClient rtmp_client;
    ASSERT_EQ(0, rtmp_client.Init("localhost:8572", rtmp_opt));

    // Create multiple streams.
    const int NSTREAM = 2;
    brpc::DestroyingPtr<TestRtmpClientStream> cstreams[NSTREAM];
    for (int i = 0; i < NSTREAM; ++i) {
        cstreams[i].reset(new TestRtmpClientStream);
        brpc::RtmpClientStreamOptions opt;
        opt.play_name = butil::string_printf("play_name_%d", i);
        opt.wait_until_play_or_publish_is_sent = true;
        cstreams[i]->Init(&rtmp_client, opt);
        cstreams[i]->assertions_on_failure();
    }
    LOG(INFO) << "Quiting program...";
}

TEST(RtmpTest, destroy_client_streams_before_init) {
    brpc::RtmpClientOptions rtmp_opt;
    rtmp_opt.app = "hello";
    rtmp_opt.swfUrl = "anything";
    rtmp_opt.tcUrl = "rtmp://heheda";
    brpc::RtmpClient rtmp_client;
    ASSERT_EQ(0, rtmp_client.Init("localhost:8573", rtmp_opt));

    // Create multiple streams.
    const int NSTREAM = 2;
    butil::intrusive_ptr<TestRtmpClientStream> cstreams[NSTREAM];
    for (int i = 0; i < NSTREAM; ++i) {
        cstreams[i].reset(new TestRtmpClientStream);
        cstreams[i]->Destroy();
        ASSERT_EQ(1, cstreams[i]->_called_on_stop);
        ASSERT_EQ(brpc::RtmpClientStream::STATE_DESTROYING, cstreams[i]->_state);
        brpc::RtmpClientStreamOptions opt;
        opt.play_name = butil::string_printf("play_name_%d", i);
        opt.wait_until_play_or_publish_is_sent = true;
        cstreams[i]->Init(&rtmp_client, opt);
        cstreams[i]->assertions_on_failure();
    }
    LOG(INFO) << "Quiting program...";
}

TEST(RtmpTest, destroy_retrying_client_streams_before_init) {
    brpc::RtmpClientOptions rtmp_opt;
    rtmp_opt.app = "hello";
    rtmp_opt.swfUrl = "anything";
    rtmp_opt.tcUrl = "rtmp://heheda";
    brpc::RtmpClient rtmp_client;
    ASSERT_EQ(0, rtmp_client.Init("localhost:8573", rtmp_opt));

    // Create multiple streams.
    const int NSTREAM = 2;
    butil::intrusive_ptr<TestRtmpRetryingClientStream> cstreams[NSTREAM];
    for (int i = 0; i < NSTREAM; ++i) {
        cstreams[i].reset(new TestRtmpRetryingClientStream);
        cstreams[i]->Destroy();
        ASSERT_EQ(1, cstreams[i]->_called_on_stop);
        brpc::RtmpRetryingClientStreamOptions opt;
        opt.play_name = butil::string_printf("play_name_%d", i);
        brpc::SubStreamCreator* sc = new RtmpSubStreamCreator(&rtmp_client);
        cstreams[i]->Init(sc, opt);
        ASSERT_EQ(1, cstreams[i]->_called_on_stop);
    }
    LOG(INFO) << "Quiting program...";
}

TEST(RtmpTest, destroy_client_streams_during_creation) {
    PlayingDummyService rtmp_service(2000/*sleep 2s*/);
    brpc::Server server;
    brpc::ServerOptions server_opt;
    server_opt.rtmp_service = &rtmp_service;
    ASSERT_EQ(0, server.Start(0, &server_opt));

    brpc::RtmpClientOptions rtmp_opt;
    rtmp_opt.app = "hello";
    rtmp_opt.swfUrl = "anything";
    rtmp_opt.tcUrl = "rtmp://heheda";
    brpc::RtmpClient rtmp_client;
    ASSERT_EQ(0, rtmp_client.Init(server.listen_address(), rtmp_opt));

    // Create multiple streams.
    const int NSTREAM = 2;
    butil::intrusive_ptr<TestRtmpClientStream> cstreams[NSTREAM];
    for (int i = 0; i < NSTREAM; ++i) {
        cstreams[i].reset(new TestRtmpClientStream);
        brpc::RtmpClientStreamOptions opt;
        opt.play_name = butil::string_printf("play_name_%d", i);
        cstreams[i]->Init(&rtmp_client, opt);
        ASSERT_EQ(0, cstreams[i]->_called_on_stop);
        usleep(500*1000);
        ASSERT_EQ(0, cstreams[i]->_called_on_stop);
        cstreams[i]->Destroy();
        usleep(10*1000);
        ASSERT_EQ(1, cstreams[i]->_called_on_stop);
    }
    LOG(INFO) << "Quiting program...";
}

TEST(RtmpTest, destroy_retrying_client_streams_during_creation) {
    PlayingDummyService rtmp_service(2000/*sleep 2s*/);
    brpc::Server server;
    brpc::ServerOptions server_opt;
    server_opt.rtmp_service = &rtmp_service;
    ASSERT_EQ(0, server.Start(0, &server_opt));

    brpc::RtmpClientOptions rtmp_opt;
    rtmp_opt.app = "hello";
    rtmp_opt.swfUrl = "anything";
    rtmp_opt.tcUrl = "rtmp://heheda";
    brpc::RtmpClient rtmp_client;
    ASSERT_EQ(0, rtmp_client.Init(server.listen_address(), rtmp_opt));

    // Create multiple streams.
    const int NSTREAM = 2;
    butil::intrusive_ptr<TestRtmpRetryingClientStream> cstreams[NSTREAM];
    for (int i = 0; i < NSTREAM; ++i) {
        cstreams[i].reset(new TestRtmpRetryingClientStream);
        brpc::RtmpRetryingClientStreamOptions opt;
        opt.play_name = butil::string_printf("play_name_%d", i);
        brpc::SubStreamCreator* sc = new RtmpSubStreamCreator(&rtmp_client);
        cstreams[i]->Init(sc, opt);
        ASSERT_EQ(0, cstreams[i]->_called_on_stop);
        usleep(500*1000);
        ASSERT_EQ(0, cstreams[i]->_called_on_stop);
        cstreams[i]->Destroy();
        usleep(10*1000);
        ASSERT_EQ(1, cstreams[i]->_called_on_stop);
    }
    LOG(INFO) << "Quiting program...";
}

TEST(RtmpTest, retrying_stream) {
    PlayingDummyService rtmp_service;
    brpc::Server server;
    brpc::ServerOptions server_opt;
    server_opt.rtmp_service = &rtmp_service;
    ASSERT_EQ(0, server.Start(0, &server_opt));
    const butil::EndPoint server_address = server.listen_address();

    brpc::RtmpClientOptions rtmp_opt;
    rtmp_opt.app = "hello";
    rtmp_opt.swfUrl = "anything";
    rtmp_opt.tcUrl = "rtmp://heheda";
    brpc::RtmpClient rtmp_client;
    ASSERT_EQ(0, rtmp_client.Init(server_address, rtmp_opt));

    // Create multiple streams.
    const int NSTREAM = 2;
    brpc::DestroyingPtr<TestRtmpRetryingClientStream> cstreams[NSTREAM];
    for (int i = 0; i < NSTREAM; ++i) {
        cstreams[i].reset(new TestRtmpRetryingClientStream);
        brpc::Controller cntl;
        brpc::RtmpRetryingClientStreamOptions opt;
        opt.play_name = butil::string_printf("name_%d", i);
        brpc::SubStreamCreator* sc = new RtmpSubStreamCreator(&rtmp_client);
        cstreams[i]->Init(sc, opt);
    }
    sleep(3);
    LOG(INFO) << "Stopping server";
    server.Stop(0);
    server.Join();
    LOG(INFO) << "Stopped server and sleep for a while";
    sleep(3);
    ASSERT_EQ(0, server.Start(server_address, &server_opt));
    sleep(3);
    for (int i = 0; i < NSTREAM; ++i) {
        ASSERT_EQ(1, cstreams[i]->_called_on_first_message);
        ASSERT_EQ(2, cstreams[i]->_called_on_playable);
    }
    LOG(INFO) << "Quiting program...";
}
