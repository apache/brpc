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

#include "brpc/urma/urma_exclusive_connection.h"

#if BRPC_WITH_URMA
#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <gflags/gflags.h>
#include "bthread/bthread.h"
#include "bthread/butex.h"
#include "bthread/condition_variable.h"
#include "bthread/mutex.h"
#include "bthread/timer_thread.h"
#include "bthread/unstable.h"
#include "butil/containers/mpsc_queue.h"
#include "butil/logging.h"
#include "butil/synchronization/lock.h"
#include "butil/time.h"
#include "brpc/socket.h"
#include "brpc/urma/urma_bonding.h"
#include "brpc/urma/urma_helper.h"
#include "urma_api.h"

DECLARE_int32(task_group_ntags);
namespace brpc {
namespace urma {
DECLARE_bool(urma_use_polling);
DECLARE_int32(urma_poller_num);
DECLARE_bool(urma_disable_bthread);
DECLARE_int32(urma_sq_size);
DECLARE_int32(urma_rq_size);
DECLARE_int32(urma_cqe_poll_once);
DECLARE_bool(urma_recv_zerocopy);
DECLARE_int32(urma_zerocopy_min_size);
DECLARE_int32(urma_prepared_jetty_cnt);
DECLARE_bool(urma_poller_yield);
static const size_t IOBUF_BLOCK_HEADER_LEN = sizeof(butil::IOBuf::Block);

// Buffers are retained along with the hardware if data work-queue teardown fails.
struct UrmaExclusiveResources {
    UrmaExclusiveResources* next = nullptr;
    urma_jfc_t* jfc = nullptr;
    urma_jfce_t* jfce = nullptr;
    urma_jfr_t* jfr = nullptr;
    urma_jetty_t* jetty = nullptr;
    urma_target_jetty_t* remote_jetty = nullptr;
    urma_target_seg_t* remote_seg = nullptr;
    std::vector<butil::IOBuf> retained_tx, retained_rx;
    // Set when a provider delete returns a non-retryable failure (e.g.,
    // URMA_FAIL) after consuming/freeing the handle. The cleared handle is
    // never deleted again, while this record stays isolated.
    bool permanently_failed = false;

    static bool IsRetryableDeleteStatus(urma_status_t status) {
        return status == URMA_EAGAIN ||
               status == static_cast<urma_status_t>(EBUSY);
    }

    void ReleaseBuffers() {
        std::vector<butil::IOBuf>().swap(retained_tx);
        std::vector<butil::IOBuf>().swap(retained_rx);
    }

    bool Release() {
        if (permanently_failed) {
            return false;
        }
#define RELEASE_URMA_OBJECT(member, operation)                                 \
    if (member) {                                                              \
        const urma_status_t status = operation(member);                        \
        if (status == URMA_SUCCESS) {                                          \
            member = nullptr;                                                  \
        } else if (IsRetryableDeleteStatus(status)) {                          \
            return false;                                                      \
        } else {                                                               \
            LOG(ERROR) << #operation " failed permanently with status="        \
                       << status << "; clearing consumed handle";              \
            member = nullptr;                                                  \
            permanently_failed = true;                                         \
            return false;                                                      \
        }                                                                      \
    }
        // Stop DMA work queues before releasing registered TX/RX buffers and
        // imported targets.
        RELEASE_URMA_OBJECT(jetty, urma_delete_jetty);
        RELEASE_URMA_OBJECT(jfr, urma_delete_jfr);
        // Both data work queues (Jetty/JFS and JFR) are destroyed; no DMA can
        // reference the connection's TX/RX buffers anymore, even if completion
        // resource teardown (JFC/JFCE) later fails.
        ReleaseBuffers();
        RELEASE_URMA_OBJECT(remote_jetty, urma_unimport_jetty);
        RELEASE_URMA_OBJECT(remote_seg, urma_unimport_seg);
        RELEASE_URMA_OBJECT(jfc, urma_delete_jfc);
        RELEASE_URMA_OBJECT(jfce, urma_delete_jfce);
#undef RELEASE_URMA_OBJECT
        return true;
    }
};

struct CqSidOp {
    enum OpType { ADD, REMOVE } type;
    SocketId sid;
};
struct BAIDU_CACHELINE_ALIGNMENT UrmaPoller {
    bthread_t tid = INVALID_BTHREAD;
    butil::atomic<bthread_t> active_tid{INVALID_BTHREAD};
    butil::MPSCQueue<CqSidOp, butil::ObjectPoolAllocator<CqSidOp>> op_queue;
    std::function<void()> callback, init_fn, release_fn;
};
struct BAIDU_CACHELINE_ALIGNMENT UrmaPollerGroup {
    UrmaPollerGroup()
        : pollers(FLAGS_urma_poller_num), running(false), started(false) {}
    std::vector<UrmaPoller> pollers;
    butil::atomic<bool> running;
    butil::atomic<bool> started;
};

static constexpr int64_t kInitialReclaimDelayUs = 10000;
static constexpr int64_t kMaxReclaimDelayUs = 1000000;
static constexpr int kMaxReclaimScheduleRetries = 8;

static bool RunningOnGlobalTimerThread() {
    bthread::TimerThread* tt = bthread::get_global_timer_thread();
    return tt != nullptr && pthread_equal(pthread_self(), tt->thread_id());
}

butil::atomic<int> g_fail_reclaim_timer_add{0};
butil::atomic<int> g_fail_reclaim_bthread_start{0};

int ReclaimTimerAdd(bthread_timer_t* id, timespec abstime,
                    void (*on_timer)(void*), void* arg) {
    int remaining = g_fail_reclaim_timer_add.load(butil::memory_order_relaxed);
    while (remaining > 0) {
        if (g_fail_reclaim_timer_add.compare_exchange_weak(
                remaining, remaining - 1, butil::memory_order_acq_rel)) {
            return ENOMEM;
        }
    }
    return bthread_timer_add(id, abstime, on_timer, arg);
}

int ReclaimStartBackground(bthread_t* tid, const bthread_attr_t* attr,
                           void* (*fn)(void*), void* arg) {
    int remaining =
        g_fail_reclaim_bthread_start.load(butil::memory_order_relaxed);
    while (remaining > 0) {
        if (g_fail_reclaim_bthread_start.compare_exchange_weak(
                remaining, remaining - 1, butil::memory_order_acq_rel)) {
            return ENOMEM;
        }
    }
    return bthread_start_background(tid, attr, fn, arg);
}

// Process-wide fallback reclaimer for retryable hardware records whose owning
// provider state has already been destroyed (e.g., a standalone provider
// destroyed before the last external connection handle is released).
// Uses the global TimerThread with exponential backoff and dispatches a
// short-lived one-shot bthread per pass so idle/backoff periods hold zero
// background bthreads and zero stacks.
class OrphanResourceReclaimer {
public:
    static OrphanResourceReclaimer* InstanceIfCreated() {
        return g_instance.load(butil::memory_order_acquire);
    }

    static OrphanResourceReclaimer* Instance() {
        auto* inst = g_instance.load(butil::memory_order_acquire);
        if (inst) {
            return inst;
        }
        static bthread::Mutex init_mutex;
        BAIDU_SCOPED_LOCK(init_mutex);
        inst = g_instance.load(butil::memory_order_relaxed);
        if (!inst) {
            inst = new OrphanResourceReclaimer();
            g_instance.store(inst, butil::memory_order_release);
        }
        return inst;
    }

    void Retire(UrmaExclusiveResources* resources) {
        if (!resources) {
            return;
        }
        // Never execute blocking hardware delete ioctls on the TimerThread.
        if (!RunningOnGlobalTimerThread() && resources->Release()) {
            delete resources;
            return;
        }
        bool should_schedule = false;
        {
            BAIDU_SCOPED_LOCK(_mutex);
            if (resources->permanently_failed) {
                _failed.push_back(resources);
                return;
            }
            _pending.push_back(resources);
            _delay_us = kInitialReclaimDelayUs;
            _schedule_failures = 0;
            should_schedule = !_draining && !_timer_armed && !_worker_active;
        }
        if (should_schedule) {
            Schedule();
        }
    }

    void RetainFailed(UrmaExclusiveResources* resources) {
        if (!resources) {
            return;
        }
        BAIDU_SCOPED_LOCK(_mutex);
        _failed.push_back(resources);
    }

    bool HasPending() {
        BAIDU_SCOPED_LOCK(_mutex);
        return !_pending.empty() || _worker_active;
    }

    bool HasFailed() {
        BAIDU_SCOPED_LOCK(_mutex);
        return !_failed.empty();
    }

    // Called during GlobalRelease() before tearing down g_context/g_pool.
    // Cancels any armed timer, waits for an in-flight pass, tries one final
    // synchronous drain, and re-arms backoff retries if records remain busy.
    bool DrainForGlobalRelease() {
        BAIDU_SCOPED_LOCK(_drain_mutex);
        bthread_timer_t timer_id = 0;
        {
            BAIDU_SCOPED_LOCK(_schedule_mutex);
            BAIDU_SCOPED_LOCK(_mutex);
            _draining = true;
            timer_id = _timer_id;
            _timer_armed = false;
            _timer_id = 0;
        }
        if (timer_id != 0) {
            bthread_timer_del(timer_id);
        }
        {
            std::unique_lock<bthread::Mutex> lock(_mutex);
            _idle_cv.notify_all();
            while (_worker_active) {
                _idle_cv.wait(lock);
            }
        }
        std::vector<UrmaExclusiveResources*> batch;
        {
            BAIDU_SCOPED_LOCK(_mutex);
            batch.swap(_pending);
        }
        std::vector<UrmaExclusiveResources*> retry_later;
        std::vector<UrmaExclusiveResources*> permanent;
        bool made_progress = false;
        for (UrmaExclusiveResources* resources : batch) {
            if (resources->Release()) {
                delete resources;
                made_progress = true;
            } else if (resources->permanently_failed) {
                permanent.push_back(resources);
            } else {
                retry_later.push_back(resources);
            }
        }
        bool need_reschedule = false;
        bool all_clean = false;
        {
            BAIDU_SCOPED_LOCK(_mutex);
            if (!retry_later.empty()) {
                _pending.insert(_pending.end(),
                                retry_later.begin(), retry_later.end());
            }
            if (!permanent.empty()) {
                _failed.insert(_failed.end(),
                               permanent.begin(), permanent.end());
            }
            if (!_pending.empty()) {
                _delay_us =
                    made_progress
                        ? kInitialReclaimDelayUs
                        : std::min(_delay_us * 2, kMaxReclaimDelayUs);
                _schedule_failures = 0;
                need_reschedule = true;
            }
            all_clean = _pending.empty() && _failed.empty();
            _draining = false;
        }
        if (need_reschedule) {
            Schedule();
        }
        return all_clean;
    }

private:
    static void OnTimer(void* arg) {
        auto* self = InstanceIfCreated();
        if (!self) {
            return;
        }
        const uintptr_t seq = reinterpret_cast<uintptr_t>(arg);
        {
            BAIDU_SCOPED_LOCK(self->_mutex);
            if (self->_timer_seq != seq) {
                return;
            }
            self->_timer_armed = false;
            self->_timer_id = 0;
            if (self->_draining || self->_pending.empty() ||
                self->_worker_active) {
                return;
            }
            self->_fallback_delay_us = 0;
            self->_worker_active = true;
        }
        bthread_t tid = INVALID_BTHREAD;
        bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
        bthread_attr_set_name(&attr, "UrmaOrphanReclaim");
        if (ReclaimStartBackground(&tid, &attr, RunOnce, self) != 0) {
            bool should_retry = false;
            int failures = 0;
            size_t pending_cnt = 0;
            {
                BAIDU_SCOPED_LOCK(self->_mutex);
                self->_worker_active = false;
                self->_idle_cv.notify_all();
                if (!self->_draining && !self->_pending.empty()) {
                    failures = ++self->_schedule_failures;
                    pending_cnt = self->_pending.size();
                    if (failures <= kMaxReclaimScheduleRetries) {
                        self->_delay_us =
                            std::min(self->_delay_us * 2, kMaxReclaimDelayUs);
                        should_retry = true;
                    }
                }
            }
            if (should_retry) {
                self->Schedule(/*allow_bthread_fallback=*/false);
            } else if (failures > kMaxReclaimScheduleRetries) {
                LOG(ERROR) << "Exhausted orphan URMA reclaim scheduling retries ("
                           << kMaxReclaimScheduleRetries << "); " << pending_cnt
                           << " resource(s) remain queued until next retirement "
                              "or GlobalRelease";
            }
        }
    }

    static void* RunOnce(void* arg) {
        auto* self = static_cast<OrphanResourceReclaimer*>(arg);
        {
            std::unique_lock<bthread::Mutex> lock(self->_mutex);
            const int64_t wait_us = self->_fallback_delay_us;
            self->_fallback_delay_us = 0;
            if (wait_us > 0) {
                const timespec duetime = butil::microseconds_from_now(wait_us);
                while (!self->_draining &&
                       self->_idle_cv.wait_until(lock, duetime) != ETIMEDOUT) {
                }
            } else {
                self->_schedule_failures = 0;
            }
        }
        std::vector<UrmaExclusiveResources*> batch;
        {
            BAIDU_SCOPED_LOCK(self->_mutex);
            if (self->_draining) {
                self->_worker_active = false;
                self->_idle_cv.notify_all();
                return nullptr;
            }
            batch.swap(self->_pending);
        }
        std::vector<UrmaExclusiveResources*> retry_later;
        std::vector<UrmaExclusiveResources*> permanent;
        bool made_progress = false;
        for (UrmaExclusiveResources* resources : batch) {
            if (resources->Release()) {
                delete resources;
                made_progress = true;
            } else if (resources->permanently_failed) {
                permanent.push_back(resources);
            } else {
                retry_later.push_back(resources);
            }
        }
        bool should_schedule = false;
        {
            BAIDU_SCOPED_LOCK(self->_mutex);
            if (!retry_later.empty()) {
                self->_pending.insert(self->_pending.end(),
                                      retry_later.begin(), retry_later.end());
            }
            if (!permanent.empty()) {
                self->_failed.insert(self->_failed.end(),
                                     permanent.begin(), permanent.end());
            }
            if (made_progress) {
                self->_schedule_failures = 0;
            }
            if (!self->_pending.empty() && !self->_draining) {
                self->_delay_us =
                    made_progress
                        ? kInitialReclaimDelayUs
                        : std::min(self->_delay_us * 2, kMaxReclaimDelayUs);
                should_schedule = true;
            }
            self->_worker_active = false;
            self->_idle_cv.notify_all();
        }
        if (should_schedule) {
            self->Schedule();
        }
        return nullptr;
    }

