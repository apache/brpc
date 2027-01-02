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


#include "brpc/stream.h"

#include <algorithm>
#include <limits>
#include <gflags/gflags.h>
#include "butil/time.h"
#include "butil/object_pool.h"
#include "butil/unique_ptr.h"
#include "bthread/id.h"
#include "bthread/unstable.h"
#include "brpc/log.h"
#include "brpc/socket.h"
#include "brpc/controller.h"
#include "brpc/input_messenger.h"
#include "brpc/policy/streaming_rpc_protocol.h"
#include "brpc/policy/baidu_rpc_protocol.h"
#include "brpc/policy/baidu_rpc_meta.pb.h"
#include "brpc/policy/most_common_message.h"
#include "brpc/stream_impl.h"


namespace brpc {

DECLARE_bool(usercode_in_pthread);
DECLARE_uint64(max_body_size);
DECLARE_int64(socket_max_streams_unconsumed_bytes);
DEFINE_uint64(stream_write_max_segment_size, 512 * 1024 * 1024,
              "Stream message exceeding this size will be automatically split into smaller segments");
BRPC_VALIDATE_GFLAG(stream_write_max_segment_size, PositiveInteger);
DEFINE_int32(stream_max_streams_per_request, 64,
             "Maximum number of streams that StreamAccept creates for one "
             "request. Raise this flag if an application needs to accept "
             "more streams per request");
BRPC_VALIDATE_GFLAG(stream_max_streams_per_request, PositiveInteger);

const static butil::IOBuf *TIMEOUT_TASK = (butil::IOBuf*)-1L;
// DATA tasks always own a non-null IOBuf, even for an empty message.
static butil::IOBuf* const START_IDLE_TIMER_TASK = nullptr;

Stream::Stream(Forbidden f)
    : VersionedRefWithId<Stream>(f)
    , _host_socket(nullptr)
    , _connected(false)
    , _close_ready(false)
    , _close_sent(false)
    , _connecting(false)
    , _pending_remote_consumed(0)
    , _error_code(0)
    , _produced(0)
    , _remote_consumed(0)
    , _written_to_socket(0)
    , _socket_unconsumed_size(0)
    , _cur_buf_size(0)
    , _local_consumed(0)
    , _atomic_local_consumed(0)
    , _parse_rpc_response(false)
    , _rpc_response_failed(false)
    , _rpc_call_id(0)
    , _server_accepted_stream(false)
    , _need_feedback(false)
    , _track_socket_unconsumed(false)
    , _pending_buf(nullptr)
    , _start_idle_timer_us(0)
    , _idle_timer(0) {
    CHECK_EQ(0, bthread_mutex_init(&_connect_mutex, nullptr));
    CHECK_EQ(0, bthread_mutex_init(&_congestion_control_mutex, nullptr));
}

Stream::~Stream() {
    // Clear pending buffer
    if (_pending_buf != nullptr) {
        delete _pending_buf;
        _pending_buf = nullptr;
    }
    CHECK(_host_socket == nullptr);
    bthread_mutex_destroy(&_connect_mutex);
    bthread_mutex_destroy(&_congestion_control_mutex);
}

int Stream::Create(const StreamOptions &options, 
                   const StreamSettings* remote_settings,
                   StreamId *id, bool parse_rpc_response) {
    return VersionedRefWithId<Stream>::Create(
        id, options, remote_settings, parse_rpc_response);
}

int Stream::OnCreated(const StreamOptions& options,
                      const StreamSettings* remote_settings,
                      bool parse_rpc_response) {
    _host_socket = nullptr;
    _connected.store(false, butil::memory_order_relaxed);
    _close_ready = false;
    _close_sent = false;
    _connecting = false;
    _pending_remote_consumed = 0;
    _options = options;
    _error_code = 0;
    _error_text.clear();
    _pending_writes.clear();
    _produced = 0;
    _remote_consumed = 0;
    _written_to_socket = 0;
    _socket_unconsumed_size = 0;
    _local_consumed = 0;
    _atomic_local_consumed.store(0, butil::memory_order_relaxed);
    _parse_rpc_response = parse_rpc_response;
    _rpc_response_failed = false;
    _rpc_call_id.store(0, butil::memory_order_relaxed);
    _server_accepted_stream = (remote_settings != nullptr);
    _pending_buf = nullptr;
    _start_idle_timer_us = 0;
    _idle_timer = 0;
    _remote_settings.Clear();

    _cur_buf_size = options.max_buf_size > 0 ? options.max_buf_size : 0;
    if (options.max_buf_size > 0 && options.min_buf_size > options.max_buf_size) {
        // set 0 if min_buf_size is invalid.
        _options.min_buf_size = 0;
        LOG(WARNING) << "options.min_buf_size is larger than options.max_buf_size, it will be set to 0.";
    }
    _track_socket_unconsumed = FLAGS_socket_max_streams_unconsumed_bytes > 0;
    if (_track_socket_unconsumed && _options.min_buf_size > 0) {
        _cur_buf_size = _options.min_buf_size;
    }
    _need_feedback = _cur_buf_size > 0;

    if (remote_settings != nullptr) {
        _remote_settings.MergeFrom(*remote_settings);
    }

    CHECK_EQ(0, bthread_id_list_init(&_writable_wait_list, 8, 8/*FIXME*/));

    bthread::ExecutionQueueOptions q_opt;
    q_opt.bthread_attr 
        = FLAGS_usercode_in_pthread ? BTHREAD_ATTR_PTHREAD : BTHREAD_ATTR_NORMAL;
    if (bthread::execution_queue_start(&_consumer_queue, &q_opt, Consume, this) != 0) {
        LOG(FATAL) << "Fail to create ExecutionQueue";
        return -1;
    }

    // The consumer queue holds one reference to this Stream.
    AddReference();
    return 0;
}

void Stream::SendCloseIfNeeded() {
    {
        BAIDU_SCOPED_LOCK(_connect_mutex);
        // A flush in progress will retry here after its last socket write.
        if (!_close_ready || _connecting || _close_sent ||
            _host_socket == nullptr || !_remote_settings.IsInitialized()) {
            return;
        }
        _close_sent = true;
    }
    // The caller holds a Stream reference, which also pins the host socket.
    policy::SendStreamClose(_host_socket, _remote_settings.stream_id(), id());
}

void Stream::OnFailed(int error_code, const std::string& error_text) {
    {
        // Record the error for on_failed callback fired in Consume(), and discard
        // any writes buffered before connecting.
        BAIDU_SCOPED_LOCK(_connect_mutex);
        _error_code = error_code;
        _error_text = error_text;
        RollbackPendingWrites(_pending_writes, 0);
        _pending_writes.clear();
    }

    // SetRemoteConsumed may also be releasing waiters after a flush. Detach
    // them under the same lock and run their callbacks outside both locks.
    bthread_id_list_t waiters;
    CHECK_EQ(0, bthread_id_list_init(&waiters, 0, 0));
    {
        BAIDU_SCOPED_LOCK(_congestion_control_mutex);
        bthread_id_list_swap(&waiters, &_writable_wait_list);
        if (_socket_unconsumed_size != 0) {
            if (_host_socket != nullptr) {
                _host_socket->_total_streams_unconsumed_size.fetch_sub(
                    _socket_unconsumed_size, butil::memory_order_relaxed);
            }
            _socket_unconsumed_size = 0;
        }
    }
    bthread_id_list_reset(&waiters, ECONNRESET);
    bthread_id_list_destroy(&waiters);
    SendCloseIfNeeded();

    // The first critical section waited for any in-flight SetHostSocket().
    // Later attempts observe Failed() and cannot add the stream back.
    if (_host_socket != nullptr) {
        _host_socket->RemoveStream(id());
    }

    // Stop the consumer queue. Consume() will fire on_failed/on_closed and
    // release the reference held by the queue, which may recycle this instance.
    bthread::execution_queue_stop(_consumer_queue);
}

void Stream::BeforeRecycled() {
    if (_pending_buf != nullptr) {
        delete _pending_buf;
        _pending_buf = nullptr;
    }

    _pending_writes.clear();
    bthread_id_list_destroy(&_writable_wait_list);
    if (_host_socket != nullptr) {
        DereferenceSocket(_host_socket);
        _host_socket = nullptr;
    }
}

std::string Stream::OnDescription() const {
    BAIDU_SCOPED_LOCK(_connect_mutex);
    if (_host_socket != nullptr) {
        return _host_socket->description();
    } else {
        return "host_socket=NULL";
    }
}

int Stream::WritePacked(const butil::IOBuf& data,
                        const StreamWriteOptions* options) {
    if (_host_socket == nullptr) {
        CHECK(false) << "Not connected";
        errno = EBADF;
        return -1;
    }
    if (!_remote_settings.writable()) {
        LOG(WARNING) << "The remote side of Stream=" << id()
                     << "->" << _remote_settings.stream_id()
                     << "@" << _host_socket->remote_side()
                     << " doesn't have a handler";
        errno = EBADF;
        return -1;
    }

    Socket::WriteOptions wopt;
    wopt.write_in_background = options != nullptr && options->write_in_background;

    // Pack the whole message (splitting large data into multiple STRM frames)
    // into a SINGLE IOBuf, then hand it to Socket::Write in one shot.
    butil::IOBuf remaining(data);
    butil::IOBuf out;
    bool has_continuation = true;
    do {
        butil::IOBuf segment;
        remaining.cutn(&segment, FLAGS_stream_write_max_segment_size);
        has_continuation = !remaining.empty();
        StreamFrameMeta fm;
        fm.set_stream_id(_remote_settings.stream_id());
        fm.set_source_stream_id(id());
        fm.set_frame_type(FRAME_TYPE_DATA);
        fm.set_has_continuation(has_continuation);
        policy::PackStreamMessage(&out, fm, &segment);
    } while (has_continuation);

    if (BRPC_HANDLE_EOVERCROWDED(_host_socket->Write(&out, &wopt)) != 0) {
        // Stream may be closed by peer before.
        LOG(WARNING) << "Fail to write to host socket of stream=" << id()
                     << ", " << berror();
        return -1;
    }
    return 0;
}

void Stream::WriteToHostSocket(butil::IOBuf* b) {
    BRPC_HANDLE_EOVERCROWDED(_host_socket->Write(b));
}

void Stream::RollbackProduced(size_t data_length) {
    if (!_need_feedback) {
        return;
    }
    const int saved_errno = errno;
    bool invalid_feedback = false;
    {
        BAIDU_SCOPED_LOCK(_congestion_control_mutex);
        _produced -= data_length;
        invalid_feedback = !Failed() && _remote_consumed > _produced;
    }
    if (invalid_feedback) {
        LOG(WARNING) << "Close stream=" << id()
                     << " whose remote_consumed exceeds produced bytes"
                        " after write rollback";
        Close(EPROTO, "Feedback frame has invalid consumed_size");
    }
    errno = saved_errno;
}

void Stream::ReconcileSocketUnconsumedLocked(size_t remote_consumed) {
    if (Failed() || _host_socket == nullptr) {
        return;
    }
    const size_t desired_unconsumed =
        _written_to_socket > remote_consumed
            ? _written_to_socket - remote_consumed
            : 0;
    if (desired_unconsumed > _socket_unconsumed_size) {
        _host_socket->_total_streams_unconsumed_size.fetch_add(
            desired_unconsumed - _socket_unconsumed_size,
            butil::memory_order_relaxed);
    } else if (desired_unconsumed < _socket_unconsumed_size) {
        _host_socket->_total_streams_unconsumed_size.fetch_sub(
            _socket_unconsumed_size - desired_unconsumed,
            butil::memory_order_relaxed);
    }
    _socket_unconsumed_size = desired_unconsumed;
}

void Stream::RecordSocketWrite(size_t data_length) {
    if (!_track_socket_unconsumed) {
        return;
    }
    BAIDU_SCOPED_LOCK(_congestion_control_mutex);
    if (!Failed()) {
        _written_to_socket += data_length;
        ReconcileSocketUnconsumedLocked(_remote_consumed);
    }
}

int Stream::AppendIfNotFull(const butil::IOBuf &data,
                            const StreamWriteOptions* options) {
    if (Failed()) {
        errno = ECONNRESET;
        return -1;
    }

    size_t data_length = data.length();
    if (_need_feedback) {
        std::unique_lock<bthread_mutex_t> lck(_congestion_control_mutex);
        if (_produced >= _remote_consumed + _cur_buf_size) {
            const size_t saved_produced = _produced;
            const size_t saved_remote_consumed = _remote_consumed;
            const size_t saved_buf_size = _cur_buf_size;
            lck.unlock();
            RPC_VLOG << "Stream=" << id() << " is full"
                     << "_produced=" << saved_produced
                     << " _remote_consumed=" << saved_remote_consumed
                     << " gap=" << saved_produced - saved_remote_consumed
                     << " max_buf_size=" << saved_buf_size;
            return 1;
        }
        _produced += data_length;
    }

    // Fast path (the common case): once connected, write directly WITHOUT
    // taking _connect_mutex. `_connected` is a one-way transition published
    // by SetConnected() after flushing pending writes, so ordering is preserved
    // and this path stays lock-free (besides the optional congestion window).
    if (_connected.load(butil::memory_order_acquire)) {
        if (WritePacked(data, options) != 0) {
            RollbackProduced(data_length);
            return -1;
        }
        RecordSocketWrite(data_length);
        return 0;
    }

    // Slow path (rare): not connected yet, so the remote stream id is unknown.
    // Buffer the raw data and options under `_connect_mutex`. SetConnected()
    // will flush it.
    {
        BAIDU_SCOPED_LOCK(_connect_mutex);
        if (Failed()) {
            RollbackProduced(data_length);
            return -1;
        }
        if (!_connected.load(butil::memory_order_acquire)) {
            _pending_writes.emplace_back(data, options);
            return 0;
        }
        // Connected between the two checks. SetConnected() has enqueued
        // all pending writes before publishing _connected under this lock.
    }

    if (WritePacked(data, options) != 0) {
        RollbackProduced(data_length);
        return -1;
    }
    RecordSocketWrite(data_length);
    return 0;
}

int Stream::SetRemoteConsumed(size_t new_remote_consumed) {
    if (!_connected.load(butil::memory_order_acquire)) {
        BAIDU_SCOPED_LOCK(_connect_mutex);
        if (!_connected.load(butil::memory_order_relaxed)) {
            if (!_connecting) {
                return 0;
            }
            if (!_need_feedback) {
                return -1;
            }
            {
                BAIDU_SCOPED_LOCK(_congestion_control_mutex);
                if (Failed()) {
                    return 0;
                }
                if (new_remote_consumed > _produced) {
                    return -1;
                }
            }
            // The peer can acknowledge a pending write before WritePacked
            // returns. Apply the cumulative feedback after accounting for it.
            _pending_remote_consumed =
                std::max(_pending_remote_consumed, new_remote_consumed);
            return 0;
        }
    }
    bthread_id_list_t tmplist;
    CHECK_EQ(0, bthread_id_list_init(&tmplist, 0, 0));
    BRPC_SCOPE_EXIT { bthread_id_list_destroy(&tmplist); };
    {
        BAIDU_SCOPED_LOCK(_congestion_control_mutex);
        if (Failed()) {
            return 0;
        }
        if (!_need_feedback) {
            return -1;
        }
        if (new_remote_consumed > _produced) {
            return -1;
        }
        if (_remote_consumed >= new_remote_consumed) {
            return 0;
        }
        const bool was_full = _produced >= _remote_consumed + _cur_buf_size;

        if (_track_socket_unconsumed && _host_socket != nullptr) {
            ReconcileSocketUnconsumedLocked(new_remote_consumed);
            const int64_t limit = FLAGS_socket_max_streams_unconsumed_bytes;
            if (limit > 0) {
                const int64_t total_unconsumed =
                    _host_socket->_total_streams_unconsumed_size.load(
                        butil::memory_order_relaxed);
                if (total_unconsumed > limit) {
                    if (_options.min_buf_size > 0) {
                        _cur_buf_size = _options.min_buf_size;
                    } else if (_cur_buf_size > 1) {
                        _cur_buf_size /= 2;
                    }
                    LOG(INFO) << "stream consumers on socket "
                              << _host_socket->id()
                              << " is crowded, cut stream " << id()
                              << " buffer to " << _cur_buf_size;
                } else if (_produced - new_remote_consumed >= _cur_buf_size &&
                           (_options.max_buf_size <= 0 ||
                            _cur_buf_size <
                                (size_t)_options.max_buf_size)) {
                    if (_options.max_buf_size > 0 &&
                        _cur_buf_size * 2 >
                            (size_t)_options.max_buf_size) {
                        _cur_buf_size = _options.max_buf_size;
                    } else {
                        _cur_buf_size *= 2;
                    }
                }
            }
        }

        _remote_consumed = new_remote_consumed;
        const bool is_full =
            _produced >= _remote_consumed + _cur_buf_size;
        if (was_full && !is_full) {
            bthread_id_list_swap(&tmplist, &_writable_wait_list);
        }
    }

    // broadcast
    bthread_id_list_reset(&tmplist, 0);
    return 0;
}

void* Stream::RunOnWritable(void* arg) {
    WritableMeta *wm = (WritableMeta*)arg;
    wm->on_writable(wm->id, wm->arg, wm->error_code);
    delete wm;
    return nullptr;
}

int Stream::TriggerOnWritable(bthread_id_t id, void *data, int error_code) {
    WritableMeta *wm = (WritableMeta*)data;
    
    if (wm->has_timer) {
        bthread_timer_del(wm->timer);
    }
    wm->error_code = error_code;
    if (wm->new_thread) {
        const bthread_attr_t* attr = 
            FLAGS_usercode_in_pthread ? &BTHREAD_ATTR_PTHREAD
            : &BTHREAD_ATTR_NORMAL;
        bthread_t tid;
        if (bthread_start_background(&tid, attr, RunOnWritable, wm) != 0) {
            LOG(FATAL) << "Fail to start bthread" << berror();
            RunOnWritable(wm);
        }
    } else {
        RunOnWritable(wm);
    }
    return bthread_id_unlock_and_destroy(id);
}

void OnTimedOut(void *arg) {
    bthread_id_t id = { reinterpret_cast<uint64_t>(arg) };
    bthread_id_error(id, ETIMEDOUT);
}

void Stream::Wait(void (*on_writable)(StreamId, void*, int), void* arg, 
                  const timespec* due_time, bool new_thread, bthread_id_t *join_id) {
    WritableMeta *wm = new WritableMeta;
    wm->on_writable = on_writable;
    wm->id = id();
    wm->arg = arg;
    wm->new_thread = new_thread;
    wm->has_timer = false;
    bthread_id_t wait_id;
    const int rc = bthread_id_create(&wait_id, wm, TriggerOnWritable);
    if (rc != 0) {
        CHECK(false) << "Fail to create bthread_id, " << berror(rc);
        wm->error_code = rc;
        RunOnWritable(wm);
        return;
    }
    if (join_id) {
        *join_id = wait_id;
    }
    CHECK_EQ(0, bthread_id_lock(wait_id, nullptr));
    if (due_time != nullptr) {
        wm->has_timer = true;
        const int rc = bthread_timer_add(&wm->timer, *due_time,
                                         OnTimedOut, 
                                         reinterpret_cast<void*>(wait_id.value));
        if (rc != 0) {
            LOG(ERROR) << "Fail to add timer, " << berror(rc);
            CHECK_EQ(0, TriggerOnWritable(wait_id, wm, rc));
        }
    }
    bthread_mutex_lock(&_congestion_control_mutex);
    const bool failed = Failed();
    if (failed || !_need_feedback ||
        _produced < _remote_consumed + _cur_buf_size) {
        bthread_mutex_unlock(&_congestion_control_mutex);
        CHECK_EQ(0, TriggerOnWritable(wait_id, wm, failed ? ECONNRESET : 0));
        return;
    } else {
        bthread_id_list_add(&_writable_wait_list, wait_id);
        bthread_mutex_unlock(&_congestion_control_mutex);
    }
    CHECK_EQ(0, bthread_id_unlock(wait_id));
}

void Stream::Wait(void (*on_writable)(StreamId, void *, int), void *arg,
                  const timespec* due_time) {
    return Wait(on_writable, arg, due_time, true, nullptr);
}

void OnWritable(StreamId, void *arg, int error_code) {
    *(int*)arg = error_code;
}

int Stream::Wait(const timespec* due_time) {
    int rc;
    bthread_id_t join_id = INVALID_BTHREAD_ID;
    Wait(OnWritable, &rc, due_time, false, &join_id);
    if (join_id != INVALID_BTHREAD_ID) {
        bthread_id_join(join_id);
    }
    return rc;
}

void Stream::RollbackPendingWrites(const std::vector<PendingWrite>& pending,
                                   size_t first) {
    size_t unsent = 0;
    for (size_t i = first; i < pending.size(); ++i) {
        unsent += pending[i].data.length();
    }
    if (unsent != 0) {
        RollbackProduced(unsent);
    }
}

void Stream::FlushPendingWrites(const std::vector<PendingWrite>& pending) {
    for (size_t i = 0; i < pending.size(); ++i) {
        if (Failed()) {
            RollbackPendingWrites(pending, i);
            return;
        }
        if (WritePacked(pending[i].data, &pending[i].options) != 0) {
            const int error_code = errno != 0 ? errno : EIO;
            // OnFailed handles writes appended to _pending_writes while this
            // batch was out of the lock. Only roll back our own unsent suffix.
            RollbackPendingWrites(pending, i);
            VersionedRefWithId<Stream>::SetFailed(
                error_code, "Failed to flush pending writes during connection");
            return;
        }
        RecordSocketWrite(pending[i].data.length());
    }
}

void Stream::SetConnected() {
    return SetConnected(nullptr);
}

void Stream::SetConnected(const StreamSettings* remote_settings) {
    std::unique_lock<bthread_mutex_t> lock(_connect_mutex);
    // The first caller owns setup, including any unlocked flush below.
    if (_close_ready) {
        return;
    }
    CHECK(_host_socket != nullptr);
    if (remote_settings != nullptr) {
        CHECK(!_remote_settings.IsInitialized());
        _remote_settings.MergeFrom(*remote_settings);
    } else {
        CHECK(_remote_settings.IsInitialized());
    }
    // Even if OnFailed ran before we got here, the peer now knows our ID.
    _close_ready = true;
    _connecting = true;
    RPC_VLOG << "stream=" << id() << " is connected to stream_id="
             << _remote_settings.stream_id() << " at host_socket=" << *_host_socket;

    // Socket::Write can synchronously fail the socket and reenter OnFailed.
    // Keep _connected false so writers append behind the batch being flushed.
    std::vector<PendingWrite> pending;
    while (!Failed() && !_pending_writes.empty()) {
        pending.swap(_pending_writes);
        lock.unlock();
        FlushPendingWrites(pending);
        pending.clear();
        lock.lock();
    }
    _connecting = false;
    // Observe an empty queue and publish the fast path in one critical section.
    // SetFailed can change the version without taking _connect_mutex.
    if (!Failed()) {
        _connected.store(true, butil::memory_order_seq_cst);
    }
    if (Failed()) {
        _connected.store(false, butil::memory_order_relaxed);
        lock.unlock();
        SendCloseIfNeeded();
        return;
    }
    const size_t pending_remote_consumed = _pending_remote_consumed;
    _pending_remote_consumed = 0;
    lock.unlock();

    if (pending_remote_consumed != 0 &&
        SetRemoteConsumed(pending_remote_consumed) != 0) {
        Close(EPROTO, "Feedback frame has invalid consumed_size");
        return;
    }
    if (_server_accepted_stream && _options.idle_timeout_ms >= 0) {
        // Serialize timer management with early DATA and queue shutdown.
        const int rc = bthread::execution_queue_execute(
            _consumer_queue, START_IDLE_TIMER_TASK);
        LOG_IF(WARNING, rc != 0 && !Failed()) << "Fail to start idle timer";
    }
    // Pair with the seq_cst increment and recheck in Consume. Either we see
    // the early bytes here or the consumer sees that we are connected.
    if (_remote_settings.need_feedback()) {
        const auto consumed_bytes =
            _atomic_local_consumed.load(butil::memory_order_seq_cst);
        if (consumed_bytes > 0) {
            SendFeedback(consumed_bytes);
        }
    }
}

int Stream::OnReceived(const StreamFrameMeta& fm, butil::IOBuf *buf, Socket* sock) {
    if (!_connected.load(butil::memory_order_acquire)) {
        if (_server_accepted_stream) {
            BAIDU_SCOPED_LOCK(_connect_mutex);
            if (_host_socket == nullptr || _host_socket->id() != sock->id()) {
                LOG(WARNING) << "stream=" << id()
                             << " dropped a frame from a foreign socket";
                return -1;
            }
        } else if (SetHostSocket(sock) != 0) {
            return -1;
        }
    } else if (_host_socket == nullptr || _host_socket->id() != sock->id()) {
        LOG(WARNING) << "stream=" << id()
                     << " dropped a frame from a foreign socket";
        return -1;
    }

    switch (fm.frame_type()) {
    case FRAME_TYPE_FEEDBACK: {
        if (!buf->empty()) {
            LOG(WARNING) << "Close stream=" << id()
                         << " whose feedback frame has payload_size="
                         << buf->size();
            Close(EPROTO, "Feedback frame must not contain a payload");
            return -1;
        }
        const int64_t consumed_size = fm.feedback().consumed_size();
        if (consumed_size < 0 ||
            static_cast<uint64_t>(consumed_size) >
                static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
            LOG(WARNING) << "Close stream=" << id()
                         << " whose feedback frame has invalid consumed_size="
                         << consumed_size;
            Close(EPROTO, "Feedback frame has invalid consumed_size");
            return -1;
        }
        if (SetRemoteConsumed(static_cast<size_t>(consumed_size)) != 0) {
            LOG(WARNING) << "Close stream=" << id()
                         << " that received invalid feedback consumed_size="
                         << consumed_size;
            Close(EPROTO, _need_feedback
                              ? "Feedback frame has invalid consumed_size"
                              : "Feedback is disabled for this stream");
            return -1;
        }
        break;
    }
    case FRAME_TYPE_DATA:
        if (buf->length() > FLAGS_max_body_size ||
            (_pending_buf != nullptr &&
             _pending_buf->length() > FLAGS_max_body_size - buf->length())) {
            LOG(WARNING) << "Close stream=" << id()
                         << " whose pending message size="
                         << (_pending_buf != nullptr ? _pending_buf->length() : 0)
                         << " plus frame size=" << buf->length()
                         << " exceeds max_body_size=" << FLAGS_max_body_size;
            delete _pending_buf;
            _pending_buf = nullptr;
            Close(EMSGSIZE, "Reassembled stream message is too large");
            return -1;
        }
        if (_pending_buf != nullptr) {
            _pending_buf->append(*buf);
            buf->clear();
        } else {
            _pending_buf = new butil::IOBuf;
            _pending_buf->swap(*buf);
        }
        if (!fm.has_continuation()) {
            butil::IOBuf* tmp = _pending_buf;
            _pending_buf = nullptr;
            int rc = bthread::execution_queue_execute(_consumer_queue, tmp);
            if (rc != 0) {
                // The stream may be closed concurrently, which stops the
                // consumer queue before this frame is pushed.
                delete tmp;
                Close(rc, "Fail to push into channel");
            }
        }
        break;
    case FRAME_TYPE_RST:
        RPC_VLOG << "stream=" << id() << " received rst frame";
        Close(ECONNRESET, "Received RST frame");
        break;
    case FRAME_TYPE_CLOSE:
        RPC_VLOG << "stream=" << id() << " received close frame";
        // TODO:: See the comments in Consume
        Close(0, "Received CLOSE frame");
        break;
    case FRAME_TYPE_UNKNOWN:
        RPC_VLOG << "Received unknown frame";
        return -1;
    }
    return 0;
}

class MessageBatcher {
public:
    MessageBatcher(butil::IOBuf* storage[], size_t cap, Stream* s) 
        : _storage(storage)
        , _cap(cap)
        , _size(0)
        , _total_length(0)
        , _s(s)
    {}
    ~MessageBatcher() { flush(); }
    void flush() {
        if (_size > 0 && _s->_options.handler != nullptr) {
            _s->_options.handler->on_received_messages(
                    _s->id(), _storage, _size);
        }
        for (size_t i = 0; i < _size; ++i) {
            delete _storage[i];
        }
        _size = 0;
    }
    void push(butil::IOBuf* buf) {
        if (_size == _cap) {
            flush();
        }
        _storage[_size++] = buf;
        _total_length += buf->length();

    }
    size_t total_length() const { return _total_length; }
private:
    butil::IOBuf** _storage;
    size_t _cap;
    size_t _size;
    size_t _total_length;
    Stream* _s;
};

int Stream::Consume(void *meta, bthread::TaskIterator<butil::IOBuf*>& iter) {
    Stream* s = (Stream*)meta;
    s->StopIdleTimer();
    if (iter.is_queue_stopped()) {
        // The consumer queue is stopped (the stream was SetFailed). Fire the
        // user callbacks, then release the reference held by the queue (which
        // was added in OnCreated). This may recycle the instance via
        // BeforeRecycled(), so do not touch `s' afterwards.
        int error_code;
        std::string error_text;
        {
            BAIDU_SCOPED_LOCK(s->_connect_mutex);
            error_code = s->_error_code;
            error_text = s->_error_text;
        }
        const uint64_t call_id =
            s->_rpc_call_id.load(butil::memory_order_acquire);
        if (s->_parse_rpc_response && call_id != 0) {
            // The stream closed before its RPC response was processed. Fail
            // the RPC waiting for it instead of letting it wait for timeout.
            const std::string reason = error_text.empty() ?
                "Stream closed before rpc response" : error_text;
            const bthread_id_t id = { call_id };
            bthread_id_error2(id, error_code != 0 ? error_code : EPROTO,
                              reason);
        }
        if (s->_options.handler != nullptr) {
            if (error_code != 0) {
                // The stream is closed abnormally.
                s->_options.handler->on_failed(s->id(), error_code, error_text);
            }
            s->_options.handler->on_closed(s->id());
        }
        DereferenceVersionedRefWithId(s);
        return 0;
    }

    DEFINE_SMALL_ARRAY(butil::IOBuf*, buf_list, s->_options.messages_in_batch, 256);
    MessageBatcher mb(buf_list, s->_options.messages_in_batch, s);
    bool has_timeout_task = false;
    for (; iter; ++iter) {
        butil::IOBuf* t = *iter;
        if (t == START_IDLE_TIMER_TASK) {
            continue;
        }
        if (t == TIMEOUT_TASK) {
            has_timeout_task = true;
        } else if (s->_parse_rpc_response) {
            s->_parse_rpc_response = false;
            s->HandleRpcResponse(t);
        } else if (s->_rpc_response_failed) {
            // The RPC response failed to parse and the stream is closed.
            delete t;
        } else {
            mb.push(t);
        }
    }
    if (s->_rpc_response_failed) {
        return 0;
    }
    if (s->_options.handler != nullptr) {
        if (has_timeout_task && mb.total_length() == 0) {
            s->_options.handler->on_idle_timeout(s->id());
        }
    }
    mb.flush();

    auto total_length = mb.total_length();
    if (total_length > 0) {
        if (s->_connected.load(butil::memory_order_acquire)) {
            if (s->_remote_settings.need_feedback()) {
                s->_local_consumed += total_length;
                s->SendFeedback(s->_local_consumed);
            }
        } else {
            // Either side of a batch RPC can consume DATA before SetConnected.
            s->_local_consumed =
                s->_atomic_local_consumed.fetch_add(
                    total_length, butil::memory_order_seq_cst) + total_length;
            if (s->_connected.load(butil::memory_order_seq_cst) &&
                s->_remote_settings.need_feedback()) {
                s->SendFeedback(s->_local_consumed);
            }
        }
    }

    s->StartIdleTimer();
    return 0;
}

void Stream::SendFeedback(int64_t _consumed_bytes) {
    StreamFrameMeta fm;
    fm.set_frame_type(FRAME_TYPE_FEEDBACK);
    fm.set_stream_id(_remote_settings.stream_id());
    fm.set_source_stream_id(id());
    fm.mutable_feedback()->set_consumed_size(_consumed_bytes);
    butil::IOBuf out;
    policy::PackStreamMessage(&out, fm, nullptr);
    WriteToHostSocket(&out);
}

int Stream::SetHostSocket(Socket* host_socket) {
    BAIDU_SCOPED_LOCK(_connect_mutex);
    if (Failed()) {
        return -1;
    }
    if (_host_socket != nullptr) {
        return _host_socket->id() == host_socket->id() ? 0 : -1;
    }

    SocketUniquePtr ptr;
    host_socket->ReAddress(&ptr);
    if (ptr->AddStream(id()) != 0) {
        // The host socket can fail while the stream is being established.
        return -1;
    }

    _host_socket = ptr.release();
    return 0;
}

void Stream::FillSettings(StreamSettings *settings) {
    settings->set_stream_id(id());
    settings->set_need_feedback(_need_feedback);
    settings->set_writable(_options.handler != nullptr);
}

void OnIdleTimeout(void *arg) {
    bthread::ExecutionQueueId<butil::IOBuf*> q = { (uint64_t)arg };
    bthread::execution_queue_execute(q, (butil::IOBuf*)TIMEOUT_TASK);
}

void Stream::StartIdleTimer() {
    if (_options.idle_timeout_ms < 0 || Failed() ||
        (_server_accepted_stream && !_connected.load(butil::memory_order_acquire))) {
        return;
    }
    _start_idle_timer_us = butil::gettimeofday_us();
    timespec due_time = butil::microseconds_to_timespec(
            _start_idle_timer_us + _options.idle_timeout_ms * 1000);
    const int rc = bthread_timer_add(&_idle_timer, due_time, OnIdleTimeout,
                                     (void*)(_consumer_queue.value));
    LOG_IF(WARNING, rc != 0) << "Fail to add timer";
}

void Stream::StopIdleTimer() {
    if (_options.idle_timeout_ms < 0) {
        return;
    }
    if (_idle_timer != 0) {
        bthread_timer_del(_idle_timer);
        _idle_timer = 0;
    }
}

void Stream::CloseV(int error_code, const char* reason_fmt, va_list ap) {
    if (Failed()) {
        return;
    }

    std::string error_text;
    butil::string_vappendf(&error_text, reason_fmt, ap);
    VersionedRefWithId<Stream>::SetFailed(error_code, error_text);
}

void Stream::Close(int error_code, const char* reason_fmt, ...) {
    va_list ap;
    va_start(ap, reason_fmt);
    CloseV(error_code, reason_fmt, ap);
    va_end(ap);
}

int Stream::SetFailedV(StreamId id, int error_code,
                       const char* reason_fmt, va_list ap) {
    StreamUniquePtr stream_ptr;
    if (AddressFailedAsWell(id, &stream_ptr) == -1) {
        // Don't care recycled stream.
        return 0;
    }
    stream_ptr->CloseV(error_code, reason_fmt, ap);
    return 0;
}

int Stream::SetFailed(StreamId id, int error_code, const char* reason_fmt, ...) {
    va_list ap;
    va_start(ap, reason_fmt);
    int rc = SetFailedV(id, error_code, reason_fmt, ap);
    va_end(ap);
    return rc;
}

int Stream::SetFailed(const StreamIds& ids, int error_code, const char* reason_fmt, ...) {
    va_list ap;
    va_start(ap, reason_fmt);
    for (auto id : ids) {
        va_list ap_copy;
        va_copy(ap_copy, ap);
        SetFailedV(id, error_code, reason_fmt, ap_copy);
        va_end(ap_copy);
    }
    va_end(ap);
    return 0;
}

void Stream::HandleRpcResponse(butil::IOBuf* response_buffer) {
    std::unique_ptr<butil::IOBuf> buf_guard(response_buffer);
    bool already_connected = false;
    {
        BAIDU_SCOPED_LOCK(_connect_mutex);
        already_connected = _remote_settings.IsInitialized();
    }
    if (already_connected) {
        // The response already established this stream; fail the frame.
        FailRpcResponse(EPROTO, "Rpc response is received on a connected stream");
        return;
    }
    CHECK(_host_socket != nullptr);
    ParseResult pr = policy::ParseRpcMessage(response_buffer, _host_socket, true, nullptr);
    if (!pr.is_ok()) {
        if (pr.error() == PARSE_ERROR_NO_RESOURCE) {
            FailRpcResponse(ENOMEM, "No resource for rpc response message");
        } else {
            FailRpcResponse(EPROTO, "Fail to parse rpc response message");
        }
        return;
    }
    InputMessageBase* msg = pr.message();
    if (msg == nullptr) {
        FailRpcResponse(ENOMEM, "Message is NULL");
        return;
    }
    // ParseRpcMessage() only validates the envelope. Validate the meta here
    // so that a malformed meta fails the stream and the RPC instead of being
    // silently dropped in ProcessRpcResponse().
    policy::RpcMeta meta;
    if (!ParsePbFromIOBuf(
            &meta, static_cast<policy::MostCommonMessage*>(msg)->meta)) {
        msg->Destroy();
        FailRpcResponse(EPROTO, "Fail to parse rpc response message");
        return;
    }
    const uint64_t call_id = _rpc_call_id.load(butil::memory_order_acquire);
    if (call_id == 0 || !meta.has_correlation_id() ||
        static_cast<uint64_t>(meta.correlation_id()) != call_id) {
        msg->Destroy();
        FailRpcResponse(EPROTO, "Unmatched correlation id in rpc response");
        return;
    }
    _host_socket->PostponeEOF();
    _host_socket->ReAddress(&msg->_socket);
    msg->_received_us = butil::gettimeofday_us(); 
    msg->_base_real_us = butil::gettimeofday_us();
    msg->_arg = nullptr; // ProcessStreamRpcResponse() don't need arg
    policy::ProcessStreamRpcResponse(msg);
    bool established = false;
    {
        BAIDU_SCOPED_LOCK(_connect_mutex);
        established = _remote_settings.IsInitialized() &&
                      (_connected.load(butil::memory_order_relaxed) ||
                       _error_code == 0);
    }
    if (!established) {
        // The RPC response did not establish the stream, e.g. the RPC failed
        // or the response was dropped. Discard frames queued behind it without
        // overwriting the error recorded on the stream.
        _rpc_response_failed = true;
    }
}

void Stream::FailRpcResponse(int error_code, const char* reason) {
    _rpc_response_failed = true;
    // Capture the call id before Close(): SetFailed() may recycle this stream.
    const uint64_t call_id = _rpc_call_id.load(butil::memory_order_acquire);
    Close(error_code, "%s", reason);
    if (call_id != 0) {
        // Fail the RPC waiting for the response so that it ends immediately
        // instead of hanging or waiting for timeout.
        const bthread_id_t id = { call_id };
        bthread_id_error2(id, error_code, reason);
    }
}

int StreamWrite(StreamId stream_id, const butil::IOBuf& message,
                const StreamWriteOptions* options) {
    StreamUniquePtr stream_ptr;
    if (Stream::Address(stream_id, &stream_ptr) != 0) {
        return EINVAL;
    }
    Stream* s = stream_ptr.get();
    const int rc = s->AppendIfNotFull(message, options);
    if (rc == 0) {
        return 0;
    }
    return (rc == 1) ? EAGAIN : errno;
}

void StreamWait(StreamId stream_id, const timespec *due_time,
                void (*on_writable)(StreamId, void*, int), void *arg) {
    StreamUniquePtr stream_ptr;
    if (Stream::Address(stream_id, &stream_ptr) != 0) {
        Stream::WritableMeta* wm = new Stream::WritableMeta;
        wm->id = stream_id;
        wm->arg= arg;
        wm->has_timer = false;
        wm->on_writable = on_writable;
        wm->error_code = EINVAL;
        const bthread_attr_t* attr =
            FLAGS_usercode_in_pthread ? &BTHREAD_ATTR_PTHREAD
            : &BTHREAD_ATTR_NORMAL;
        bthread_t tid;
        if (bthread_start_background(&tid, attr, Stream::RunOnWritable, wm) != 0) {
            PLOG(FATAL) << "Fail to start bthread";
            Stream::RunOnWritable(wm);
        }
        return;
    }
    Stream* s = stream_ptr.get();
    return s->Wait(on_writable, arg, due_time);
}

int StreamWait(StreamId stream_id, const timespec* due_time) {
    StreamUniquePtr stream_ptr;
    if (Stream::Address(stream_id, &stream_ptr) != 0) {
        return EINVAL;
    }
    Stream* s = stream_ptr.get();
    return s->Wait(due_time);
}

int StreamClose(StreamId stream_id) {
    return Stream::SetFailed(stream_id, 0, "Local close");
}

int StreamCreate(StreamId *request_stream, Controller &cntl,
                 const StreamOptions* options) {
    if (request_stream == nullptr) {
        LOG(ERROR) << "request_stream is NULL";
        return -1;
    }
    StreamIds request_streams;
    const int rc = StreamCreate(request_streams, 1, cntl, options);
    if (rc != 0) {
        return rc;
    }
    *request_stream = request_streams[0];
    return 0;
}

int StreamCreate(StreamIds& request_streams, int request_stream_size, Controller & cntl,
                 const StreamOptions* options) {
    if (!cntl._request_streams.empty()) {
        LOG(ERROR) << "Can't create request stream more than once";
        return -1;
    }
    if (!request_streams.empty()) {
        LOG(ERROR) << "request_streams should be empty";
        return -1;
    }
    StreamOptions opt;
    if (options != nullptr) {
        opt = *options;
    }
    for (auto i = 0; i < request_stream_size; ++i) {
        StreamId stream_id;
        bool parse_rpc_response = (i == 0); // Only the first stream need parse rpc
        if (Stream::Create(opt, nullptr, &stream_id, parse_rpc_response) != 0) {
            // Close already created streams
            Stream::SetFailed(request_streams, 0 , "Fail to create stream at %d index", i);
            LOG(ERROR) << "Fail to create stream";
            return -1;
        }
        cntl._request_streams.push_back(stream_id);
        request_streams.push_back(stream_id);
    }
    return 0;
}

int StreamAccept(StreamId* response_stream, Controller &cntl,
                 const StreamOptions* options) {
    if (response_stream == nullptr) {
        LOG(ERROR) << "response_stream is NULL";
        return -1;
    }
    StreamIds response_streams;
    int res = StreamAccept(response_streams, cntl, options);
    if(res != 0) {
        return res;
    }
    if(response_streams.size() != 1) {
        Stream::SetFailed(response_streams, EINVAL,
                          "misusing StreamAccept for single stream to accept multiple streams");
        cntl._response_streams.clear();
        LOG(ERROR) << "misusing StreamAccept for single stream to accept multiple streams";
        return -1;
    }
    *response_stream = response_streams[0];
    return 0;
}

int StreamAccept(StreamIds& response_streams, Controller& cntl,
                 const StreamOptions* options) {
    if (!cntl._response_streams.empty()) {
        LOG(ERROR) << "Can't create response stream more than once";
        return -1;
    }

    if (!response_streams.empty()) {
        LOG(ERROR) << "response_streams should be empty";
        return -1;
    }
    if (!cntl.has_remote_stream()) {
        LOG(ERROR) << "No stream along with this request";
        return -1;
    }
    const int64_t stream_count = static_cast<int64_t>(
        cntl._remote_stream_settings->extra_stream_ids_size()) + 1;
    if (stream_count > FLAGS_stream_max_streams_per_request) {
        cntl.SetFailed(EREQUEST,
                       "Reject %" PRId64 " streams in one request, exceeding "
                       "-stream_max_streams_per_request=%" PRId64,
                       stream_count,
                       static_cast<int64_t>(
                           FLAGS_stream_max_streams_per_request));
        LOG(ERROR) << "Reject " << stream_count
                   << " streams in one request, exceeding "
                      "-stream_max_streams_per_request="
                   << FLAGS_stream_max_streams_per_request;
        return -1;
    }
    StreamOptions opt;
    if (options != nullptr) {
        opt = *options;
    }
    StreamId stream_id;
    if (Stream::Create(opt, cntl._remote_stream_settings, &stream_id, false) != 0) {
        Stream::SetFailed(response_streams, 0, "Fail to accept stream");
        LOG(ERROR) << "Fail to accept stream";
        return -1;
    }

    cntl._response_streams.push_back(stream_id);
    response_streams.push_back(stream_id);
    if(!cntl._remote_stream_settings->extra_stream_ids().empty()) {
        StreamSettings stream_remote_settings;
        stream_remote_settings.MergeFrom(*cntl._remote_stream_settings);
        //Only the first stream needs extra_stream_ids settings
        stream_remote_settings.clear_extra_stream_ids();
        for (auto i = 0; i < cntl._remote_stream_settings->extra_stream_ids_size(); ++i) {
            stream_remote_settings.set_stream_id(cntl._remote_stream_settings->extra_stream_ids()[i]);
            StreamId extra_stream_id;
            if (Stream::Create(opt, &stream_remote_settings, &extra_stream_id, false) != 0) {
                Stream::SetFailed(response_streams, 0, "Fail to accept stream at %d index", i);
                cntl._response_streams.clear();
                response_streams.clear();
                LOG(ERROR) << "Fail to accept stream";
                return -1;
            }
            cntl._response_streams.push_back(extra_stream_id);
            response_streams.push_back(extra_stream_id);
        }
    }

    return 0;
}

} // namespace brpc
