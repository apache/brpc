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

#include <stdlib.h>                                  // `abort`, `atexit`
#include <memory>
#include <mutex>
#include <new>
#include <gflags/gflags.h>
#include "butil/compat.h"
#include "butil/fd_utility.h"                         // make_close_on_exec
#include "butil/logging.h"                            // LOG
#include "butil/scoped_lock.h"                        // BAIDU_SCOPED_LOCK
#include "butil/third_party/murmurhash3/murmurhash3.h"// fmix32
#include "bvar/latency_recorder.h"                    // bvar::LatencyRecorder
#include "bthread/bthread.h"                          // bthread_start_background
#include "bthread/countdown_event.h"
#include "bthread/mutex.h"                              // bthread::Mutex
#include "bthread/task_control.h"
#include "bthread/task_group.h"                        // TaskGroup::address_meta
#include "brpc/event_dispatcher.h"

DECLARE_int32(task_group_ntags);

DECLARE_int32(event_dispatcher_num);

namespace brpc {
DEFINE_bool(event_dispatcher_edisp_unsched, false,
            "Enqueue transport input processing without an urgent bthread switch");
DEFINE_bool(event_dispatcher_use_polling, false,
            "Busy poll epoll/kqueue in global event dispatchers. Startup only; "
            "urgent/background input scheduling remains independent.");

DEFINE_bool(usercode_in_pthread, false, 
            "Call user's callback in pthreads, use bthreads otherwise");
DEFINE_bool(usercode_in_coroutine, false,
            "User's callback are run in coroutine, no bthread or pthread blocking call");

#if defined(UNIT_TEST)
decltype(&bthread_start_background) g_start_event_dispatcher_for_test =
    bthread_start_background;
void (*g_prepare_polling_command_for_test)() = nullptr;
#endif

static EventDispatcher* g_edisp = nullptr;
static bvar::LatencyRecorder* g_edisp_read_lantency = nullptr;
static bvar::LatencyRecorder* g_edisp_write_lantency = nullptr;
static pthread_once_t g_edisp_metrics_once = PTHREAD_ONCE_INIT;
static pthread_once_t g_edisp_once = PTHREAD_ONCE_INIT;
static std::atomic<bool> g_edisp_initialized{false};
static int g_edisp_ntags = 0;
static int g_edisp_num = 0;
static bool g_edisp_use_polling = false;

struct EventDispatcherPollingCommand {
#if defined(UNIT_TEST)
    EventDispatcherPollingCommand() {
        if (g_prepare_polling_command_for_test) {
            g_prepare_polling_command_for_test();
        }
    }
#endif
    EventDispatcherPollingState* state = nullptr;
    int rc = 0;
    bthread::CountdownEvent done;
};

struct EventDispatcherPollingState {
    EventDispatcherPollingState(const PollingCallbacks& cb, uint64_t id, int n)
        : callbacks(cb)
        , id(id)
        , detach_commands(std::make_unique<EventDispatcherPollingCommand[]>(n)) {}
    const PollingCallbacks callbacks;
    const uint64_t id;
    // Kept with the registration so neither rollback nor unregister has to
    // allocate an acknowledgement after a shard starts using the callbacks.
    std::unique_ptr<EventDispatcherPollingCommand[]> detach_commands;
};

struct EventDispatcherPollingGroup {
    // Registration may suspend its caller while dispatchers acknowledge. A
    // pthread mutex held across this wait could deadlock the worker pool.
    bthread::Mutex mutex;
    uint64_t next_id = 0;
    std::unique_ptr<EventDispatcherPollingState> state;
};
static EventDispatcherPollingGroup* g_polling_groups = nullptr;

static void InitializeDispatcherMetrics() {
    g_edisp_read_lantency = new bvar::LatencyRecorder("event_dispatcher_read");
    g_edisp_write_lantency = new bvar::LatencyRecorder("event_dispatcher_write");
}

int EventDispatcher::Start(const bthread_attr_t* thread_attr) {
    RELEASE_ASSERT_VERBOSE(!bthread::IsInWorkerStartHook(),
                           "Cannot start an event dispatcher from a worker startup hook");
    std::lock_guard<butil::Mutex> lock(_startup_mutex);
    const bthread_t running_tid = _tid.load(std::memory_order_relaxed);
    if (running_tid != INVALID_BTHREAD) {
        LOG(FATAL) << "Already started this dispatcher(" << this
                   << ") in bthread=" << running_tid;
        return -1;
    }
    if (_event_dispatcher_fd < 0) {
        LOG(FATAL) << "EventDispatcher fd setup failed";
        return -1;
    }

    // A standalone dispatcher may receive FD events without ever initializing
    // the global dispatchers. Both kinds report to the same process metrics.
    pthread_once(&g_edisp_metrics_once, InitializeDispatcherMetrics);
    if (thread_attr) {
        _thread_attr = *thread_attr;
    }
    // NEVER_QUIT and GLOBAL_PRIORITY belong to the dispatcher, not to the
    // bthreads spawned to process its events. Keep the caller's stack type.
    bthread_attr_t dispatcher_attr =
        _thread_attr | BTHREAD_NEVER_QUIT | BTHREAD_GLOBAL_PRIORITY;
    // Do not run a span hook under the pthread mutex or batch the runner's
    // notification. Leave the attributes of user event callbacks unchanged.
    dispatcher_attr.flags &= ~(BTHREAD_INHERIT_SPAN | BTHREAD_NOSIGNAL);
    bthread_attr_set_name(&dispatcher_attr, "EventDispatcher::RunThis");
    bthread_t tid = INVALID_BTHREAD;
    int rc;
    try {
#if defined(UNIT_TEST)
        rc = g_start_event_dispatcher_for_test(
#else
        rc = bthread_start_background(
#endif
            &tid, &dispatcher_attr, RunThis, this);
    } catch (...) {
        // A tid is assigned before enqueueing, but worker growth can throw
        // after enqueueing. Neither publishing the tid nor unwinding the
        // dispatcher is safe when we cannot tell which side failed.
        RELEASE_ASSERT_VERBOSE(tid == INVALID_BTHREAD,
                               "Cannot recover from interrupted dispatcher submission");
        throw;
    }
    if (rc != 0) {
        LOG(FATAL) << "Fail to create event dispatcher bthread: " << berror(rc);
        return -1;
    }
    _tid.store(tid, std::memory_order_release);
    return 0;
}

void* EventDispatcher::RunThis(void* arg) {
    auto* dispatcher = static_cast<EventDispatcher*>(arg);
    {
        // The new bthread can run before bthread_start_background returns.
        // Do not deliver events (which may trigger Join) until Start publishes
        // the tid.
        std::lock_guard<butil::Mutex> lock(dispatcher->_startup_mutex);
    }
#if defined(OS_LINUX)
    if (dispatcher->_priority_index >= 0) {
        bthread::TaskMeta* meta =
            bthread::TaskGroup::address_meta(bthread_self());
        meta->priority_index = dispatcher->_priority_index;
    }
#endif
    dispatcher->Run();
    return nullptr;
}

bool EventDispatcher::Running() const {
    return !_stop.load(std::memory_order_relaxed) &&
           _event_dispatcher_fd >= 0 &&
           _tid.load(std::memory_order_acquire) != INVALID_BTHREAD;
}

void EventDispatcher::Join() {
    if (bthread::IsInWorkerStartHook()) {
        // Start() can hold this lock while waiting for the hook to return.
        // An invalid tid alone does not rule out a Start() in progress.
        std::unique_lock<butil::Mutex> lock(_startup_mutex, std::try_to_lock);
        RELEASE_ASSERT_VERBOSE(lock.owns_lock() &&
                               _tid.load(std::memory_order_acquire) == INVALID_BTHREAD,
                               "Cannot join an event dispatcher from a worker startup hook");
        return;
    }
    bthread_t tid;
    {
        std::lock_guard<butil::Mutex> lock(_startup_mutex);
        tid = _tid.load(std::memory_order_acquire);
    }
    if (tid == INVALID_BTHREAD) {
        return;
    }
    const int rc = bthread_join(tid, nullptr);
    if (rc != 0) {
        LOG(ERROR) << "Fail to join event dispatcher bthread=" << tid
                   << ": " << berror(rc);
        return;
    }
    _tid.compare_exchange_strong(tid, INVALID_BTHREAD);
}

bool EventDispatcher::IsDispatcherThread() const {
    const bthread_t tid = _tid.load(std::memory_order_acquire);
    return tid != INVALID_BTHREAD && bthread_self() == tid;
}

int EventDispatcher::SetPollingCallbacks(
    EventDispatcherPollingCommand& command) noexcept {
    const auto* state = command.state;
    {
        BAIDU_SCOPED_LOCK(_polling_command_mutex);
        if (!_use_polling) {
            return state ? EPERM : 0;
        }
        // There is no dispatcher thread to acknowledge commands after it
        // finishes or is joined.
        if (_polling_finished ||
            _tid.load(std::memory_order_acquire) == INVALID_BTHREAD) {
            return state ? ESHUTDOWN : 0;
        }
        if (state && _stop.load(std::memory_order_acquire)) {
            return ESHUTDOWN;
        }
        RELEASE_ASSERT(_polling_command.load(std::memory_order_relaxed) == nullptr);
        _polling_command.store(&command, std::memory_order_release);
    }
    // Only polling dispatchers accept commands, so no wakeup syscall is needed.
    const int rc = command.done.wait();
    // Returning without an acknowledgement could free an in-flight command.
    RELEASE_ASSERT_VERBOSE(rc == 0, "Failed to wait for polling command: %d", rc);
    return command.rc;
}

void EventDispatcher::ReleasePollingCallbacks() {
    if (_polling_state) {
        if (_polling_state->callbacks.release_fn) {
            _polling_state->callbacks.release_fn(_polling_context);
        }
        _polling_state = nullptr;
        _polling_context.user_data = nullptr;
    }
}

void EventDispatcher::ProcessPollingCommand() {
    // Run() only probes the pointer with a relaxed load. Acquire the command
    // published by SetPollingCallbacks() before accessing its contents.
    EventDispatcherPollingCommand* command =
        _polling_command.exchange(nullptr, std::memory_order_acquire);
    if (!command) {
        return;
    }
    ReleasePollingCallbacks();
    if (command->state) {
        if (_stop.load(std::memory_order_acquire)) {
            command->rc = ESHUTDOWN;
        } else {
            _polling_state = command->state;
            _polling_context.tag = bthread_self_tag();
            _polling_context.dispatcher_index = _priority_index;
            if (_polling_state->callbacks.init_fn) {
                command->rc =
                    _polling_state->callbacks.init_fn(_polling_context);
                if (command->rc != 0) {
                    if (command->rc < 0) {
                        command->rc = EINVAL;
                    }
                    ReleasePollingCallbacks();
                }
            }
        }
    }
    // signal() may resume the caller, which destroys the stack command.
    command->done.signal();
}

void EventDispatcher::RunPollingCallback() {
    if (_polling_state && !_stop.load(std::memory_order_acquire)) {
        _polling_state->callbacks.poll_fn(_polling_context);
    }
}

void EventDispatcher::FinishPolling() {
    // Release first: a concurrent unregister must not return while release_fn
    // still uses the registration. Then reject/acknowledge pending commands.
    ReleasePollingCallbacks();
    EventDispatcherPollingCommand* command;
    {
        BAIDU_SCOPED_LOCK(_polling_command_mutex);
        _polling_finished = true;
        command = _polling_command.exchange(nullptr, std::memory_order_acquire);
        if (command) {
            command->rc = command->state ? ESHUTDOWN : 0;
        }
    }
    // Acknowledgement may switch bthreads; never hold a pthread mutex here.
    if (command) {
        command->done.signal();
    }
}

bool EventDispatcherUnsched() {
    return FLAGS_event_dispatcher_edisp_unsched;
}

static void StopAndJoinGlobalDispatchers() {
    for (int i = 0; i < g_edisp_ntags * g_edisp_num; ++i) {
        g_edisp[i].Stop();
    }
    for (int i = 0; i < g_edisp_ntags * g_edisp_num; ++i) {
        g_edisp[i].Join();
    }
}

void EventDispatcher::InitializeGlobalDispatchers() try {
    // All global shards share the same startup-only configuration.
    g_edisp_ntags = FLAGS_task_group_ntags;
    g_edisp_num = FLAGS_event_dispatcher_num;
    g_edisp_use_polling = FLAGS_event_dispatcher_use_polling;
    if (g_edisp_ntags <= 0 || g_edisp_num <= 0) {
        LOG(FATAL) << "Invalid dispatcher configuration: tags=" << g_edisp_ntags
                   << ", dispatchers per tag=" << g_edisp_num;
        abort();
    }
    // A dispatcher may switch bthreads through `bthread_start_urgent()`
    // while handling events. Waiting in `epoll_wait`/`kevent` blocks its worker
    // pthread. Busy polling also occupies a worker. Reserve one extra worker
    // per dispatcher to preserve the normal concurrency configured by
    // `ServerOptions.num_threads` or `-bthread_concurrency`.
    // Without reservations, `event_dispatcher_num >= num_threads` can leave
    // all workers blocked in dispatcher waits, preventing other work.
    for (int i = 0; i < g_edisp_ntags; ++i) {
        bthread_tag_t tag = (BTHREAD_TAG_DEFAULT + i) % g_edisp_ntags;
        const int rc = bthread_add_reserved_concurrency_by_tag(g_edisp_num, tag);
        if (rc != 0) {
            LOG(FATAL) << "Fail to reserve " << g_edisp_num
                       << " workers for event dispatchers of tag=" << tag
                       << ": " << berror(rc);
            abort();  // Starting without the reserved capacity can deadlock.
        }
    }
    g_edisp = new EventDispatcher[g_edisp_ntags * g_edisp_num];
    g_polling_groups = new EventDispatcherPollingGroup[g_edisp_ntags];
    for (int i = 0; i < g_edisp_ntags; ++i) {
        for (int j = 0; j < g_edisp_num; ++j) {
            bthread_attr_t attr =
                FLAGS_usercode_in_pthread ? BTHREAD_ATTR_PTHREAD : BTHREAD_ATTR_NORMAL;
            attr.tag = (BTHREAD_TAG_DEFAULT + i) % g_edisp_ntags;
            EventDispatcher& dispatcher = g_edisp[i * g_edisp_num + j];
            dispatcher._use_polling = g_edisp_use_polling;
            dispatcher.set_priority_index(j);
            if (dispatcher.Start(&attr) != 0) {
                // Do not let pthread_once complete with an unusable fd shard.
                LOG(FATAL) << "Fail to start global event dispatcher, tag="
                           << attr.tag << ", index=" << j;
                abort();  // FATAL logging may be configured not to terminate.
            }
        }
    }
    RELEASE_ASSERT_VERBOSE(atexit(StopAndJoinGlobalDispatchers) == 0,
                           "Fail to register global event dispatcher cleanup");
    // Publish the dispatcher and polling groups only after all starts succeed.
    // Keep this set during shutdown so existing registrations can be removed.
    g_edisp_initialized.store(true, std::memory_order_release);
} catch (...) {
    // Do not let pthread_once retry after some of the shards have started.
    LOG(FATAL) << "Exception during global event dispatcher startup";
    abort();
}

void StartGlobalEventDispatchers() {
    if (g_edisp_initialized.load(std::memory_order_acquire)) {
        return;
    }
    // The initializer may be waiting for this hook to return before it can
    // complete, so a startup hook must not enter pthread_once here.
    RELEASE_ASSERT_VERBOSE(
        !bthread::IsInWorkerStartHook(),
        "Cannot initialize global event dispatchers from a worker startup hook");
    pthread_once(&g_edisp_once, EventDispatcher::InitializeGlobalDispatchers);
}

EventDispatcher& GetGlobalEventDispatcher(int fd, bthread_tag_t tag) {
    StartGlobalEventDispatchers();
    if (g_edisp_ntags == 1 && g_edisp_num == 1) {
        return g_edisp[0];
    }
    int index = butil::fmix32(fd) % g_edisp_num;
    return g_edisp[tag * g_edisp_num + index];
}

static bool IsGlobalDispatcherThread() {
    for (int i = 0; i < g_edisp_ntags * g_edisp_num; ++i) {
        if (g_edisp[i].IsDispatcherThread()) {
            return true;
        }
    }
    return false;
}

static bool CheckPollingCallbackCaller() {
    // A worker in its startup hook cannot run dispatcher bthreads yet, even
    // when global startup has already submitted all of them.
    if (bthread::IsInWorkerStartHook()) {
        errno = EDEADLK;
        return false;
    }
    // Do not start dispatchers or wait for initialization here.
    if (!g_edisp_initialized.load(std::memory_order_acquire)) {
        errno = EAGAIN;
        return false;
    }
    if (IsGlobalDispatcherThread()) {
        errno = EDEADLK;
        return false;
    }
    return true;
}

int RegisterPollingCallbacksWithTag(bthread_tag_t tag,
                                   const PollingCallbacks& callbacks,
                                   PollingRegistration* registration) {
    if (!registration || !callbacks.poll_fn || tag < 0) {
        errno = EINVAL;
        return -1;
    }
    if (!CheckPollingCallbackCaller()) {
        return -1;
    }
    if (tag >= g_edisp_ntags) {
        errno = EINVAL;
        return -1;
    }
    if (!g_edisp_use_polling) {
        errno = EPERM;
        return -1;
    }
    EventDispatcherPollingGroup& group = g_polling_groups[tag];
    std::unique_lock<bthread::Mutex> lock(group.mutex);
    if (group.state) {
        lock.unlock();
        errno = EEXIST;
        return -1;
    }
    std::unique_ptr<EventDispatcherPollingCommand[]> attach_commands;
    std::unique_ptr<EventDispatcherPollingState> state;
    try {
        attach_commands = std::make_unique<EventDispatcherPollingCommand[]>(g_edisp_num);
        state = std::make_unique<EventDispatcherPollingState>(
            callbacks, group.next_id + 1, g_edisp_num);
    } catch (const std::bad_alloc&) {
        attach_commands.reset();
        lock.unlock();
        errno = ENOMEM;
        return -1;
    }
    ++group.next_id;
    EventDispatcher* dispatchers = g_edisp + tag * g_edisp_num;
    for (int i = 0; i < g_edisp_num; ++i) {
        attach_commands[i].state = state.get();
        const int rc = dispatchers[i].SetPollingCallbacks(attach_commands[i]);
        if (rc != 0) {
            for (int j = 0; j < i; ++j) {
                RELEASE_ASSERT(dispatchers[j].SetPollingCallbacks(
                    state->detach_commands[j]) == 0);
            }
            attach_commands.reset();
            state.reset();
            lock.unlock();
            errno = rc;
            return -1;
        }
    }
    registration->_tag = tag;
    registration->_id = state->id;
    group.state = std::move(state);
    return 0;
}

int UnregisterPollingCallbacks(PollingRegistration registration) {
    if (!registration._id || registration._tag < 0) {
        errno = EINVAL;
        return -1;
    }
    if (!CheckPollingCallbackCaller()) {
        return -1;
    }
    if (registration._tag >= g_edisp_ntags) {
        errno = EINVAL;
        return -1;
    }
    EventDispatcherPollingGroup& group = g_polling_groups[registration._tag];
    std::unique_lock<bthread::Mutex> lock(group.mutex);
    if (!group.state || group.state->id != registration._id) {
        lock.unlock();
        errno = ENOENT;
        return -1;
    }
    EventDispatcher* dispatchers =
        g_edisp + registration._tag * g_edisp_num;
    for (int i = 0; i < g_edisp_num; ++i) {
        RELEASE_ASSERT(dispatchers[i].SetPollingCallbacks(
            group.state->detach_commands[i]) == 0);
    }
    group.state.reset();
    return 0;
}

int IOEventData::OnCreated(const IOEventDataOptions& options) {
    if (!options.input_cb) {
        LOG(ERROR) << "Invalid input_cb=NULL";
        return -1;
    }
    if (!options.output_cb) {
        LOG(ERROR) << "Invalid output_cb=NULL";
        return -1;
    }

    _options = options;
    return 0;
}

void IOEventData::BeforeRecycled() {
    _options = { nullptr, nullptr, nullptr };
}

} // namespace brpc

#if defined(OS_LINUX)
    #include "brpc/event_dispatcher_epoll.cpp"
#elif defined(OS_MACOSX)
    #include "brpc/event_dispatcher_kqueue.cpp"
#else
    #error Not implemented
#endif