    bool StartFallbackWorkerLocked(int64_t wait_us) {
        _fallback_delay_us = wait_us;
        _worker_active = true;
        return true;
    }

    void Schedule(bool allow_bthread_fallback = true) {
        while (true) {
            bool timer_failed = false;
            int64_t delay_us = kInitialReclaimDelayUs;
            {
                BAIDU_SCOPED_LOCK(_schedule_mutex);
                uintptr_t seq = 0;
                {
                    BAIDU_SCOPED_LOCK(_mutex);
                    if (_draining || _pending.empty() || _timer_armed ||
                        _worker_active) {
                        return;
                    }
                    _timer_armed = true;
                    _timer_id = 0;
                    seq = ++_timer_seq;
                    delay_us = _delay_us;
                }
                bthread_timer_t timer_id = 0;
                const int rc = ReclaimTimerAdd(
                    &timer_id, butil::microseconds_from_now(delay_us), OnTimer,
                    reinterpret_cast<void*>(seq));
                if (rc != 0) {
                    BAIDU_SCOPED_LOCK(_mutex);
                    if (_timer_seq == seq) {
                        _timer_armed = false;
                    }
                    timer_failed = true;
                } else {
                    bool need_cancel = false;
                    {
                        BAIDU_SCOPED_LOCK(_mutex);
                        if (_timer_armed && _timer_seq == seq) {
                            if (_draining) {
                                _timer_armed = false;
                                need_cancel = true;
                            } else {
                                _timer_id = timer_id;
                            }
                        }
                    }
                    if (need_cancel) {
                        bthread_timer_del(timer_id);
                    }
                    return;
                }
            }
            if (!timer_failed) {
                return;
            }
            int failures = 0;
            size_t pending_cnt = 0;
            bool try_fallback = false;
            int64_t wait_us = delay_us;
            {
                BAIDU_SCOPED_LOCK(_mutex);
                if (_draining || _pending.empty() || _timer_armed ||
                    _worker_active) {
                    return;
                }
                failures = ++_schedule_failures;
                pending_cnt = _pending.size();
                if (failures > kMaxReclaimScheduleRetries) {
                    LOG(ERROR) << "Exhausted orphan URMA reclaim scheduling "
                                  "retries (" << kMaxReclaimScheduleRetries
                               << "); " << pending_cnt
                               << " resource(s) remain queued until next "
                                  "retirement or GlobalRelease";
                    return;
                }
                wait_us = _delay_us;
                _delay_us = std::min(_delay_us * 2, kMaxReclaimDelayUs);
                if (allow_bthread_fallback) {
                    try_fallback = StartFallbackWorkerLocked(wait_us);
                }
            }
            if (!try_fallback) {
                continue;
            }
            bthread_t tid = INVALID_BTHREAD;
            bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
            bthread_attr_set_name(&attr, "UrmaOrphanReclaim");
            if (ReclaimStartBackground(&tid, &attr, RunOnce, this) == 0) {
                return;
            }
            {
                BAIDU_SCOPED_LOCK(_mutex);
                _worker_active = false;
                _fallback_delay_us = 0;
                _idle_cv.notify_all();
            }
        }
    }

    static butil::atomic<OrphanResourceReclaimer*> g_instance;

