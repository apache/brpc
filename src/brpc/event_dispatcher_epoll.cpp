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


#ifdef BRPC_SOCKET_HAS_EOF
#include "brpc/details/has_epollrdhup.h"
#endif

namespace brpc {

EventDispatcher::EventDispatcher()
    : _event_dispatcher_fd(-1)
    , _stop(false)
    , _tid(0)
    , _thread_attr(BTHREAD_ATTR_NORMAL) {
    _event_dispatcher_fd = epoll_create(1024 * 1024);
    if (_event_dispatcher_fd < 0) {
        PLOG(FATAL) << "Fail to create epoll";
        return;
    }
    CHECK_EQ(0, butil::make_close_on_exec(_event_dispatcher_fd));

    if (pipe(_wakeup_fds) != 0) {
        PLOG(FATAL) << "Fail to create pipe";
        close(_event_dispatcher_fd);
        _event_dispatcher_fd = -1;
    }
}

EventDispatcher::~EventDispatcher() {
    Stop();
    Join();
    if (_event_dispatcher_fd >= 0) {
        close(_event_dispatcher_fd);
        _event_dispatcher_fd = -1;
    }
    if (_wakeup_fds[0] >= 0) {
        close(_wakeup_fds[0]);
        close(_wakeup_fds[1]);
    }
}

int EventDispatcher::Start(const bthread_attr_t* thread_attr) {
    if (_tid != 0) {
        LOG(FATAL) << "Already started this dispatcher(" << this
                   << ") in bthread=" << _tid;
        return -1;
    }

    _use_polling = FLAGS_event_dispatcher_use_polling;
    if (_event_dispatcher_fd < 0) {
        LOG(FATAL) << "EventDispatcher fd setup failed";
        return -1;
    }

    // Set _thread_attr before creating epoll thread to make sure
    // everyting seems sane to the thread.
    if (thread_attr) {
        _thread_attr = *thread_attr;
    }

    //_thread_attr is used in StartInputEvent(), assign flag NEVER_QUIT to it will cause new bthread
    // that created by epoll_wait() never to quit.
    // Only event dispatcher thread has flag BTHREAD_GLOBAL_PRIORITY.
    bthread_attr_t epoll_thread_attr =
        _thread_attr | BTHREAD_NEVER_QUIT | BTHREAD_GLOBAL_PRIORITY;
    bthread_attr_set_name(&epoll_thread_attr, "EventDispatcher::RunThis");

    // Polling thread uses the same attr for consumer threads (NORMAL right
    // now). Previously, we used small stack (32KB) which may be overflowed
    // when the older comlog (e.g. 3.1.85) calls com_openlog_r(). Since this
    // is also a potential issue for consumer threads, using the same attr
    // should be a reasonable solution.
    bthread_t tid;
    int rc = bthread_start_background(&tid, &epoll_thread_attr, RunThis, this);
    if (rc) {
        LOG(FATAL) << "Fail to create epoll thread: " << berror(rc);
        return -1;
    }
    _tid.store(tid, std::memory_order_release);
    return 0;
}

bool EventDispatcher::Running() const {
    return !_stop.load(std::memory_order_relaxed) &&
           _event_dispatcher_fd >= 0 && _tid != 0;
}

void EventDispatcher::Stop() {
    _stop.store(true, std::memory_order_release);

    if (_event_dispatcher_fd >= 0) {
        epoll_event evt = { EPOLLOUT,  { nullptr } };
        epoll_ctl(_event_dispatcher_fd, EPOLL_CTL_ADD, _wakeup_fds[1], &evt);
    }
}

void EventDispatcher::Join() {
    const bthread_t tid = _tid.load(std::memory_order_acquire);
    if (tid) {
        bthread_join(tid, nullptr);
        _tid.store(0, std::memory_order_release);
    }
}

int EventDispatcher::RegisterEvent(IOEventDataId event_data_id,
                                   int fd, bool pollin) {
    if (_event_dispatcher_fd < 0) {
        errno = EINVAL;
        return -1;
    }

    epoll_event evt;
    evt.data.u64 = event_data_id;
    evt.events = EPOLLOUT | EPOLLET;
#ifdef BRPC_SOCKET_HAS_EOF
    evt.events |= has_epollrdhup;
#endif
    if (pollin) {
        evt.events |= EPOLLIN;
        if (epoll_ctl(_event_dispatcher_fd, EPOLL_CTL_MOD, fd, &evt) < 0) {
            // This fd has been removed from epoll via `RemoveConsumer',
            // in which case errno will be ENOENT
            return -1;
        }
    } else {
        if (epoll_ctl(_event_dispatcher_fd, EPOLL_CTL_ADD, fd, &evt) < 0) {
            return -1;
        }
    }
    return 0;
}

int EventDispatcher::UnregisterEvent(IOEventDataId event_data_id,
                                     int fd, bool pollin) {
    if (pollin) {
        epoll_event evt;
        evt.data.u64 = event_data_id;
        evt.events = EPOLLIN | EPOLLET;
#ifdef BRPC_SOCKET_HAS_EOF
        evt.events |= has_epollrdhup;
#endif
        return epoll_ctl(_event_dispatcher_fd, EPOLL_CTL_MOD, fd, &evt);
    } else {
        return epoll_ctl(_event_dispatcher_fd, EPOLL_CTL_DEL, fd, nullptr);
    }
    return -1;
}

int EventDispatcher::AddConsumer(IOEventDataId event_data_id, int fd) {
    if (_event_dispatcher_fd < 0) {
        errno = EINVAL;
        return -1;
    }
    epoll_event evt;
    evt.data.u64 = event_data_id;
    evt.events = EPOLLIN | EPOLLET;
#ifdef BRPC_SOCKET_HAS_EOF
    evt.events |= has_epollrdhup;
#endif
    return epoll_ctl(_event_dispatcher_fd, EPOLL_CTL_ADD, fd, &evt);
}

int EventDispatcher::RemoveConsumer(int fd) {
    if (fd < 0) {
        return -1;
    }
    // Removing the consumer from dispatcher before closing the fd because
    // if process was forked and the fd is not marked as close-on-exec,
    // closing does not set reference count of the fd to 0, thus does not
    // remove the fd from epoll. More badly, the fd will not be removable
    // from epoll again! If the fd was level-triggered and there's data left,
    // epoll_wait will keep returning events of the fd continuously, making
    // program abnormal.
    if (epoll_ctl(_event_dispatcher_fd, EPOLL_CTL_DEL, fd, nullptr) < 0) {
        PLOG(WARNING) << "Fail to remove fd=" << fd << " from epfd=" << _event_dispatcher_fd;
        return -1;
    }
    return 0;
}

void* EventDispatcher::RunThis(void* arg) {
    EventDispatcher* ed = (EventDispatcher*)arg;
    if (ed->_priority_index >= 0) {
        bthread::TaskMeta* meta =
            bthread::TaskGroup::address_meta(bthread_self());
        meta->priority_index = ed->_priority_index;
    }
    ed->Run();
    return nullptr;
}

void EventDispatcher::Run() {
    while (!_stop.load(std::memory_order_acquire)) {
        if (_use_polling && BAIDU_UNLIKELY(
                _polling_command.load(std::memory_order_relaxed) != nullptr)) {
            ProcessPollingCommand();
        }
        epoll_event e[32];
#ifdef BRPC_ADDITIONAL_EPOLL
        // Performance downgrades in examples.
        int n = epoll_wait(_event_dispatcher_fd, e, ARRAY_SIZE(e), 0);
        if (n == 0 && !_use_polling) {
            n = epoll_wait(_event_dispatcher_fd, e, ARRAY_SIZE(e), -1);
        }
#else
        const int n = epoll_wait(_event_dispatcher_fd, e, ARRAY_SIZE(e),
                                 _use_polling ? 0 : -1);
#endif
        if (_stop.load(std::memory_order_acquire)) {
            break;
        }
        if (n < 0) {
            if (EINTR == errno) {
                // We've checked _stop, no wake-up will be missed.
                continue;
            }
            PLOG(FATAL) << "Fail to epoll_wait epfd=" << _event_dispatcher_fd;
            break;
        }
        for (int i = 0; i < n; ++i) {
            if (e[i].events & (EPOLLIN | EPOLLERR | EPOLLHUP)
#ifdef BRPC_SOCKET_HAS_EOF
                || (e[i].events & has_epollrdhup)
#endif
                ) {
                int64_t start_us = butil::cpuwide_time_us();
                // We don't care about the return value.
                CallInputEventCallback(e[i].data.u64, e[i].events, _thread_attr);
                (*g_edisp_read_lantency) << (butil::cpuwide_time_us() - start_us);
            }
        }
        for (int i = 0; i < n; ++i) {
            if (e[i].events & (EPOLLOUT | EPOLLERR | EPOLLHUP)) {
                int64_t start_us = butil::cpuwide_time_us();
                // We don't care about the return value.
                CallOutputEventCallback(e[i].data.u64, e[i].events, _thread_attr);
                (*g_edisp_write_lantency) << (butil::cpuwide_time_us() - start_us);
            }
        }
        if (_use_polling) {
            RunPollingCallback();
        }
    }
    FinishPolling();
}

} // namespace brpc