    bthread::Mutex _drain_mutex;
    bthread::Mutex _schedule_mutex;
    bthread::Mutex _mutex;
    bthread::ConditionVariable _idle_cv;
    std::vector<UrmaExclusiveResources*> _pending;
    std::vector<UrmaExclusiveResources*> _failed;
    bool _timer_armed = false;
    bthread_timer_t _timer_id = 0;
    uintptr_t _timer_seq = 0;
    bool _worker_active = false;
    bool _draining = false;
    int64_t _delay_us = kInitialReclaimDelayUs;
    int64_t _fallback_delay_us = 0;
    int _schedule_failures = 0;
};

butil::atomic<OrphanResourceReclaimer*> OrphanResourceReclaimer::g_instance{
    nullptr};

struct UrmaExclusiveProviderState
    : public std::enable_shared_from_this<UrmaExclusiveProviderState> {
    struct ReclaimTimerArg {
        std::shared_ptr<UrmaExclusiveProviderState> state;
        uint64_t seq = 0;
    };

    bthread::Mutex mutex;
    // Serializes Initialize()/Prepare() against Shutdown(). Never held across
    // per-connection CreateConnection() hardware initialization.
    bthread::Mutex creation_mutex;
    bthread::Mutex shutdown_mutex;
    bthread::Mutex poller_mutex;
    bthread::Mutex reclaim_mutex;
    bthread::ConditionVariable reclaim_idle_cv;
    // weak_ptr::expired() becomes true before the destructor finishes.
    // Shutdown must also wait for native teardown/retirement to finish.
    butil::atomic<size_t> live_connections{0};
    butil::atomic<size_t> active_reclaims{0};
    UrmaConnectionCallbacks callbacks;
    butil::atomic<bool> initialized{false};
    butil::atomic<bool> stopping{false};
    UrmaExclusiveResources* prepared_resources = nullptr;
    int prepared_resource_count = 0;
    std::vector<UrmaPollerGroup> poller_groups;
    std::unordered_map<UrmaConnection*, std::weak_ptr<UrmaConnection>> connections;
    std::vector<UrmaExclusiveResources*> retired_resources;
    std::vector<UrmaExclusiveResources*> failed_resources;
    bool reclaim_timer_armed = false;
    bthread_timer_t reclaim_timer_id = 0;
    ReclaimTimerArg* reclaim_timer_arg = nullptr;
    uint64_t reclaim_timer_seq = 0;
    bool reclaim_worker_active = false;
    int64_t reclaim_delay_us = kInitialReclaimDelayUs;
    int64_t reclaim_fallback_delay_us = 0;
    int reclaim_schedule_failures = 0;

    ~UrmaExclusiveProviderState() {
        while (prepared_resources) {
            UrmaExclusiveResources* resources = prepared_resources;
            prepared_resources = resources->next;
            resources->next = nullptr;
            OrphanResourceReclaimer::Instance()->Retire(resources);
        }
        for (UrmaExclusiveResources* resources : retired_resources) {
            OrphanResourceReclaimer::Instance()->Retire(resources);
        }
        // Keep permanently failed records reachable until process exit so any
        // hardware object whose deletion failed permanently retains its
        // remaining pinned metadata/buffers.
        for (UrmaExclusiveResources* resources : failed_resources) {
            OrphanResourceReclaimer::Instance()->RetainFailed(resources);
        }
    }

    static void OnReclaimTimer(void* arg) {
        std::unique_ptr<ReclaimTimerArg> timer_arg(
            static_cast<ReclaimTimerArg*>(arg));
        auto state = timer_arg->state;
        {
            BAIDU_SCOPED_LOCK(state->mutex);
            if (state->reclaim_timer_seq != timer_arg->seq) {
                return;
            }
            state->reclaim_timer_armed = false;
            state->reclaim_timer_id = 0;
            state->reclaim_timer_arg = nullptr;
            if (state->stopping.load(butil::memory_order_acquire) ||
                state->retired_resources.empty() ||
                state->reclaim_worker_active) {
                return;
            }
            state->reclaim_fallback_delay_us = 0;
            state->reclaim_worker_active = true;
        }
        bthread_t tid = INVALID_BTHREAD;
        bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
        bthread_attr_set_name(&attr, "UrmaReclaim");
        if (ReclaimStartBackground(&tid, &attr, RunReclaimOnce,
                                   timer_arg.get()) != 0) {
            bool should_retry = false;
            int failures = 0;
            size_t pending_cnt = 0;
            {
                BAIDU_SCOPED_LOCK(state->mutex);
                state->reclaim_worker_active = false;
                state->reclaim_idle_cv.notify_all();
                if (!state->stopping.load(butil::memory_order_acquire) &&
                    !state->retired_resources.empty()) {
                    failures = ++state->reclaim_schedule_failures;
                    pending_cnt = state->retired_resources.size();
                    if (failures <= kMaxReclaimScheduleRetries) {
                        state->reclaim_delay_us = std::min(
                            state->reclaim_delay_us * 2, kMaxReclaimDelayUs);
                        should_retry = true;
                    }
                }
            }
            if (should_retry) {
                state->ScheduleReclaim(/*allow_bthread_fallback=*/false);
            } else if (failures > kMaxReclaimScheduleRetries) {
                LOG(ERROR) << "Exhausted URMA reclaim scheduling retries ("
                           << kMaxReclaimScheduleRetries << "); " << pending_cnt
                           << " retired resource(s) remain queued until next "
                              "retirement or Shutdown";
            }
            return;
        }
        timer_arg.release();
    }

    static void* RunReclaimOnce(void* arg) {
        std::unique_ptr<ReclaimTimerArg> timer_arg(
            static_cast<ReclaimTimerArg*>(arg));
        auto& state = timer_arg->state;
        {
            std::unique_lock<bthread::Mutex> lock(state->mutex);
            const int64_t wait_us = state->reclaim_fallback_delay_us;
            state->reclaim_fallback_delay_us = 0;
            if (wait_us > 0) {
                const timespec duetime = butil::microseconds_from_now(wait_us);
                while (!state->stopping.load(butil::memory_order_acquire) &&
                       state->reclaim_idle_cv.wait_until(lock, duetime) !=
                           ETIMEDOUT) {
                }
            } else {
                state->reclaim_schedule_failures = 0;
            }
        }
        bool should_reschedule = false;
        if (!state->stopping.load(butil::memory_order_acquire)) {
            const bool made_progress = state->ReclaimRetiredResources();
            BAIDU_SCOPED_LOCK(state->mutex);
            if (made_progress) {
                state->reclaim_schedule_failures = 0;
            }
            if (!state->retired_resources.empty() &&
                !state->stopping.load(butil::memory_order_acquire)) {
                state->reclaim_delay_us =
                    made_progress
                        ? kInitialReclaimDelayUs
                        : std::min(state->reclaim_delay_us * 2,
                                   kMaxReclaimDelayUs);
                should_reschedule = true;
            }
            state->reclaim_worker_active = false;
            state->reclaim_idle_cv.notify_all();
        } else {
            BAIDU_SCOPED_LOCK(state->mutex);
            state->reclaim_worker_active = false;
            state->reclaim_idle_cv.notify_all();
        }
        if (should_reschedule) {
            state->ScheduleReclaim();
        }
        return nullptr;
    }

    void ScheduleReclaim(bool allow_bthread_fallback = true) {
        while (true) {
            bool timer_failed = false;
            int64_t delay_us = kInitialReclaimDelayUs;
            {
                BAIDU_SCOPED_LOCK(reclaim_mutex);
                std::unique_ptr<ReclaimTimerArg> timer_arg(
                    new (std::nothrow) ReclaimTimerArg{shared_from_this(), 0});
                if (!timer_arg) {
                    timer_failed = true;
                } else {
                    uint64_t seq = 0;
                    {
                        BAIDU_SCOPED_LOCK(mutex);
                        if (stopping.load(butil::memory_order_acquire) ||
                            retired_resources.empty() || reclaim_timer_armed ||
                            reclaim_worker_active) {
                            return;
                        }
                        seq = ++reclaim_timer_seq;
                        timer_arg->seq = seq;
                        reclaim_timer_armed = true;
                        reclaim_timer_id = 0;
                        reclaim_timer_arg = timer_arg.get();
                        delay_us = reclaim_delay_us;
                    }
                    ReclaimTimerArg* raw_arg = timer_arg.release();
                    bthread_timer_t timer_id = 0;
                    const int rc = ReclaimTimerAdd(
                        &timer_id, butil::microseconds_from_now(delay_us),
                        OnReclaimTimer, raw_arg);
                    if (rc != 0) {
                        {
                            BAIDU_SCOPED_LOCK(mutex);
                            if (reclaim_timer_seq == seq) {
                                reclaim_timer_armed = false;
                                reclaim_timer_arg = nullptr;
                            }
                        }
                        delete raw_arg;
                        timer_failed = true;
                    } else {
                        bool need_cancel = false;
                        {
                            BAIDU_SCOPED_LOCK(mutex);
                            if (reclaim_timer_armed &&
                                reclaim_timer_seq == seq) {
                                if (stopping.load(butil::memory_order_acquire)) {
                                    reclaim_timer_armed = false;
                                    reclaim_timer_arg = nullptr;
                                    need_cancel = true;
                                } else {
                                    reclaim_timer_id = timer_id;
                                }
                            }
                        }
                        if (need_cancel && bthread_timer_del(timer_id) == 0) {
                            delete raw_arg;
                        }
                        return;
                    }
                }
            }
            if (!timer_failed) {
                return;
            }
            int failures = 0;
            size_t pending_cnt = 0;
            bool try_fallback = false;
            int64_t wait_us = delay_us;
            {
                BAIDU_SCOPED_LOCK(mutex);
                if (stopping.load(butil::memory_order_acquire) ||
                    retired_resources.empty() || reclaim_timer_armed ||
                    reclaim_worker_active) {
                    return;
                }
                failures = ++reclaim_schedule_failures;
                pending_cnt = retired_resources.size();
                if (failures > kMaxReclaimScheduleRetries) {
                    LOG(ERROR) << "Exhausted URMA reclaim scheduling retries ("
                               << kMaxReclaimScheduleRetries << "); "
                               << pending_cnt
                               << " retired resource(s) remain queued until "
                                  "next retirement or Shutdown";
                    return;
                }
                wait_us = reclaim_delay_us;
                reclaim_delay_us =
                    std::min(reclaim_delay_us * 2, kMaxReclaimDelayUs);
                if (allow_bthread_fallback) {
                    reclaim_fallback_delay_us = wait_us;
                    reclaim_worker_active = true;
                    try_fallback = true;
                }
            }
            if (!try_fallback) {
                continue;
            }
            std::unique_ptr<ReclaimTimerArg> worker_arg(
                new (std::nothrow) ReclaimTimerArg{shared_from_this(), 0});
            bthread_t tid = INVALID_BTHREAD;
            bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
            bthread_attr_set_name(&attr, "UrmaReclaim");
            if (worker_arg &&
                ReclaimStartBackground(&tid, &attr, RunReclaimOnce,
                                       worker_arg.get()) == 0) {
                worker_arg.release();
                return;
            }
            {
                BAIDU_SCOPED_LOCK(mutex);
                reclaim_worker_active = false;
                reclaim_fallback_delay_us = 0;
                reclaim_idle_cv.notify_all();
            }
        }
    }

    void CancelReclaimTimer() {
        bthread_timer_t timer_id = 0;
        ReclaimTimerArg* timer_arg = nullptr;
        {
            BAIDU_SCOPED_LOCK(reclaim_mutex);
            BAIDU_SCOPED_LOCK(mutex);
            timer_id = reclaim_timer_id;
            timer_arg = reclaim_timer_arg;
            reclaim_timer_armed = false;
            reclaim_timer_id = 0;
            reclaim_timer_arg = nullptr;
        }
        if (timer_id != 0 && bthread_timer_del(timer_id) == 0) {
            delete timer_arg;
        }
    }

    void StopReclaim() {
        CancelReclaimTimer();
        std::unique_lock<bthread::Mutex> lock(mutex);
        reclaim_idle_cv.notify_all();
        while (reclaim_worker_active) {
            reclaim_idle_cv.wait(lock);
        }
    }

    bool ReclaimRetiredResources() {
        active_reclaims.fetch_add(1, butil::memory_order_acq_rel);
        std::vector<UrmaExclusiveResources*> pending;
        {
            BAIDU_SCOPED_LOCK(mutex);
            if (retired_resources.empty()) {
                active_reclaims.fetch_sub(1, butil::memory_order_release);
                return false;
            }
            pending.swap(retired_resources);
        }
        std::vector<UrmaExclusiveResources*> retry_later;
        std::vector<UrmaExclusiveResources*> permanent;
        bool made_progress = false;
        for (UrmaExclusiveResources* resources : pending) {
            if (resources->Release()) {
                delete resources;
                made_progress = true;
            } else if (resources->permanently_failed) {
                permanent.push_back(resources);
            } else {
                retry_later.push_back(resources);
            }
        }
        {
            BAIDU_SCOPED_LOCK(mutex);
            if (!retry_later.empty()) {
                retired_resources.insert(retired_resources.end(),
                                         retry_later.begin(),
                                         retry_later.end());
            }
            if (!permanent.empty()) {
                failed_resources.insert(failed_resources.end(),
                                        permanent.begin(), permanent.end());
            }
        }
        active_reclaims.fetch_sub(1, butil::memory_order_release);
        return made_progress;
    }

    void Retire(UrmaExclusiveResources* resources) {
        if (!resources)
            return;
        if (resources->Release()) {
            delete resources;
            return;
        }
        bool should_schedule = false;
        {
            BAIDU_SCOPED_LOCK(mutex);
            if (resources->permanently_failed) {
                failed_resources.push_back(resources);
            } else {
                retired_resources.push_back(resources);
                reclaim_delay_us = kInitialReclaimDelayUs;
                reclaim_schedule_failures = 0;
                should_schedule = !stopping.load(butil::memory_order_acquire) &&
                                  !reclaim_timer_armed &&
                                  !reclaim_worker_active;
            }
        }
        if (should_schedule) {
            ScheduleReclaim();
        }
    }
};

class UrmaExclusiveConnection final
    : public UrmaConnection,
      public std::enable_shared_from_this<UrmaExclusiveConnection> {
public:
    UrmaExclusiveConnection(
        const UrmaConnectionOptions& options,
        const std::shared_ptr<UrmaExclusiveProviderState>& state);
    ~UrmaExclusiveConnection() override;
    int Initialize();
    int GetLocalDescription(UrmaConnectionDescription* out) const override;
    int ImportPeer(const UrmaConnectionDescription& peer) override;
    ssize_t CutFromIOBufList(butil::IOBuf** data, size_t ndata) override;
    bool IsWritable() const override;
    int WaitWritable(butil::atomic<int>* butex, int expected,
                     const timespec* deadline) override;
    void Close() override;
    void DebugInfo(std::ostream& out) const override;
    static void PollJfc(Socket* socket);

private:
    void DeliverReceivedBytes(SocketUniquePtr&, butil::IOBuf,
                              const UrmaConnectionCallbacks&);
    struct Carrier : SocketUser {
        std::weak_ptr<UrmaExclusiveConnection> connection;
        void BeforeRecycle(Socket*) override { delete this; }
    };
    struct AckRetryTimerArg {
        std::weak_ptr<UrmaExclusiveConnection> connection;
        uint64_t seq = 0;
    };
    struct AckRetryWorkerArg {
        std::shared_ptr<UrmaExclusiveConnection> connection;
    };
    static void OnAckRetryTimer(void* arg);
    static void* RunAckRetryOnce(void* arg);
    void ScheduleAckRetry(bool allow_bthread_fallback = true);
    void CancelAckRetry();
    void DrainCq(Socket* carrier);
    int AllocateResources();
    int ImportPeerResources(const UrmaConnectionDescription& peer);
    int PostRecv(uint32_t count, bool zerocopy);
    int DoPostRecv(void* data, size_t size);
    int SendImm(uint32_t imm);
    int SendAck(int count);
    ssize_t HandleCompletion(const urma_cr_t& cr, butil::IOBuf* received,
                             Socket* socket);
    int WaitCqEvent(urma_jfc_t** event);
    int ReqNotifyCq();
    void PollerAddCqSid();
    void PollerRemoveCqSid();
    void NotifyWritable();
    void ReportError(int error);
    void FinishClose();
    const UrmaConnectionOptions _options;
    std::shared_ptr<UrmaExclusiveProviderState> _provider_state;
    UrmaExclusiveResources* _resources = nullptr;
    SocketId _cq_sid = INVALID_SOCKET_ID;
    // Control path only: serialize initialization/binding with Close. Native
    // SEND/ACK posts use provider synchronization and never take this mutex.
    butil::Mutex _lifecycle_mutex;
    bthread::Mutex _ack_retry_mutex;
    bthread::ConditionVariable _ack_retry_cv;
    bool _ack_retry_timer_armed = false;
    bool _ack_retry_worker_active = false;
    bthread_timer_t _ack_retry_timer_id = 0;
    AckRetryTimerArg* _ack_retry_timer_arg = nullptr;
    uint64_t _ack_retry_seq = 0;
    int64_t _ack_retry_delay_us = kInitialAckRetryDelayUs;
    int64_t _ack_retry_fallback_delay_us = 0;
    int _ack_retry_schedule_failures = 0;
    butil::atomic<bool> _closed{false};
    butil::atomic<int> _send_error{0};
    butil::atomic<bool> _peer_imported{false};
    uint16_t _sq_size = 0, _rq_size = 0;
    uint32_t _remote_recv_block_size = 0;
    uint16_t _sq_window_capacity = 0;
    uint16_t _peer_rq_window_capacity = 0;
    uint16_t _local_rq_window_capacity = 0;
    std::vector<butil::IOBuf> _sbuf, _rbuf;
    std::vector<void*> _rbuf_data;
    // Separate read-mostly metadata, shared credit counters, TX-only slot
    // cursor, and CQ/RX-only cursors across cache lines to avoid false sharing
    // between sender and poller threads without over-aligning make_shared.
    char _pad_window[BAIDU_CACHELINE_SIZE] ALLOW_UNUSED;
    butil::atomic<uint16_t> _remote_rq_window_size{0}, _sq_window_size{0};
    butil::atomic<bool> _send_backpressure{false};
    char _pad_tx[BAIDU_CACHELINE_SIZE] ALLOW_UNUSED;
    uint16_t _sq_current = 0;
    char _pad_rx[BAIDU_CACHELINE_SIZE] ALLOW_UNUSED;
    butil::atomic<uint16_t> _new_rq_wrs{0};
    butil::atomic<uint16_t> _sq_imm_window_size{0};
    uint16_t _sq_sent = 0, _rq_received = 0;
    static constexpr uint16_t RESERVED_WR_NUM = 3;
    static constexpr int64_t kInitialAckRetryDelayUs = 1000;
    static constexpr int64_t kMaxAckRetryDelayUs = 100000;
    static constexpr int kMaxAckRetryScheduleFailures = 8;
};

class UrmaExclusiveConnectionProvider final : public UrmaConnectionProvider {
public:
    UrmaExclusiveConnectionProvider()
        : _state(std::make_shared<UrmaExclusiveProviderState>()) {}
    ~UrmaExclusiveConnectionProvider() override;
    int Initialize(const UrmaConnectionCallbacks& callbacks) override;
    int CreateConnection(const UrmaConnectionOptions& options,
                         UrmaConnectionHandle* out) override;
    int InitializePollingMode(bthread_tag_t tag, std::function<void()> callback,
                              std::function<void()> init_fn,
                              std::function<void()> release_fn) override;
    void ReleasePollingMode(bthread_tag_t tag) override;
    bool Shutdown() override;

private:
    bool RunningOnPoller() const;
    bool RunningOnPollerForTag(bthread_tag_t tag) const;
    int Prepare();
    std::shared_ptr<UrmaExclusiveProviderState> _state;
};
static int PreparedJettyCount() {
    const int requested =
        std::max(0, std::min(FLAGS_urma_prepared_jetty_cnt, 1024));
    if (requested == 0) {
        return 0;
    }

    struct rlimit nofile;
    if (getrlimit(RLIMIT_NOFILE, &nofile) != 0 ||
        nofile.rlim_cur == RLIM_INFINITY) {
        return requested;
    }

    // In event mode each prepared JFCE consumes a file descriptor. Keep room
    // for one TCP fd per future URMA connection and for brpc/system internals.
    static const rlim_t kReservedFdCount = 64;
    const rlim_t max_prepared = nofile.rlim_cur > kReservedFdCount
                                    ? (nofile.rlim_cur - kReservedFdCount) / 2
                                    : 0;
    if (max_prepared >= static_cast<rlim_t>(requested)) {
        return requested;
    }

    LOG(WARNING) << "Cap URMA prepared jetty count from " << requested << " to "
                 << max_prepared << " due to RLIMIT_NOFILE=" << nofile.rlim_cur;
    return static_cast<int>(max_prepared);
}

UrmaExclusiveConnection::UrmaExclusiveConnection(
    const UrmaConnectionOptions& options,
    const std::shared_ptr<UrmaExclusiveProviderState>& state)
    : _options(options), _provider_state(state) {
    _provider_state->live_connections.fetch_add(1, butil::memory_order_relaxed);
    _sq_size =
        static_cast<uint16_t>(std::max(16, std::min(4096, FLAGS_urma_sq_size)));
    _rq_size =
        static_cast<uint16_t>(std::max(16, std::min(4096, FLAGS_urma_rq_size)));
    _sq_window_capacity =
        _sq_size > RESERVED_WR_NUM ? _sq_size - RESERVED_WR_NUM : 0;
    _local_rq_window_capacity =
        _rq_size > RESERVED_WR_NUM ? _rq_size - RESERVED_WR_NUM : 0;
}

UrmaExclusiveConnection::~UrmaExclusiveConnection() {
    {
        BAIDU_SCOPED_LOCK(_provider_state->mutex);
        _provider_state->connections.erase(this);
    }
    Close();
    if (_resources) {
        _resources->retained_tx.swap(_sbuf);
        _resources->retained_rx.swap(_rbuf);
        _provider_state->Retire(_resources);
    }
    _provider_state->live_connections.fetch_sub(1, butil::memory_order_release);
}

int UrmaExclusiveConnection::Initialize() {
    BAIDU_SCOPED_LOCK(_lifecycle_mutex);
    if (_closed.load(butil::memory_order_acquire)) {
        errno = EPIPE;
        return -1;
    }
    return AllocateResources();
}
int UrmaExclusiveConnection::AllocateResources() {
    if (_resources) {
        return 0;
    }
    urma_context_t* ctx = GetUrmaContext();
    if (!ctx) {
        errno = ENODEV;
        return -1;
    }

    // Try the prepared pool first (sized sq/rq match).
    if (_sq_size <= static_cast<uint16_t>(FLAGS_urma_sq_size) &&
        _rq_size <= static_cast<uint16_t>(FLAGS_urma_rq_size)) {
        BAIDU_SCOPED_LOCK(_provider_state->mutex);
        if (!_provider_state->stopping.load(butil::memory_order_acquire) &&
            _provider_state->prepared_resources) {
            _resources = _provider_state->prepared_resources;
            _provider_state->prepared_resources = _resources->next;
            _resources->next = nullptr;
            --_provider_state->prepared_resource_count;
        }
    }
    if (!_resources) {
        _resources = new (std::nothrow) UrmaExclusiveResources();
        if (!_resources) {
            errno = ENOMEM;
            return -1;
        }
    }

    if (!_resources->jfc) {
        // The SDK requires every JFC to reference a JFCE. Polling mode does
        // not arm or consume it, but still supplies the required object.
        _resources->jfce = urma_create_jfce(ctx);
        if (!_resources->jfce ||
            (!FLAGS_urma_use_polling && _resources->jfce->fd < 0)) {
            LOG(ERROR) << "Fail to create a usable URMA JFCE";
            errno = ENODEV;
            return -1;
        }

        urma_jfc_cfg_t jfc_cfg{};
        jfc_cfg.depth = static_cast<uint32_t>(_sq_size + _rq_size);
        jfc_cfg.jfce = _resources->jfce;
        _resources->jfc = urma_create_jfc(ctx, &jfc_cfg);
        if (!_resources->jfc) {
            PLOG(ERROR) << "urma_create_jfc";
            return -1;
        }

        urma_jfr_cfg_t jfr_cfg{};
        jfr_cfg.depth = static_cast<uint32_t>(_rq_size);
        jfr_cfg.trans_mode = URMA_TM_RM;
        jfr_cfg.max_sge = 1;
        jfr_cfg.min_rnr_timer = URMA_TYPICAL_MIN_RNR_TIMER;
        jfr_cfg.jfc = _resources->jfc;
        _resources->jfr = urma_create_jfr(ctx, &jfr_cfg);
        if (!_resources->jfr) {
            PLOG(ERROR) << "urma_create_jfr";
            return -1;
        }

        urma_jetty_cfg_t jetty_cfg{};
        jetty_cfg.flag.bs.share_jfr = 1;
        jetty_cfg.jfs_cfg.depth = static_cast<uint32_t>(_sq_size);
        jetty_cfg.jfs_cfg.trans_mode = URMA_TM_RM;
        jetty_cfg.jfs_cfg.priority = GetUrmaJettyPriority();
        jetty_cfg.jfs_cfg.max_sge = static_cast<uint8_t>(GetUrmaMaxSge());
        jetty_cfg.jfs_cfg.rnr_retry = URMA_TYPICAL_RNR_RETRY;
        jetty_cfg.jfs_cfg.err_timeout = URMA_TYPICAL_ERR_TIMEOUT;
        jetty_cfg.jfs_cfg.jfc = _resources->jfc;
        jetty_cfg.shared.jfr = _resources->jfr;
        jetty_cfg.shared.jfc = _resources->jfc;
        _resources->jetty = urma_create_jetty(ctx, &jetty_cfg);
        if (!_resources->jetty) {
            PLOG(ERROR) << "urma_create_jetty";
            return -1;
        }
    }

    _sbuf.resize(_sq_size - RESERVED_WR_NUM);
    _rbuf.resize(_rq_size);
    _rbuf_data.resize(_rq_size, nullptr);

    if ((_options.role == UrmaConnectionRole::CLIENT ||
         !IsUrmaBondingDevice()) &&
        PostRecv(_rq_size, FLAGS_urma_recv_zerocopy) != 0)
        return -1;

    // Wrap the JFCE fd in a brpc Socket so PollCq is driven by epoll.
    if (!FLAGS_urma_use_polling) {
        if (!_resources->jfce || _resources->jfce->fd < 0) {
            LOG(ERROR) << "Prepared URMA resource has no usable JFCE";
            errno = ENODEV;
            return -1;
        }
        if (ReqNotifyCq() != 0) {
            return -1;
        }
    }
    // Create the carrier socket before allocating/attaching Carrier so a
    // Socket::Create failure can never double-delete Carrier via BeforeRecycle.
    SocketOptions options;
    options.keytable_pool = _options.keytable_pool;
    options.bthread_tag = _options.tag;
    options.on_edge_triggered_events = PollJfc;
    if (Socket::Create(options, &_cq_sid) < 0) {
        PLOG(ERROR) << "Fail to create CQ socket"
                    << (FLAGS_urma_use_polling ? " (polling)" : "");
        return -1;
    }
    SocketUniquePtr cq_socket;
    if (Socket::Address(_cq_sid, &cq_socket) != 0) {
        _cq_sid = INVALID_SOCKET_ID;
        errno = EPIPE;
        return -1;
    }
    std::unique_ptr<Carrier> carrier(new Carrier);
    carrier->connection = shared_from_this();
    // Ownership transfers unconditionally to cq_socket; BeforeRecycle deletes
    // Carrier exactly once when cq_socket is recycled.
    cq_socket->_user = carrier.release();
    if (!FLAGS_urma_use_polling) {
        if (cq_socket->ResetFileDescriptor(_resources->jfce->fd) != 0) {
            const int saved_errno = errno ? errno : EIO;
            PLOG(ERROR) << "Fail to attach JFCE fd to CQ socket";
            cq_socket->SetFailed(saved_errno, "Fail to attach JFCE fd");
            _cq_sid = INVALID_SOCKET_ID;
            errno = saved_errno;
            return -1;
        }
    } else {
        PollerAddCqSid();
    }
    return 0;
}
int UrmaExclusiveConnection::GetLocalDescription(
    UrmaConnectionDescription* out) const {
    if (!out) {
        errno = EINVAL;
        return -1;
    }
    if (_closed.load(butil::memory_order_acquire)) {
        errno = EPIPE;
        return -1;
    }
    *out = UrmaConnectionDescription{};
    out->recv_buffer_size = static_cast<uint32_t>(GetUrmaRecvBlockSize());
    out->recv_buffer_count = _rq_size - 1;
    if (_resources && _resources->jetty) {
        out->receive_target_id = _resources->jetty->jetty_id.id;
        out->uasid = _resources->jetty->jetty_id.uasid;
        const urma_eid_t* local_eid = GetUrmaLocalEid();
        const uint8_t* advertised_eid =
            local_eid != nullptr ? local_eid->raw
                                 : _resources->jetty->jetty_id.eid.raw;
        std::memcpy(out->eid.data(), advertised_eid, 16);
    }
    out->tp_type = static_cast<uint8_t>(URMA_CTP);
    // Pool segment: flatten g_pool_seg's seg fields.
    urma_target_seg_t* pool = GetPoolSegFor(nullptr);
    if (pool) {
        std::memcpy(out->segment.eid.data(), pool->seg.ubva.eid.raw, 16);
        out->segment.uasid = pool->seg.ubva.uasid;
        out->segment.va = pool->seg.ubva.va;
        out->segment.length = pool->seg.len;
        out->segment.token_id = pool->seg.token_id;
    }
    return 0;
}
int UrmaExclusiveConnection::ImportPeerResources(const UrmaConnectionDescription& peer) {
    urma_context_t* ctx = GetUrmaContext();
    if (!ctx) {
        errno = ENODEV;
        return -1;
    }

    // 1. urma_import_seg FIRST so the kernel establishes TP routing for the
    //    remote EID. Without this the first SEND is rejected by hardware with
    //    URMA_CR_RNR_RETRY_CNT_EXC_ERR.
    urma_seg_t peer_seg{};
    std::memcpy(peer_seg.ubva.eid.raw, peer.segment.eid.data(), 16);
    peer_seg.ubva.uasid = peer.segment.uasid;
    peer_seg.ubva.va = peer.segment.va;
    peer_seg.len = peer.segment.length;
    peer_seg.token_id = peer.segment.token_id;
    urma_token_t seg_token{};
    urma_import_seg_flag_t seg_flag{};
    seg_flag.bs.cacheable = URMA_NON_CACHEABLE;
    seg_flag.bs.access =
        URMA_ACCESS_READ | URMA_ACCESS_WRITE | URMA_ACCESS_ATOMIC;
    seg_flag.bs.mapping = URMA_SEG_NOMAP;
    _resources->remote_seg =
        urma_import_seg(ctx, &peer_seg, &seg_token, 0, seg_flag);
    if (!_resources->remote_seg) {
        PLOG(ERROR) << "urma_import_seg failed";
        return -1;
    }

    // 2. urma_import_jetty.
    urma_rjetty_t remote{};
    std::memcpy(remote.jetty_id.eid.raw, peer.eid.data(), 16);
    remote.jetty_id.uasid = peer.uasid;
    remote.jetty_id.id = peer.receive_target_id;
    remote.trans_mode = URMA_TM_RM;
    remote.type = URMA_JETTY;
    if (peer.tp_type > static_cast<uint8_t>(URMA_UTP)) {
        errno = EPROTO;
        return -1;
    }
    remote.tp_type = static_cast<urma_tp_type_t>(peer.tp_type);

    urma_token_t token{};
    const bool use_bonding_extension =
        IsUrmaBondingDevice() && remote.trans_mode == URMA_TM_RM;
    errno = 0;
    if (use_bonding_extension) {
#if BRPC_URMA_HAS_BONDING_EXT
        // The bonding provider needs the local jetty to associate its send
        // path with the imported target. A plain import may return success
        // without setting that association, leaving traffic one-way only.
        bondp_rjetty_t bonding_remote{};
        bonding_remote.base = remote;
        bonding_remote.base.flag.bs.has_drv_ext = 1;
        bonding_remote.jetty = _resources->jetty;
        _resources->remote_jetty =
            urma_import_jetty(ctx, &bonding_remote.base, &token);
#else
        LOG(ERROR) << "Bonding remote jetty import requires provider header "
                      "urma_ubagg.h";
        errno = ENOTSUP;
#endif
    } else {
        _resources->remote_jetty = urma_import_jetty(ctx, &remote, &token);
    }
    if (!_resources->remote_jetty) {
        if (errno == 0) {
            errno = EIO;
        }
        char remote_eid[URMA_EID_STR_LEN + 1] = {};
        std::snprintf(remote_eid, sizeof(remote_eid), EID_FMT,
                      EID_RAW_ARGS(peer.eid.data()));
        PLOG(ERROR) << "urma_import_jetty failed"
                    << " remote_eid=" << remote_eid
                    << " remote_uasid=" << peer.uasid
                    << " remote_jetty_id=" << peer.receive_target_id
                    << " trans_mode=" << remote.trans_mode
                    << " tp_type=" << remote.tp_type
                    << " bonding_extension=" << use_bonding_extension;
        return -1;
    }
    return 0;
}
int UrmaExclusiveConnection::ImportPeer(const UrmaConnectionDescription& peer_description) {
    std::unique_lock<butil::Mutex> lifecycle(_lifecycle_mutex);
    if (_closed.load(butil::memory_order_acquire)) {
        errno = EPIPE;
        return -1;
    }
    if (_peer_imported.load(butil::memory_order_acquire)) {
        errno = EALREADY;
        return -1;
    }
    if (peer_description.mode != UrmaConnectionMode::EXCLUSIVE ||
        peer_description.receive_target_kind != UrmaReceiveTargetKind::JETTY ||
        peer_description.receive_count_kind != UrmaReceiveCountKind::CONNECTION_CREDIT ||
        peer_description.has_socket_id || !peer_description.receive_target_id ||
        peer_description.recv_buffer_size < 1024 || peer_description.recv_buffer_count < 3 ||
        peer_description.recv_buffer_count > 65535 ||
        peer_description.tp_type > static_cast<uint8_t>(URMA_UTP) ||
        !peer_description.segment.length || !peer_description.segment.va ||
        peer_description.segment.length >
            std::numeric_limits<uint64_t>::max() - peer_description.segment.va) {
        errno = EPROTO;
        return -1;
    }
    _remote_recv_block_size = peer_description.recv_buffer_size;
    const uint32_t peer_rq_size = peer_description.recv_buffer_count + 1;
    // Track local SQ in-flight capacity and peer RQ receive-credit capacity
    // separately so asymmetric queue depths (e.g. sender SQ=64, receiver
    // RQ=256) do not starve credits before the receiver reaches its ACK
    // threshold.
    _peer_rq_window_capacity = static_cast<uint16_t>(
        peer_rq_size > RESERVED_WR_NUM ? peer_rq_size - RESERVED_WR_NUM : 0);
    _sq_imm_window_size.store(RESERVED_WR_NUM, butil::memory_order_relaxed);
    _remote_rq_window_size.store(_peer_rq_window_capacity,
                                 butil::memory_order_relaxed);
    _sq_window_size.store(_sq_window_capacity, butil::memory_order_relaxed);
    if (ImportPeerResources(peer_description) != 0 ||
        (_options.role == UrmaConnectionRole::SERVER && IsUrmaBondingDevice() &&
         PostRecv(_rq_size, FLAGS_urma_recv_zerocopy) != 0)) {
        const int saved_errno = errno ? errno : EIO;
        // Mark closed before releasing _lifecycle_mutex so no concurrent
        // ImportPeer() can slip in and overwrite partially imported resources.
        const bool need_finish_close =
            !_closed.exchange(true, butil::memory_order_acq_rel);
        lifecycle.unlock();
        if (need_finish_close) {
            FinishClose();
        }
        errno = saved_errno;
        return -1;
    }
    _peer_imported.store(true, butil::memory_order_release);
    lifecycle.unlock();
    // Early receive completions may have exhausted peer credit while this
    // side was still importing. No future CQE is required to flush it; a
    // transient EAGAIN arms the deferred ACK retry timer.
    if (SendAck(0) < 0 && errno != EAGAIN) {
        return -1;
    }
    return 0;
}

// Build SGEs and transfer their references directly into the SQ slot. Whole
// block refs move without the retain-then-pop pass; partial refs stay shared.
class UrmaIOBuf : private butil::IOBuf {
public:
    ssize_t CutIntoSgList(urma_sge_t* sges, size_t* count, butil::IOBuf* to,
                          size_t max_sge, size_t max_len) {
        size_t length = 0;
        while (*count < max_sge && length < max_len && !empty()) {
            const BlockRef& ref = _ref_at(0);
            void* start = ref.block->data + ref.offset;
            urma_target_seg_t* seg = GetPoolSegFor(start);
            if (!seg &&
                (ref.block->flags & butil::IOBUF_BLOCK_FLAGS_USER_DATA)) {
                seg = reinterpret_cast<urma_target_seg_t*>(
                    ref.block->u.data_meta);
            }
            if (!seg) {
                errno = ERDMAMEM;
                return -1;
            }
            const size_t n = std::min<size_t>(ref.length, max_len - length);
            sges[*count] = urma_sge_t{reinterpret_cast<uint64_t>(start),
                                      static_cast<uint32_t>(n), seg, nullptr};
            cutn(to, n);
            length += n;
            ++*count;
        }
        return length;
    }
};
ssize_t UrmaExclusiveConnection::CutFromIOBufList(butil::IOBuf** from, size_t ndata) {
    // Socket serializes data writers. The provider synchronizes native posts
    // against CQ-side ACKs; the caller's handle pins resources across Close.
    if (_closed.load(butil::memory_order_acquire)) {
        errno = EPIPE;
        return -1;
    }
    const int send_error = _send_error.load(butil::memory_order_acquire);
    if (BAIDU_UNLIKELY(send_error != 0)) {
        errno = send_error;
        return -1;
    }
    if (ndata == 0)
        return 0;
    if (!from) {
        errno = EINVAL;
        return -1;
    }
    bool has_data = false;
    for (size_t i = 0; i < ndata; ++i) {
        if (!from[i]) {
            errno = EINVAL;
            return -1;
        }
        has_data = has_data || !from[i]->empty();
    }
    if (!has_data)
        return 0;
    if (!_peer_imported.load(butil::memory_order_acquire)) {
        errno = ENOTCONN;
        return -1;
    }
    if (!_resources || !_resources->jetty || !_resources->remote_jetty) {
        errno = ENOTCONN;
        return -1;
    }
    int max_sge = GetUrmaMaxSge();
    if (max_sge < 1) {
        max_sge = 1;
    }

    urma_sge_t* sglist =
        static_cast<urma_sge_t*>(alloca(sizeof(urma_sge_t) * max_sge));
    if (!sglist) {
        errno = ENOMEM;
        return -1;
    }

    // At most one input slice per SGE. This journal is used only to restore
    // the current, unsubmitted WR after a gather/close/provider failure.
    struct InputSlice {
        butil::IOBuf* input;
        size_t bytes;
    };
    auto* consumed = static_cast<InputSlice*>(
        alloca(sizeof(InputSlice) * max_sge));
    size_t nconsumed = 0;

    size_t current = 0;
    ssize_t total_len = 0;
    auto failed = [&](int error, bool report_error,
                      bool mark_send_failed) -> ssize_t {
        // No CQE can reference an unsubmitted WR. Cut staged slices in forward
        // order and prepend in reverse so even repeated input pointers restore
        // their original byte order without copying or losing user metadata.
        butil::IOBuf* staged = &_sbuf[_sq_current];
        std::vector<butil::IOBuf> prefixes(nconsumed);
        for (size_t i = 0; i < nconsumed; ++i) {
            staged->cutn(&prefixes[i], consumed[i].bytes);
        }
        for (size_t i = nconsumed; i > 0; --i) {
            prefixes[i - 1].append(consumed[i - 1].input->movable());
            consumed[i - 1].input->swap(prefixes[i - 1]);
        }
        staged->clear();
        if (mark_send_failed) {
            // Block any subsequent send submissions (e.g. KeepWrite continuing
            // with an unsent suffix after a positive prefix return) while
            // keeping already-submitted prefix buffers in _sbuf alive until
            // completion or teardown.
            int expected = 0;
            _send_error.compare_exchange_strong(
                expected, error ? error : EIO, butil::memory_order_acq_rel);
            NotifyWritable();
        }
        if (report_error) {
            ReportError(error);
        }
        errno = error;
        return total_len > 0 ? total_len : -1;
    };
    while (current < ndata) {
        nconsumed = 0;
        if (total_len > 0 && _closed.load(butil::memory_order_acquire)) {
            errno = EPIPE;
            return total_len;
        }
        while (current < ndata && from[current]->empty())
            ++current;
        if (current == ndata)
            break;
        uint16_t remote_wnd =
            _remote_rq_window_size.load(butil::memory_order_relaxed);
        uint16_t sq_wnd = _sq_window_size.load(butil::memory_order_acquire);
        if (remote_wnd == 0 || sq_wnd == 0) {
            if (total_len > 0) {
                break;
            }
            errno = EAGAIN;
            return -1;
        }
        butil::IOBuf* to = &_sbuf[_sq_current];
        size_t sge_index = 0;
        size_t this_len = 0;
        size_t max_len = _remote_recv_block_size > 0 ? _remote_recv_block_size
                                                     : GetUrmaRecvBlockSize();
        while (sge_index < static_cast<size_t>(max_sge) && this_len < max_len &&
               current < ndata) {
            butil::IOBuf* input = from[current];
            if (input->empty()) {
                ++current;
                continue;
            }
            const size_t before = input->size();
            const ssize_t n = reinterpret_cast<UrmaIOBuf*>(input)->CutIntoSgList(
                sglist, &sge_index, to, max_sge, max_len - this_len);
            const size_t bytes = before - input->size();
            if (bytes) {
                if (nconsumed > 0 && consumed[nconsumed - 1].input == input) {
                    consumed[nconsumed - 1].bytes += bytes;
                } else {
                    consumed[nconsumed++] = InputSlice{input, bytes};
                }
            }
            if (n < 0)
                return failed(errno, false, false);
            this_len += n;
        }
        if (sge_index == 0) {
            break;
        }

        urma_sg_t sg{sglist, static_cast<uint32_t>(sge_index)};
        urma_jfs_wr_t wr{};
        std::memset(&wr, 0, sizeof(wr));
        // Send payload with URMA_OPC_SEND. Receive credits are flushed
        // separately by SendImm() after SendAck() reaches its threshold.
        // Piggybacking credits turns every payload into SEND_IMM and can
        // produce asymmetric completions with the bonding provider.
        wr.opcode = URMA_OPC_SEND;
        wr.flag.bs.complete_enable = 1;
        wr.tjetty = _resources->remote_jetty;
        wr.send.src = sg;
        wr.user_ctx = 1;
        urma_jfs_wr_t* bad_wr = nullptr;

        // Reserve both credits before making the WR visible to the provider.
        // In polling mode a completion (and even the peer's receive-credit
        // ACK) can be processed by another thread before post_send returns.
        // Decrementing after post therefore creates a transient capacity + 1
        // window and makes the strict credit check tear down a healthy
        // connection.
        if (BAIDU_UNLIKELY(_closed.load(butil::memory_order_acquire))) {
            return failed(EPIPE, false, false);
        }
        _remote_rq_window_size.fetch_sub(1, butil::memory_order_relaxed);
        _sq_window_size.fetch_sub(1, butil::memory_order_relaxed);
        errno = 0;
        const urma_status_t rc =
            urma_post_jetty_send_wr(_resources->jetty, &wr, &bad_wr);
        if (BAIDU_UNLIKELY(rc != URMA_SUCCESS)) {
            const int provider_errno = errno;
            _remote_rq_window_size.fetch_add(1, butil::memory_order_relaxed);
            _sq_window_size.fetch_add(1, butil::memory_order_relaxed);
            if (rc == URMA_EAGAIN) {
                // Signal temporary device backpressure so IsWritable() returns
                // false and WaitWritable() parks until a completion wakes it
                // or a bounded retry delay elapses instead of busy-spinning.
                _send_backpressure.store(true, butil::memory_order_release);
                return failed(EAGAIN, false, false);
            }
            const int error =
                provider_errno != 0
                    ? provider_errno
                    : (rc > 0 && rc < URMA_FAIL ? static_cast<int>(rc) : EIO);
            const uint16_t sq_slot = _sq_current;
            const uint32_t local_jetty_id = _resources->jetty->jetty_id.id;
            const uint32_t remote_jetty_id = _resources->remote_jetty->id.id;
            LOG(WARNING) << "urma_post_jetty_send_wr failed: " << rc
                         << ", provider_errno=" << provider_errno << " ("
                         << berror(provider_errno) << ')'
                         << ", bad_wr=" << static_cast<const void*>(bad_wr)
                         << ", bad_is_current=" << (bad_wr == &wr)
                         << ", sq_slot=" << sq_slot
                         << ", local_jetty_id=" << local_jetty_id
                         << ", remote_jetty_id=" << remote_jetty_id
                         << ", sq_window=" << sq_wnd
                         << ", remote_rq_window=" << remote_wnd
                         << ", num_sge=" << sge_index
                         << ", configured_max_sge=" << GetUrmaMaxSge()
                         << ", payload_size=" << this_len << " on "
                         << _options.socket_id;
            return failed(error, true, true);
        }
        if (BAIDU_UNLIKELY(_send_backpressure.load(butil::memory_order_relaxed))) {
            _send_backpressure.store(false, butil::memory_order_release);
        }
        _sq_current = (_sq_current + 1) % (_sq_size - RESERVED_WR_NUM);
        total_len += static_cast<ssize_t>(this_len);
    }
    return total_len;
}

bool UrmaExclusiveConnection::IsWritable() const {
    return !_closed.load(butil::memory_order_acquire) &&
           _send_error.load(butil::memory_order_acquire) == 0 &&
           !_send_backpressure.load(butil::memory_order_acquire) &&
           _peer_imported.load(butil::memory_order_acquire) &&
           _remote_rq_window_size.load(butil::memory_order_relaxed) > 0 &&
           _sq_window_size.load(butil::memory_order_acquire) > 0;
}

int UrmaExclusiveConnection::WaitWritable(butil::atomic<int>* butex,
                                          int expected,
                                          const timespec* deadline) {
    if (!butex) {
        errno = EINVAL;
        return -1;
    }
    if (_closed.load(butil::memory_order_acquire)) {
        errno = EPIPE;
        return -1;
    }
    const int send_error = _send_error.load(butil::memory_order_acquire);
    if (BAIDU_UNLIKELY(send_error != 0)) {
        errno = send_error;
        return -1;
    }
    if (!_peer_imported.load(butil::memory_order_acquire)) {
        errno = ENOTCONN;
        return -1;
    }
    // A connection handle pins the Jetty, not its owning Socket. Pin the Socket
    // for this wait and accept only its fixed epollout butex.
    SocketUniquePtr socket;
    if (Socket::Address(_options.socket_id, &socket) != 0) {
        errno = EPIPE;
        return -1;
    }
    if (butex != socket->_epollout_butex) {
        errno = EINVAL;
        return -1;
    }
    if (IsWritable())
        return 0;
    static constexpr int64_t kBackpressureRetryDelayUs = 1000;
    const bool backpressured =
        _send_backpressure.load(butil::memory_order_acquire);
    timespec backpressure_deadline{};
    const timespec* wait_deadline = deadline;
    bool capped_by_backpressure = false;
    if (backpressured) {
        backpressure_deadline =
            butil::microseconds_from_now(kBackpressureRetryDelayUs);
        if (!deadline ||
            backpressure_deadline.tv_sec < deadline->tv_sec ||
            (backpressure_deadline.tv_sec == deadline->tv_sec &&
             backpressure_deadline.tv_nsec < deadline->tv_nsec)) {
            wait_deadline = &backpressure_deadline;
            capped_by_backpressure = true;
        }
    }
    const int rc = bthread::butex_wait(butex, expected, wait_deadline);
    if (_closed.load(butil::memory_order_acquire)) {
        errno = EPIPE;
        return -1;
    }
    const int post_wait_error = _send_error.load(butil::memory_order_acquire);
    if (post_wait_error != 0) {
        errno = post_wait_error;
        return -1;
    }
    if (backpressured &&
        (rc == 0 || errno == EWOULDBLOCK || errno == ETIMEDOUT)) {
        _send_backpressure.store(false, butil::memory_order_release);
        if (rc < 0 && errno == ETIMEDOUT && capped_by_backpressure) {
            return 0;
        }
    }
    return rc;
}

void UrmaExclusiveConnection::NotifyWritable() {
    // Resolve the versioned id for each notification. Never retain a raw
    // Socket/butex pointer: an in-flight CQ may outlive the Endpoint owner.
    SocketUniquePtr socket;
    if (Socket::Address(_options.socket_id, &socket) == 0) {
        socket->WakeAsEpollOut();
    }
}

void UrmaExclusiveConnection::ReportError(int error) {
    if (!_closed.load(butil::memory_order_acquire)) {
        _provider_state->callbacks.on_error(_options.socket_id, shared_from_this(),
                                      error);
    }
}

void UrmaExclusiveConnection::FinishClose() {
    CancelAckRetry();
    NotifyWritable();
    if (FLAGS_urma_use_polling)
        PollerRemoveCqSid();
    if (_cq_sid != INVALID_SOCKET_ID) {
        SocketUniquePtr carrier;
        if (Socket::Address(_cq_sid, &carrier) == 0) {
            if (carrier->fd() >= 0) {
                carrier->_io_event.RemoveConsumer(carrier->_fd);
            }
            // The provider owns the fd; carrier owns only its weak user.
            carrier->_fd = -1;
            carrier->SetFailed();
        }
    }
    // A SEND/ACK that already observed the open state may finish posting after
    // this point. Actual teardown waits for its Send/CQ/callback handle to exit.
}

void UrmaExclusiveConnection::Close() {
    {
        BAIDU_SCOPED_LOCK(_lifecycle_mutex);
        if (_closed.exchange(true, butil::memory_order_acq_rel))
            return;
    }
    FinishClose();
}
int UrmaExclusiveConnection::DoPostRecv(void* block, size_t block_size) {
    urma_target_seg_t* tseg = GetPoolSegFor(block);
    if (!tseg) {
        errno = ERDMAMEM;
        return -1;
    }
    urma_sge_t sge{reinterpret_cast<uint64_t>(block),
                   static_cast<uint32_t>(block_size), tseg, nullptr};
    urma_sg_t sg{&sge, 1};
    urma_jfr_wr_t wr{sg, 0, nullptr};
    urma_jfr_wr_t* bad = nullptr;
    // Use the shared-JFR path on every device, including bonding. The bonding
    // provider owns physical receive scheduling for the JFR; a local
    // jetty-to-target association is not part of the RM receive API.
    const urma_status_t status = urma_post_jfr_wr(_resources->jfr, &wr, &bad);
    if (status != URMA_SUCCESS) {
        LOG(WARNING) << "Failed to post URMA receive WR: status=" << status
                     << " bonding=" << IsUrmaBondingDevice()
                     << " bad_wr=" << static_cast<const void*>(bad)
                     << " bad_is_current=" << (bad == &wr)
                     << " local_jetty_id=" << _resources->jetty->jetty_id.id
                     << " provider_associated_remote="
                     << static_cast<const void*>(_resources->jetty->remote_jetty)
                     << " on " << _options.socket_id;
        errno = status;
        return -1;
    }
    return 0;
}
int UrmaExclusiveConnection::PostRecv(uint32_t num, bool zerocopy) {
    for (uint32_t i = 0; i < num; ++i) {
        size_t block_size = GetUrmaRecvBlockSize();
        if (zerocopy) {
            _rbuf[_rq_received].clear();
            butil::IOBufAsZeroCopyOutputStream zcis(
                &_rbuf[_rq_received], block_size + IOBUF_BLOCK_HEADER_LEN);
            void* data = nullptr;
            int size = 0;
            if (!zcis.Next(&data, &size) || !data ||
                size < static_cast<int>(block_size)) {
                errno = ENOMEM;
                return -1;
            }
            _rbuf_data[_rq_received] = data;
            if (DoPostRecv(data, block_size) < 0) {
                return -1;
            }
        } else {
            if (_rbuf_data[_rq_received] == nullptr) {
                _rbuf[_rq_received].clear();
                butil::IOBufAsZeroCopyOutputStream zcos(
                    &_rbuf[_rq_received], block_size + IOBUF_BLOCK_HEADER_LEN);
                void* data = nullptr;
                int size = 0;
                if (!zcos.Next(&data, &size) || !data ||
                    size < static_cast<int>(block_size)) {
                    errno = ENOMEM;
                    return -1;
                }
                _rbuf_data[_rq_received] = data;
            }
            if (DoPostRecv(_rbuf_data[_rq_received], block_size) < 0) {
                return -1;
            }
        }
        _rq_received = (_rq_received + 1) % _rq_size;
    }
    return 0;
}
void UrmaExclusiveConnection::CancelAckRetry() {
    bthread_timer_t timer_id = 0;
    AckRetryTimerArg* timer_arg = nullptr;
    {
        BAIDU_SCOPED_LOCK(_ack_retry_mutex);
        ++_ack_retry_seq;
        timer_id = _ack_retry_timer_id;
        timer_arg = _ack_retry_timer_arg;
        _ack_retry_timer_armed = false;
        _ack_retry_timer_id = 0;
        _ack_retry_timer_arg = nullptr;
        _ack_retry_cv.notify_all();
    }
    if (timer_id != 0 && bthread_timer_del(timer_id) == 0) {
        delete timer_arg;
    }
}

void UrmaExclusiveConnection::OnAckRetryTimer(void* arg) {
    std::unique_ptr<AckRetryTimerArg> timer_arg(
        static_cast<AckRetryTimerArg*>(arg));
    auto conn = timer_arg->connection.lock();
    if (!conn) {
        return;
    }
    {
        BAIDU_SCOPED_LOCK(conn->_ack_retry_mutex);
        if (conn->_ack_retry_seq != timer_arg->seq) {
            return;
        }
        conn->_ack_retry_timer_armed = false;
        conn->_ack_retry_timer_id = 0;
        conn->_ack_retry_timer_arg = nullptr;
        if (conn->_closed.load(butil::memory_order_acquire) ||
            conn->_ack_retry_worker_active) {
            return;
        }
        if (conn->_new_rq_wrs.load(butil::memory_order_acquire) <=
            conn->_local_rq_window_capacity / 2) {
            conn->_ack_retry_delay_us = kInitialAckRetryDelayUs;
            conn->_ack_retry_schedule_failures = 0;
            return;
        }
        conn->_ack_retry_fallback_delay_us = 0;
        conn->_ack_retry_worker_active = true;
    }
    std::unique_ptr<AckRetryWorkerArg> worker_arg(
        new (std::nothrow) AckRetryWorkerArg{conn});
    bthread_t tid = INVALID_BTHREAD;
    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    bthread_attr_set_name(&attr, "UrmaAckRetry");
    if (!worker_arg ||
        bthread_start_background(&tid, &attr, RunAckRetryOnce,
                                 worker_arg.get()) != 0) {
        bool should_retry = false;
        bool exhausted = false;
        {
            BAIDU_SCOPED_LOCK(conn->_ack_retry_mutex);
            conn->_ack_retry_worker_active = false;
            conn->_ack_retry_cv.notify_all();
            if (!conn->_closed.load(butil::memory_order_acquire) &&
                conn->_new_rq_wrs.load(butil::memory_order_acquire) >
                    conn->_local_rq_window_capacity / 2) {
                const int failures = ++conn->_ack_retry_schedule_failures;
                if (failures <= kMaxAckRetryScheduleFailures) {
                    conn->_ack_retry_delay_us = std::min(
                        conn->_ack_retry_delay_us * 2, kMaxAckRetryDelayUs);
                    should_retry = true;
                } else {
                    exhausted = true;
                }
            }
        }
        if (should_retry) {
            conn->ScheduleAckRetry(/*allow_bthread_fallback=*/false);
        } else if (exhausted) {
            LOG(ERROR) << "Failed to schedule URMA credit ACK retry on "
                       << conn->_options.socket_id;
            conn->ReportError(EIO);
        }
        return;
    }
    worker_arg.release();
}

void* UrmaExclusiveConnection::RunAckRetryOnce(void* arg) {
    std::unique_ptr<AckRetryWorkerArg> worker_arg(
        static_cast<AckRetryWorkerArg*>(arg));
    auto& conn = worker_arg->connection;
    {
        std::unique_lock<bthread::Mutex> lock(conn->_ack_retry_mutex);
        const int64_t wait_us = conn->_ack_retry_fallback_delay_us;
        conn->_ack_retry_fallback_delay_us = 0;
        if (wait_us > 0) {
            const timespec duetime = butil::microseconds_from_now(wait_us);
            while (!conn->_closed.load(butil::memory_order_acquire) &&
                   conn->_ack_retry_cv.wait_until(lock, duetime) != ETIMEDOUT) {
            }
        } else {
            conn->_ack_retry_schedule_failures = 0;
        }
    }
    int fatal_error = 0;
    if (!conn->_closed.load(butil::memory_order_acquire) &&
        conn->_new_rq_wrs.load(butil::memory_order_acquire) >
            conn->_local_rq_window_capacity / 2) {
        if (conn->SendAck(0) < 0) {
            const int err = errno ? errno : EIO;
            if (err != EAGAIN && err != EPIPE) {
                fatal_error = err;
            }
        }
    }
    bool should_reschedule = false;
    {
        BAIDU_SCOPED_LOCK(conn->_ack_retry_mutex);
        conn->_ack_retry_worker_active = false;
        conn->_ack_retry_cv.notify_all();
        if (fatal_error == 0 &&
            !conn->_closed.load(butil::memory_order_acquire)) {
            if (conn->_new_rq_wrs.load(butil::memory_order_acquire) >
                conn->_local_rq_window_capacity / 2) {
                conn->_ack_retry_delay_us = std::min(
                    conn->_ack_retry_delay_us * 2, kMaxAckRetryDelayUs);
                should_reschedule = true;
            } else {
                conn->_ack_retry_delay_us = kInitialAckRetryDelayUs;
                conn->_ack_retry_schedule_failures = 0;
            }
        }
    }
    if (fatal_error != 0) {
        conn->ReportError(fatal_error);
    } else if (should_reschedule) {
        conn->ScheduleAckRetry();
    }
    return nullptr;
}

void UrmaExclusiveConnection::ScheduleAckRetry(bool allow_bthread_fallback) {
    while (true) {
        if (_closed.load(butil::memory_order_acquire) ||
            !_peer_imported.load(butil::memory_order_acquire)) {
            return;
        }
        std::unique_ptr<AckRetryTimerArg> timer_arg(
            new (std::nothrow) AckRetryTimerArg{
                std::weak_ptr<UrmaExclusiveConnection>(shared_from_this()), 0});
        bool timer_failed = false;
        int64_t delay_us = kInitialAckRetryDelayUs;
        if (!timer_arg) {
            timer_failed = true;
        } else {
            uint64_t seq = 0;
            {
                BAIDU_SCOPED_LOCK(_ack_retry_mutex);
                if (_closed.load(butil::memory_order_acquire) ||
                    _ack_retry_timer_armed || _ack_retry_worker_active) {
                    return;
                }
                seq = ++_ack_retry_seq;
                timer_arg->seq = seq;
                _ack_retry_timer_armed = true;
                _ack_retry_timer_id = 0;
                _ack_retry_timer_arg = timer_arg.get();
                delay_us = _ack_retry_delay_us;
            }
            AckRetryTimerArg* raw_arg = timer_arg.release();
            bthread_timer_t timer_id = 0;
            const int rc = bthread_timer_add(
                &timer_id, butil::microseconds_from_now(delay_us),
                OnAckRetryTimer, raw_arg);
            if (rc != 0) {
                {
                    BAIDU_SCOPED_LOCK(_ack_retry_mutex);
                    if (_ack_retry_seq == seq) {
                        _ack_retry_timer_armed = false;
                        _ack_retry_timer_arg = nullptr;
                    }
                }
                delete raw_arg;
                timer_failed = true;
            } else {
                bool need_cancel = false;
                {
                    BAIDU_SCOPED_LOCK(_ack_retry_mutex);
                    if (_ack_retry_timer_armed && _ack_retry_seq == seq) {
                        if (_closed.load(butil::memory_order_acquire)) {
                            _ack_retry_timer_armed = false;
                            _ack_retry_timer_arg = nullptr;
                            need_cancel = true;
                        } else {
                            _ack_retry_timer_id = timer_id;
                        }
                    }
                }
                if (need_cancel && bthread_timer_del(timer_id) == 0) {
                    delete raw_arg;
                }
                return;
            }
        }
        if (!timer_failed) {
            return;
        }
        bool try_fallback = false;
        bool exhausted = false;
        {
            BAIDU_SCOPED_LOCK(_ack_retry_mutex);
            if (_closed.load(butil::memory_order_acquire) ||
                _ack_retry_timer_armed || _ack_retry_worker_active) {
                return;
            }
            const int failures = ++_ack_retry_schedule_failures;
            if (failures > kMaxAckRetryScheduleFailures) {
                exhausted = true;
            } else {
                const int64_t wait_us = _ack_retry_delay_us;
                _ack_retry_delay_us =
                    std::min(_ack_retry_delay_us * 2, kMaxAckRetryDelayUs);
                if (allow_bthread_fallback) {
                    _ack_retry_fallback_delay_us = wait_us;
                    _ack_retry_worker_active = true;
                    try_fallback = true;
                }
            }
        }
        if (exhausted) {
            LOG(ERROR) << "Exhausted URMA credit ACK retry scheduling on "
                       << _options.socket_id;
            ReportError(EIO);
            return;
        }
        if (!try_fallback) {
            continue;
        }
        std::unique_ptr<AckRetryWorkerArg> worker_arg(
            new (std::nothrow) AckRetryWorkerArg{shared_from_this()});
        bthread_t tid = INVALID_BTHREAD;
        bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
        bthread_attr_set_name(&attr, "UrmaAckRetry");
        if (worker_arg &&
            bthread_start_background(&tid, &attr, RunAckRetryOnce,
                                     worker_arg.get()) == 0) {
            worker_arg.release();
            return;
        }
        {
            BAIDU_SCOPED_LOCK(_ack_retry_mutex);
            _ack_retry_worker_active = false;
            _ack_retry_fallback_delay_us = 0;
            _ack_retry_cv.notify_all();
        }
    }
}

int UrmaExclusiveConnection::SendImm(uint32_t imm) {
    if (_closed.load(butil::memory_order_acquire)) {
        errno = EPIPE;
        return -1;
    }
    if (imm == 0) {
        return 0;
    }
    if (!_resources || !_resources->jetty || !_resources->remote_jetty) {
        errno = ENOTCONN;
        return -1;
    }
    // ImportPeer's initial credit flush can overlap the CQ's ACK producer.
    // Reserve a slot atomically; provider locking does not protect our budget.
    uint16_t available = _sq_imm_window_size.load(butil::memory_order_relaxed);
    while (true) {
        if (available == 0) {
            _new_rq_wrs.fetch_add(imm, butil::memory_order_acq_rel);
            butil::subtle::MemoryBarrier();
            if (_sq_imm_window_size.load(butil::memory_order_acquire) > 0) {
                ScheduleAckRetry();
            }
            errno = EAGAIN;
            return -1;
        }
        if (_sq_imm_window_size.compare_exchange_weak(
                available, static_cast<uint16_t>(available - 1),
                butil::memory_order_relaxed)) {
            break;
        }
    }
    // Empty-payload SEND_IMM flushes peer-side receive credit. Connection
    // lifetime is owned by the TCP fd, so this is not an EOF marker.
    urma_jfs_wr_t wr{};
    std::memset(&wr, 0, sizeof(wr));
    wr.opcode = URMA_OPC_SEND_IMM;
    wr.flag.bs.complete_enable = 1;
    wr.flag.bs.solicited_enable = 1;
    wr.tjetty = _resources->remote_jetty;
    wr.send.imm_data = imm;
    wr.user_ctx = 0;  // 0 == pure ack (HandleCompletion reuses budget).
    urma_jfs_wr_t* bad = nullptr;
    // Reserve the ACK-only SQ slot before posting for the same reason as the
    // data windows in CutFromIOBufList: polling may observe its completion as
    // soon as the provider accepts the WR.
    errno = 0;
    const urma_status_t status =
        urma_post_jetty_send_wr(_resources->jetty, &wr, &bad);
    if (status != URMA_SUCCESS) {
        const int provider_errno = errno;
        _sq_imm_window_size.fetch_add(1, butil::memory_order_release);
        _new_rq_wrs.fetch_add(imm, butil::memory_order_release);
        if (status == URMA_EAGAIN) {
            ScheduleAckRetry();
            errno = EAGAIN;
            return -1;
        }
        LOG(WARNING) << "Failed to post URMA credit ACK: status=" << status
                     << " provider_errno=" << provider_errno << " ("
                     << berror(provider_errno) << ')'
                     << " bad_wr=" << static_cast<const void*>(bad)
                     << " bad_is_current=" << (bad == &wr) << " imm=" << imm
                     << " local_jetty_id=" << _resources->jetty->jetty_id.id
                     << " remote_jetty_id=" << _resources->remote_jetty->id.id
                     << " on " << _options.socket_id;
        int error =
            provider_errno != 0
                ? provider_errno
                : (status > 0 && status < URMA_FAIL ? static_cast<int>(status)
                                                    : EIO);
        if (error == EAGAIN) {
            error = EIO;
        }
        errno = error;
        return -1;
    }
    return 0;
}
int UrmaExclusiveConnection::SendAck(int num) {
    const uint16_t old =
        _new_rq_wrs.fetch_add(num, butil::memory_order_relaxed);
    // _local_rq_window_capacity is fixed at construction, so check the
    // threshold first to avoid an acquire load on every receive completion.
    if (BAIDU_UNLIKELY(old + num > _local_rq_window_capacity / 2) &&
        _peer_imported.load(butil::memory_order_acquire)) {
        if (_sq_imm_window_size.load(butil::memory_order_acquire) > 0) {
            return SendImm(
                _new_rq_wrs.exchange(0, butil::memory_order_acq_rel));
        }
        // Close any visibility gap with a concurrent pure-ACK TX completion.
        butil::subtle::MemoryBarrier();
        if (_sq_imm_window_size.load(butil::memory_order_acquire) > 0) {
            return SendImm(
                _new_rq_wrs.exchange(0, butil::memory_order_acq_rel));
        }
    }
    return 0;
}
ssize_t UrmaExclusiveConnection::HandleCompletion(const urma_cr_t& cr,
                                                  butil::IOBuf* received,
                                                  Socket* socket) {
    bool zerocopy = FLAGS_urma_recv_zerocopy;
    if (cr.status != URMA_CR_SUCCESS) {
        LOG(WARNING) << "URMA completion failed, status=" << cr.status;
        errno = EIO;
        return -1;
    }
    const bool bound = _peer_imported.load(butil::memory_order_acquire);
    if ((!cr.flag.bs.s_r || cr.opcode == URMA_CR_OPC_SEND_WITH_IMM) && !bound) {
        errno = EPROTO;
        return -1;
    }
    if (cr.flag.bs.s_r == 0) {
        // Send completion: reclaim SQ window and wake the writer.
        if (cr.user_ctx == 0) {
            // Pure-ack WR: just replenish the imm budget.
            if (_sq_imm_window_size.load(butil::memory_order_relaxed) >=
                RESERVED_WR_NUM) {
                LOG(WARNING)
                    << "URMA credit-ACK completion exceeds reserved SQ "
                       "window: current="
                    << _sq_imm_window_size.load(butil::memory_order_relaxed)
                    << " capacity=" << RESERVED_WR_NUM << " on "
                    << _options.socket_id;
                errno = EPROTO;
                return -1;
            }
            _sq_imm_window_size.fetch_add(1, butil::memory_order_acq_rel);
            if (SendAck(0) < 0 && errno != EAGAIN && errno != EPIPE) {
                return -1;
            }
            return 0;
        }
        const uint16_t old = _sq_window_size.load(butil::memory_order_relaxed);
        if (old >= _sq_window_capacity) {
            errno = EPROTO;
            return -1;
        }
        _sbuf[_sq_sent].clear();
        _sq_sent = (_sq_sent + 1) % (_sq_size - RESERVED_WR_NUM);
        _sq_window_size.fetch_add(1, butil::memory_order_release);
        butil::subtle::MemoryBarrier();
        bool had_backpressure = false;
        if (BAIDU_UNLIKELY(_send_backpressure.load(butil::memory_order_relaxed))) {
            had_backpressure =
                _send_backpressure.exchange(false, butil::memory_order_acq_rel);
        }
        const uint16_t remote_wnd =
            _remote_rq_window_size.load(butil::memory_order_relaxed);
        const uint16_t wake_threshold =
            std::min(_sq_window_capacity, _peer_rq_window_capacity) / 8;
        if ((had_backpressure ||
             (old == 0 && remote_wnd > 0) ||
             remote_wnd >= wake_threshold) &&
            socket) {
            socket->WakeAsEpollOut();
        }
        return 0;
    }
    // Recv completion.
    if (cr.opcode == URMA_CR_OPC_SEND_WITH_IMM && cr.imm_data > 0) {
        if (cr.imm_data > _peer_rq_window_capacity) {
            LOG(WARNING) << "Invalid URMA receive credit: " << cr.imm_data;
            errno = EPROTO;
            return -1;
        }
        const uint16_t acks = static_cast<uint16_t>(cr.imm_data);
        uint16_t old = _remote_rq_window_size.load(butil::memory_order_relaxed);
        while (true) {
            if (old > _peer_rq_window_capacity - acks) {
                LOG(WARNING)
                    << "URMA receive credit exceeds window: old=" << old
                    << " credit=" << acks
                    << " peer_rq_window_capacity=" << _peer_rq_window_capacity
                    << " imm=" << cr.imm_data
                    << " local_rq_window_capacity=" << _local_rq_window_capacity
                    << " on " << _options.socket_id;
                errno = EPROTO;
                return -1;
            }
            if (_remote_rq_window_size.compare_exchange_weak(
                    old, static_cast<uint16_t>(old + acks),
                    butil::memory_order_relaxed)) {
                break;
            }
        }
        bool had_backpressure = false;
        if (BAIDU_UNLIKELY(_send_backpressure.load(butil::memory_order_acquire))) {
            had_backpressure =
                _send_backpressure.exchange(false, butil::memory_order_acq_rel);
        }
        if ((had_backpressure ||
             _sq_window_size.load(butil::memory_order_relaxed) > 0) &&
            socket) {
            socket->WakeAsEpollOut();
        }
    } else if (cr.completion_len == 0) {
        LOG(WARNING) << "Zero-length URMA receive without immediate credit";
        errno = EPROTO;
        return -1;
    }
    if (cr.completion_len > GetUrmaRecvBlockSize()) {
        LOG(WARNING) << "URMA completion exceeds receive buffer: "
                     << cr.completion_len;
        errno = EPROTO;
        return -1;
    }
    if (cr.completion_len <
        static_cast<uint32_t>(FLAGS_urma_zerocopy_min_size)) {
        zerocopy = false;
    }
    butil::IOBuf& read_buf = *received;
    if (zerocopy) {
        _rbuf[_rq_received].cutn(&read_buf, cr.completion_len);
    } else {
        read_buf.append(_rbuf_data[_rq_received], cr.completion_len);
    }
    if (PostRecv(1, zerocopy) < 0) {
        return -1;
    }
    if (cr.completion_len > 0) {
        if (SendAck(1) < 0 && errno != EAGAIN && errno != EPIPE) {
            return -1;
        }
    }
    return static_cast<ssize_t>(cr.completion_len);
}

void UrmaExclusiveConnection::PollJfc(Socket* socket) {
    auto* carrier = static_cast<Carrier*>(socket->user());
    if (!carrier)
        return;
    auto connection = carrier->connection.lock();
    if (!connection || connection->_closed.load(butil::memory_order_acquire))
        return;
    connection->DrainCq(socket);
}

void UrmaExclusiveConnection::DrainCq(Socket* m) {
    const bool event_mode = !FLAGS_urma_use_polling;
    SocketUniquePtr socket;
    // Resolve the owner socket lazily so idle polling iterations do not
    // transiently pin the Socket or incur atomic refcount traffic.
    auto resolve_socket = [&]() -> Socket* {
        if (!socket && Socket::Address(_options.socket_id, &socket) != 0) {
            return nullptr;
        }
        return socket->Failed() ? nullptr : socket.get();
    };
    int progress = Socket::PROGRESS_INIT;
    while (true) {
        urma_jfc_t* event_jfc = nullptr;
        if (event_mode) {
            if (!resolve_socket()) {
                return;
            }
            const int event_count = WaitCqEvent(&event_jfc);
            if (event_count < 0) {
                return;
            }
            if (event_count == 0) {
                if (!m->MoreReadEvents(&progress)) {
                    return;
                }
                continue;
            }
        }

        butil::IOBuf received;
        bool stopped = false;
        auto drain_cq = [&]() -> int {
            while (true) {
                const int n =
                    std::max(1, std::min<int>(FLAGS_urma_cqe_poll_once, 32));
                urma_cr_t crs[32];
                const int cnt = urma_poll_jfc(_resources->jfc, n, crs);
                if (cnt < 0) {
                    return EIO;
                }
                if (cnt == 0) {
                    return 0;
                }
                Socket* owner = resolve_socket();
                if (!owner) {
                    stopped = true;
                    return 0;
                }
                for (int i = 0; i < cnt; ++i) {
                    if (_closed.load(butil::memory_order_acquire) ||
                        owner->Failed()) {
                        stopped = true;
                        return 0;
                    }
                    const ssize_t nr =
                        HandleCompletion(crs[i], &received, owner);
                    if (nr < 0) {
                        return errno ? errno : EIO;
                    }
                }
            }
        };

        int completion_error = drain_cq();
        if (event_mode) {
            // The bonding provider records which physical JFCs produced CRs
            // while bondp_poll_jfc drains the virtual JFC.
            // bondp_rearm_jfc consumes that mask, so rearming before the drain
            // leaves those physical JFCs unarmed.
            uint32_t nevents = 1;
            urma_ack_jfc(&event_jfc, &nevents, 1);
            if (completion_error == 0 && !stopped) {
                if (ReqNotifyCq() != 0) {
                    ReportError(errno ? errno : EIO);
                    return;
                }

                // Close the drain/rearm race. A completion that arrived while
                // the JFC was unarmed may not produce an edge on every
                // provider. The JFC is armed now, so a final nonblocking drain
                // is safe.
                completion_error = drain_cq();
            }
        }

        if (completion_error != 0) {
            if (!_closed.load(butil::memory_order_acquire)) {
                ReportError(completion_error);
            }
            return;
        }
        if (stopped) {
            return;
        }
        if (!received.empty() && socket && !socket->Failed()) {
            DeliverReceivedBytes(socket, received.movable(),
                                 _provider_state->callbacks);
        }
        if (_closed.load(butil::memory_order_acquire))
            return;

        if (!event_mode) {
            return;
        }
        // The bonding JFCE fd is itself an epoll fd aggregating physical
        // JFCEs, while brpc watches it with EPOLLET. urma_wait_jfc(..., 1, ...)
        // consumes only one aggregated event. Keep draining the inner JFCE
        // until it reports no event; otherwise another physical event can
        // leave the fd continuously readable and never create a new outer
        // edge. The event_count == 0 branch above resets _nevent only after
        // the inner queue is empty.
    }
}
int UrmaExclusiveConnection::WaitCqEvent(urma_jfc_t** event_jfc) {
    if (!_resources || !_resources->jfce || !_resources->jfc) {
        errno = ENODEV;
        return -1;
    }
    *event_jfc = nullptr;
    int count = urma_wait_jfc(_resources->jfce, 1, 0, event_jfc);
    if (count < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return 0;
        }
        const int saved_errno = errno;
        PLOG(ERROR) << "Fail to wait URMA JFC event from "
                    << _options.socket_id;
        ReportError(saved_errno);
        return -1;
    }
    if (count == 0) {
        return 0;
    }
    if (*event_jfc != _resources->jfc) {
        LOG(ERROR) << "Unexpected URMA JFC event on " << _options.socket_id;
        errno = EPROTO;
        ReportError(EPROTO);
        return -1;
    }
    return 1;
}
int UrmaExclusiveConnection::ReqNotifyCq() {
    if (!_resources || !_resources->jfc) {
        errno = ENODEV;
        return -1;
    }
    const int rc = urma_rearm_jfc(_resources->jfc, false);
    if (rc != URMA_SUCCESS) {
        errno = rc;
        PLOG(WARNING) << "Fail to rearm URMA JFC";
        return -1;
    }
    return 0;
}
static bool IsValidBthreadTag(bthread_tag_t tag,
                              const UrmaExclusiveProviderState& state) {
    const int ntags = FLAGS_task_group_ntags > 0 ? FLAGS_task_group_ntags : 1;
    if (tag < BTHREAD_TAG_DEFAULT || tag >= ntags) {
        return false;
    }
    if (FLAGS_urma_use_polling &&
        (static_cast<size_t>(tag) >= state.poller_groups.size() ||
         state.poller_groups[tag].pollers.empty())) {
        return false;
    }
    return true;
}

void UrmaExclusiveConnection::PollerAddCqSid() {
    if (_cq_sid == INVALID_SOCKET_ID || _options.tag < BTHREAD_TAG_DEFAULT ||
        static_cast<size_t>(_options.tag) >= _provider_state->poller_groups.size()) {
        return;
    }
    auto& pollers = _provider_state->poller_groups[_options.tag].pollers;
    if (pollers.empty()) {
        return;
    }
    const size_t index = butil::fmix32(_cq_sid) % pollers.size();
    pollers[index].op_queue.Enqueue(CqSidOp{CqSidOp::ADD, _cq_sid});
}
void UrmaExclusiveConnection::PollerRemoveCqSid() {
    if (_cq_sid == INVALID_SOCKET_ID || _options.tag < BTHREAD_TAG_DEFAULT ||
        static_cast<size_t>(_options.tag) >= _provider_state->poller_groups.size()) {
        return;
    }
    auto& pollers = _provider_state->poller_groups[_options.tag].pollers;
    if (pollers.empty()) {
        return;
    }
    const size_t index = butil::fmix32(_cq_sid) % pollers.size();
    pollers[index].op_queue.Enqueue(CqSidOp{CqSidOp::REMOVE, _cq_sid});
}
UrmaExclusiveConnectionProvider::~UrmaExclusiveConnectionProvider() {
    if (!RunningOnPoller()) {
        Shutdown();
        return;
    }
    // Cannot self-join from one of our own pollers. Mark stopping, close all
    // active connections so writers wake and reject further sends, and signal
    // every poller and background reclaimer to exit asynchronously; each thread
    // pins _state until exit.
    LOG(WARNING) << "Destroying UrmaExclusiveConnectionProvider from its own "
                    "poller; stopping connections and pollers asynchronously";
    std::vector<UrmaConnectionHandle> live;
    {
        BAIDU_SCOPED_LOCK(_state->mutex);
        _state->stopping.store(true, butil::memory_order_release);
        for (auto& kv : _state->connections) {
            if (auto connection = kv.second.lock()) {
                live.push_back(std::move(connection));
            }
        }
    }
    for (auto& connection : live) {
        connection->Close();
    }
    live.clear();
    _state->CancelReclaimTimer();
    for (auto& group : _state->poller_groups) {
        group.started.store(false, butil::memory_order_release);
        group.running.store(false, butil::memory_order_release);
    }
}

int UrmaExclusiveConnectionProvider::InitializePollingMode(
    bthread_tag_t tag, std::function<void()> callback,
    std::function<void()> init_fn, std::function<void()> release_fn) {
    if (_state->stopping.load(butil::memory_order_acquire)) {
        errno = ESHUTDOWN;
        return -1;
    }
    if (!FLAGS_urma_use_polling) {
        if (!_state->initialized.load(butil::memory_order_acquire)) {
            errno = ESHUTDOWN;
            return -1;
        }
        return 0;
    }
    // Preserve the idempotent fast path before RunningOnPoller() so creating a
    // URMA Channel on an already-running tag from a poller callback succeeds.
    if (_state->initialized.load(butil::memory_order_acquire) &&
        tag >= BTHREAD_TAG_DEFAULT &&
        static_cast<size_t>(tag) < _state->poller_groups.size()) {
        const auto& group = _state->poller_groups[tag];
        if (group.started.load(butil::memory_order_acquire) ||
            (group.running.load(butil::memory_order_acquire) &&
             RunningOnPollerForTag(tag))) {
            return 0;
        }
    }
    if (RunningOnPoller()) {
        errno = EDEADLK;
        return -1;
    }
    BAIDU_SCOPED_LOCK(_state->poller_mutex);
    if (!_state->initialized.load(butil::memory_order_acquire) ||
        _state->stopping.load(butil::memory_order_acquire)) {
        errno = ESHUTDOWN;
        return -1;
    }
    if (tag < BTHREAD_TAG_DEFAULT ||
        static_cast<size_t>(tag) >= _state->poller_groups.size() ||
        _state->poller_groups[tag].pollers.empty()) {
        errno = EINVAL;
        return -1;
    }
    auto& group = _state->poller_groups[tag];
    if (group.started.load(butil::memory_order_acquire)) {
        return 0;
    }
    group.running.store(true, butil::memory_order_release);
    struct FnArgs {
        std::shared_ptr<UrmaExclusiveProviderState> state;
        UrmaPoller* poller;
        butil::atomic<bool>* running;
    };
    auto fn = [](void* p) -> void* {
        std::unique_ptr<FnArgs> args(static_cast<FnArgs*>(p));
        UrmaPoller* poller = args->poller;
        butil::atomic<bool>* running = args->running;
        std::unordered_set<SocketId> cq_sids;
        CqSidOp op;

        poller->active_tid.store(bthread_self(), butil::memory_order_release);
        if (poller->init_fn) {
            poller->init_fn();
        }
        while (running->load(butil::memory_order_acquire)) {
            while (poller->op_queue.Dequeue(op)) {
                if (op.type == CqSidOp::ADD) {
                    cq_sids.emplace(op.sid);
                } else {
                    cq_sids.erase(op.sid);
                }
            }
            for (SocketId sid : cq_sids) {
                SocketUniquePtr s;
                if (Socket::Address(sid, &s) == 0) {
                    UrmaExclusiveConnection::PollJfc(s.get());
                }
            }
            if (poller->callback) {
                poller->callback();
            }
            if (FLAGS_urma_poller_yield || cq_sids.empty()) {
                bthread_yield();
            }
        }
        if (poller->release_fn) {
            poller->release_fn();
        }
        poller->active_tid.store(INVALID_BTHREAD, butil::memory_order_release);
        return nullptr;
    };

    auto& pollers = group.pollers;
    for (size_t i = 0; i < pollers.size(); ++i) {
        pollers[i].callback = callback;
        pollers[i].init_fn = init_fn;
        pollers[i].release_fn = release_fn;
        std::unique_ptr<FnArgs> args(
            new (std::nothrow) FnArgs{_state, &pollers[i], &group.running});
        if (!args) {
            group.running.store(false, butil::memory_order_release);
            for (size_t j = 0; j < i; ++j) {
                bthread_join(pollers[j].tid, nullptr);
                pollers[j].tid = INVALID_BTHREAD;
            }
            errno = ENOMEM;
            return -1;
        }
        bthread_attr_t attr = FLAGS_urma_disable_bthread ? BTHREAD_ATTR_PTHREAD
                                                         : BTHREAD_ATTR_NORMAL;
        attr.tag = tag;
        bthread_attr_set_name(&attr, "UrmaPolling");
        const int rc =
            bthread_start_background(&pollers[i].tid, &attr, fn, args.get());
        if (rc != 0) {
            group.running.store(false, butil::memory_order_release);
            for (size_t j = 0; j < i; ++j) {
                bthread_join(pollers[j].tid, nullptr);
                pollers[j].tid = INVALID_BTHREAD;
            }
            errno = rc;
            return -1;
        }
        args.release();
    }
    group.started.store(true, butil::memory_order_release);
    return 0;
}
bool UrmaExclusiveConnectionProvider::RunningOnPollerForTag(
    bthread_tag_t tag) const {
    // poller_groups is populated once in Prepare() before initialized is
    // release-published and no poller can exist before then.
    if (!_state->initialized.load(butil::memory_order_acquire)) {
        return false;
    }
    const bthread_t self = bthread_self();
    if (self == INVALID_BTHREAD || tag < BTHREAD_TAG_DEFAULT ||
        static_cast<size_t>(tag) >= _state->poller_groups.size()) {
        return false;
    }
    for (const auto& poller : _state->poller_groups[tag].pollers) {
        if (poller.active_tid.load(butil::memory_order_acquire) == self) {
            return true;
        }
    }
    return false;
}
bool UrmaExclusiveConnectionProvider::RunningOnPoller() const {
    // Synchronize with Initialize()'s release publication of poller_groups so
    // Shutdown() racing the first Initialize() never reads an uninitialized
    // container.
    if (!_state->initialized.load(butil::memory_order_acquire)) {
        return false;
    }
    const bthread_t self = bthread_self();
    if (self == INVALID_BTHREAD)
        return false;
    for (const auto& group : _state->poller_groups) {
        for (const auto& poller : group.pollers) {
            if (poller.active_tid.load(butil::memory_order_acquire) == self)
                return true;
        }
    }
    return false;
}

void UrmaExclusiveConnectionProvider::ReleasePollingMode(bthread_tag_t tag) {
    if (RunningOnPoller()) {
        LOG(ERROR) << "ReleasePollingMode must run outside URMA pollers";
        return;
    }
    BAIDU_SCOPED_LOCK(_state->poller_mutex);
    if (!FLAGS_urma_use_polling || tag < BTHREAD_TAG_DEFAULT ||
        static_cast<size_t>(tag) >= _state->poller_groups.size()) {
        return;
    }
    auto& group = _state->poller_groups[tag];
    group.started.store(false, butil::memory_order_release);
    group.running.store(false, butil::memory_order_release);
    for (auto& poller : group.pollers) {
        if (poller.tid != INVALID_BTHREAD) {
            bthread_join(poller.tid, nullptr);
            poller.tid = INVALID_BTHREAD;
        }
    }
}
int UrmaExclusiveConnectionProvider::Prepare() {
    // Pre-allocate the prepared jetty pool. Skipped if URMA init is skipped
    // (unit-test mode).
    if (FLAGS_urma_use_polling && _state->poller_groups.empty()) {
        if (FLAGS_urma_poller_num <= 0) {
            LOG(ERROR) << "urma_poller_num must be positive";
            errno = EINVAL;
            return -1;
        }
        size_t ntags = static_cast<size_t>(FLAGS_task_group_ntags);
        if (ntags == 0) {
            ntags = 1;
        }
        _state->poller_groups = std::vector<UrmaPollerGroup>(ntags);
    }
    if (_state->prepared_resource_count > 0) {
        return 0;
    }
    urma_context_t* ctx = GetUrmaContext();
    if (!ctx) {
        return 0;
    }
    const int prepared_jetty_count = PreparedJettyCount();
    for (int i = 0; i < prepared_jetty_count; ++i) {
        auto* resources = new (std::nothrow) UrmaExclusiveResources();
        if (!resources) {
            break;
        }
        resources->jfce = urma_create_jfce(ctx);
        if (!resources->jfce || (!FLAGS_urma_use_polling && resources->jfce->fd < 0)) {
            _state->Retire(resources);
            break;
        }
        urma_jfc_cfg_t jfc_cfg{};
        jfc_cfg.depth =
            static_cast<uint32_t>(FLAGS_urma_sq_size + FLAGS_urma_rq_size);
        jfc_cfg.jfce = resources->jfce;
        resources->jfc = urma_create_jfc(ctx, &jfc_cfg);
        if (!resources->jfc) {
            _state->Retire(resources);
            break;
        }
        urma_jfr_cfg_t jfr_cfg{};
        jfr_cfg.depth = static_cast<uint32_t>(FLAGS_urma_rq_size);
        jfr_cfg.trans_mode = URMA_TM_RM;
        jfr_cfg.max_sge = 1;
        jfr_cfg.min_rnr_timer = URMA_TYPICAL_MIN_RNR_TIMER;
        jfr_cfg.jfc = resources->jfc;
        resources->jfr = urma_create_jfr(ctx, &jfr_cfg);
        if (!resources->jfr) {
            _state->Retire(resources);
            break;
        }
        urma_jetty_cfg_t jetty_cfg{};
        jetty_cfg.flag.bs.share_jfr = 1;
        jetty_cfg.jfs_cfg.depth = static_cast<uint32_t>(FLAGS_urma_sq_size);
        jetty_cfg.jfs_cfg.trans_mode = URMA_TM_RM;
        jetty_cfg.jfs_cfg.priority = GetUrmaJettyPriority();
        jetty_cfg.jfs_cfg.max_sge = static_cast<uint8_t>(GetUrmaMaxSge());
        jetty_cfg.jfs_cfg.rnr_retry = URMA_TYPICAL_RNR_RETRY;
        jetty_cfg.jfs_cfg.err_timeout = URMA_TYPICAL_ERR_TIMEOUT;
        jetty_cfg.jfs_cfg.jfc = resources->jfc;
        jetty_cfg.shared.jfr = resources->jfr;
        jetty_cfg.shared.jfc = resources->jfc;
        resources->jetty = urma_create_jetty(ctx, &jetty_cfg);
        if (!resources->jetty) {
            _state->Retire(resources);
            break;
        }
        resources->next = _state->prepared_resources;
        _state->prepared_resources = resources;
        ++_state->prepared_resource_count;
    }
    return 0;
}

void UrmaExclusiveConnection::DebugInfo(std::ostream& os) const {
    os << " resource=exclusive sq_size=" << _sq_size << " rq_size=" << _rq_size
       << " window_capacity=" << _peer_rq_window_capacity
       << " sq_window_capacity=" << _sq_window_capacity
       << " remote_recv_block_size=" << _remote_recv_block_size
       << " sq_window=" << _sq_window_size.load(butil::memory_order_relaxed)
       << " remote_rq_window="
       << _remote_rq_window_size.load(butil::memory_order_relaxed)
       << " closed=" << _closed.load(butil::memory_order_relaxed);
}

int UrmaExclusiveConnectionProvider::Initialize(
    const UrmaConnectionCallbacks& callbacks) {
    BAIDU_SCOPED_LOCK(_state->creation_mutex);
    if (_state->initialized.load(butil::memory_order_acquire) ||
        _state->stopping.load(butil::memory_order_acquire)) {
        errno = EALREADY;
        return -1;
    }
    if (!callbacks.on_bytes || !callbacks.on_input_ready || !callbacks.on_error) {
        errno = EINVAL;
        return -1;
    }
    _state->callbacks = callbacks;
    if (Prepare() != 0)
        return -1;
    _state->initialized.store(true, butil::memory_order_release);
    return 0;
}

int UrmaExclusiveConnectionProvider::CreateConnection(
    const UrmaConnectionOptions& options, UrmaConnectionHandle* out) {
    if (!out || options.socket_id == INVALID_SOCKET_ID) {
        errno = EINVAL;
        return -1;
    }
    if (!_state->initialized.load(butil::memory_order_acquire) ||
        _state->stopping.load(butil::memory_order_acquire)) {
        errno = ESHUTDOWN;
        return -1;
    }
    if (!IsValidBthreadTag(options.tag, *_state)) {
        errno = EINVAL;
        return -1;
    }
    // Keep handle ownership outside _state->mutex so destructor erasure cannot
    // re-enter _state->mutex on early return or swap.
    UrmaConnectionHandle previous;
    auto connection =
        std::make_shared<UrmaExclusiveConnection>(options, _state);
    // Register before initialization outside any provider-wide lock so
    // concurrent handshakes initialize in parallel and Shutdown still sees
    // in-progress creates.
    {
        BAIDU_SCOPED_LOCK(_state->mutex);
        if (!_state->initialized.load(butil::memory_order_acquire) ||
            _state->stopping.load(butil::memory_order_acquire)) {
            errno = ESHUTDOWN;
            return -1;
        }
        _state->connections.emplace(connection.get(), connection);
    }
    if (connection->Initialize() != 0) {
        if (_state->stopping.load(butil::memory_order_acquire)) {
            errno = ESHUTDOWN;
        }
        return -1;
    }
    {
        BAIDU_SCOPED_LOCK(_state->mutex);
        if (_state->stopping.load(butil::memory_order_acquire)) {
            errno = ESHUTDOWN;
            return -1;
        }
        previous.swap(*out);
        *out = connection;
    }
    return 0;
}

bool UrmaExclusiveConnectionProvider::Shutdown() {
    if (RunningOnPoller()) {
        errno = EDEADLK;
        return false;
    }
    BAIDU_SCOPED_LOCK(_state->shutdown_mutex);
    std::vector<UrmaConnectionHandle> live;
    {
        // Serialize stopping with Initialize()/Prepare(), then release both
        // locks before closing connections or joining pollers.
        BAIDU_SCOPED_LOCK(_state->creation_mutex);
        BAIDU_SCOPED_LOCK(_state->mutex);
        _state->stopping.store(true, butil::memory_order_release);
        for (auto& kv : _state->connections) {
            if (auto connection = kv.second.lock()) {
                live.push_back(std::move(connection));
            }
        }
    }
    for (auto& connection : live)
        connection->Close();
    live.clear();
    for (size_t tag = 0; tag < _state->poller_groups.size(); ++tag) {
        ReleasePollingMode(static_cast<bthread_tag_t>(tag));
    }
    _state->StopReclaim();
    if (_state->live_connections.load(butil::memory_order_acquire) != 0 ||
        _state->active_reclaims.load(butil::memory_order_acquire) != 0)
        return false;
    // No connection destructor or runtime reclaimer can mutate retirement
    // after live_connections and active_reclaims reach zero. Keep deleters
    // outside mutex, and continue cleaning remaining records even if one fails.
    bool all_released = true;
    UrmaExclusiveResources** prev = &_state->prepared_resources;
    while (*prev) {
        UrmaExclusiveResources* resources = *prev;
        if (resources->Release()) {
            *prev = resources->next;
            delete resources;
            --_state->prepared_resource_count;
        } else {
            all_released = false;
            prev = &resources->next;
        }
    }
    _state->ReclaimRetiredResources();
    BAIDU_SCOPED_LOCK(_state->mutex);
    return all_released && _state->retired_resources.empty() &&
           _state->failed_resources.empty();
}

void UrmaExclusiveConnection::DeliverReceivedBytes(SocketUniquePtr& socket,
                                          butil::IOBuf data,
                                          const UrmaConnectionCallbacks& callbacks) {
    if (!callbacks.on_bytes(socket, this, data.movable())) return;
    callbacks.on_input_ready(socket, nullptr);
}

int CreateExclusiveUrmaConnectionProvider(std::unique_ptr<UrmaConnectionProvider>* out) {
    if (!out) { errno = EINVAL; return -1; }
    out->reset(new UrmaExclusiveConnectionProvider);
    return 0;
}

bool DrainOrphanExclusiveUrmaResources() {
    auto* reclaimer = OrphanResourceReclaimer::InstanceIfCreated();
    return !reclaimer || reclaimer->DrainForGlobalRelease();
}

bool HasPendingOrphanExclusiveUrmaResources() {
    auto* reclaimer = OrphanResourceReclaimer::InstanceIfCreated();
    return reclaimer && reclaimer->HasPending();
}

bool HasFailedOrphanExclusiveUrmaResources() {
    auto* reclaimer = OrphanResourceReclaimer::InstanceIfCreated();
    return reclaimer && reclaimer->HasFailed();
}

void InjectExclusiveReclaimScheduleFailureForTest(int timer_add_failures,
                                                  int bthread_start_failures) {
    g_fail_reclaim_timer_add.store(timer_add_failures,
                                   butil::memory_order_release);
    g_fail_reclaim_bthread_start.store(bthread_start_failures,
                                       butil::memory_order_release);
}

}  // namespace urma
}  // namespace brpc
#endif  // BRPC_WITH_URMA
