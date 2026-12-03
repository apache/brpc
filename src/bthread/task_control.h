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

// bthread - An M:N threading library to make applications more concurrent.

// Date: Tue Jul 10 17:40:58 CST 2012

#ifndef BTHREAD_TASK_CONTROL_H
#define BTHREAD_TASK_CONTROL_H

#ifndef NDEBUG
#include <iostream>                             // std::ostream
#endif
#include <signal.h>
#include <stddef.h>                             // size_t
#include <vector>
#include <array>
#include <memory>
#include "butil/atomicops.h"                     // butil::atomic
#include "bvar/bvar.h"                          // bvar::PassiveStatus
#include "bthread/task_tracer.h"
#include "bthread/task_meta.h"                  // TaskMeta
#include "bthread/work_stealing_queue.h"        // WorkStealingQueue
#include "bthread/parking_lot.h"

DECLARE_int32(task_group_ntags);
namespace bthread {

class TaskGroup;
struct CumulatedWithTagArgs;

// True while this pthread is running a registered worker startup hook.
bool IsInWorkerStartHook();

// Control all task groups
class TaskControl {
friend class TaskGroup;
friend void wait_for_butex(void*);
#ifdef BRPC_BTHREAD_TRACER
friend bthread_t init_for_pthread_stack_trace();
#endif // BRPC_BTHREAD_TRACER

public:
    TaskControl();
    ~TaskControl();

    // Check before allocating per-tag storage in the constructor.
    static bool validate_startup_config(int initial_concurrency);

    // All initial workers are normal workers. Only configuration errors
    // detected before resource initialization may be retried.
    int init(int initial_concurrency);

    size_t tag_count() const { return _tagged_ngroup.size(); }

    bool valid_tag(bthread_tag_t tag) const {
        return tag >= BTHREAD_TAG_DEFAULT && static_cast<size_t>(tag) < tag_count();
    }
    
    // Create a TaskGroup in this control.
    TaskGroup* create_group(bthread_tag_t tag);

    // Steal a task from a "random" group.
    bool steal_task(bthread_t* tid, size_t* seed, size_t offset);

    // Tell other groups that `n' tasks was just added to caller's runqueue
    void signal_task(int num_task, bthread_tag_t tag);

    // Stop and join worker threads in TaskControl.
    void stop_and_join();
    
    // Get # of normal workers, excluding reservations. This is the current
    // count, which may be below `-bthread_concurrency` during lazy growth.
    int normal_concurrency() const {
        return _normal_concurrency.load(butil::memory_order_acquire);
    }

    int normal_concurrency(bthread_tag_t tag) const {
        return _tagged_normal_concurrency[tag].load(butil::memory_order_acquire);
    }

    // Zero disables lazy growth. Only update under g_task_control_mutex.
    int lazy_concurrency_limit() const {
        return _lazy_concurrency_limit.load(butil::memory_order_relaxed);
    }

    void set_lazy_concurrency_limit(int limit) {
        _lazy_concurrency_limit.store(limit, butil::memory_order_relaxed);
    }

    // Get # of extra workers reserved for blocking loops, such as event
    // dispatchers and epoll threads. See `add_reserved_workers()`.
    int reserved_concurrency() const {
        return _reserved_concurrency.load(butil::memory_order_acquire);
    }

    int reserved_concurrency(bthread_tag_t tag) const {
        return _tagged_reserved_concurrency[tag].load(
                butil::memory_order_acquire);
    }

    // Get total # of worker threads (normal + reserved). Hold
    // `g_task_control_mutex` when using this total to decide on worker growth.
    int concurrency() const {
        return normal_concurrency() + reserved_concurrency();
    }

    int concurrency(bthread_tag_t tag) const {
        return normal_concurrency(tag) + reserved_concurrency(tag);
    }

    void print_rq_sizes(std::ostream& os);

    double get_cumulated_worker_time();
    double get_cumulated_worker_time(bthread_tag_t tag);
    int64_t get_cumulated_switch_count();
    int64_t get_cumulated_signal_count();

    // [Not thread safe] Add more worker threads under `g_task_control_mutex`.
    // Count them as reserved when `reserved` is true, or normal otherwise.
    // Normal and reserved workers have separate per-tag limits:
    // `BTHREAD_MAX_CONCURRENCY` and `BTHREAD_MAX_RESERVED_CONCURRENCY`.
    // Return the number of workers added, which may be less than `num`.
    int add_workers(int num, bthread_tag_t tag, bool reserved);

    // [Not thread safe] Add `num` worker threads of `tag` and mark them as
    // reserved, so that they don't count towards the concurrency configured
    // via `bthread_setconcurrency*()`. The accumulated reservation of a tag is
    // limited to `BTHREAD_MAX_RESERVED_CONCURRENCY`.
    // Return the number of workers added, which may be less than `num`.
    int add_reserved_workers(int num, bthread_tag_t tag) {
        return add_workers(num, tag, true);
    }

    // Choose one TaskGroup (randomly right now).
    // After successful init(), a valid tag always has a group.
    TaskGroup* choose_one_group(bthread_tag_t tag);

    // Parse FLAGS_cpu_set into _tag_cpus.  Two formats are accepted:
    //   Legacy (all tags share one set): "0-3,5,7"
    //   Per-tag:  "0:0-3,5,7;1:6-9,4"
    // Tags not mentioned get an empty cpu list (= no binding).
    // Returns -1 on parse error.
    int parse_cpuset(const std::string& value);

    static void bind_thread_to_cpu(pthread_t pthread, unsigned cpu_id);

#ifdef BRPC_BTHREAD_TRACER
    // A stacktrace of bthread can be helpful in debugging.
    void stack_trace(std::ostream& os, bthread_t tid);
    std::string stack_trace(bthread_t tid);
#endif // BRPC_BTHREAD_TRACER

    void push_ed_priority_queue(
            bthread_tag_t tag, int priority_index, bthread_t tid) {
        ed_priority_queue(tag, priority_index).push(tid);
    }

    std::vector<bthread_t> get_living_bthreads();

private:
    // Keep group storage stable for lock-free readers in `steal_task()`.
    typedef std::array<TaskGroup*, BTHREAD_MAX_CONCURRENCY +
                                  BTHREAD_MAX_RESERVED_CONCURRENCY> TaggedGroups;
    typedef std::array<ParkingLot, BTHREAD_MAX_PARKINGLOT> TaggedParkingLot;
    // Add/Remove a TaskGroup.
    // Returns 0 on success, -1 otherwise.
    int _add_group(TaskGroup*, bthread_tag_t tag);
    int _destroy_group(TaskGroup*);

    // Tag group
    TaggedGroups& tag_group(bthread_tag_t tag) { return _tagged_groups[tag]; }

    // Tag ngroup
    butil::atomic<size_t>& tag_ngroup(int tag) { return _tagged_ngroup[tag]; }

    // Tag parking slot
    TaggedParkingLot& tag_pl(bthread_tag_t tag) { return _tagged_pl[tag]; }

    // Priority queue for a specific ED within a tag
    WorkStealingQueue<bthread_t>& ed_priority_queue(
            bthread_tag_t tag, int index) {
        return _ed_priority_queues[
            static_cast<size_t>(tag) * _ed_priority_queue_num_of_each_tag + index];
    }

    int init_ed_priority_queues();

    static void delete_task_group(void* arg);

    // BTHREAD_TAG_INVALID distributes initial workers round-robin.
    int start_workers(int num, bthread_tag_t tag, bool reserved);
    static void* worker_thread(void* task_control);

    template <typename F>
    void for_each_task_group(F const& f);

    bvar::LatencyRecorder& exposed_pending_time();
    bvar::LatencyRecorder* create_exposed_pending_time();
    bvar::Adder<int64_t>& tag_nworkers(bthread_tag_t tag);
    bvar::Adder<int64_t>& tag_nbthreads(bthread_tag_t tag);

    std::vector<butil::atomic<size_t>> _tagged_ngroup;
    std::vector<TaggedGroups> _tagged_groups;
    butil::Mutex _modify_group_mutex;

    bool _init_started{false};
    butil::atomic<bool> _init;  // Allow bvar sampling after startup completes.
    bool _stop;
    size_t _runqueue_capacity;
    butil::atomic<int> _lazy_concurrency_limit{0};
    // Independent normal and reserved counts, globally and per tag.
    // After `init()`, only grow under `g_task_control_mutex`. Derive the total
    // from these two counts instead of maintaining a third set of counters.
    butil::atomic<int> _normal_concurrency;
    std::vector<butil::atomic<int>> _tagged_normal_concurrency;
    butil::atomic<int> _reserved_concurrency;
    std::vector<butil::atomic<int>> _tagged_reserved_concurrency;
    std::vector<pthread_t> _workers;
    bvar::Adder<int64_t> _nworkers;
    butil::Mutex _pending_time_mutex;
    butil::atomic<bvar::LatencyRecorder*> _pending_time;
    bvar::PassiveStatus<double> _cumulated_worker_time;
    bvar::PerSecond<bvar::PassiveStatus<double> > _worker_usage_second;
    bvar::PassiveStatus<int64_t> _cumulated_switch_count;
    bvar::PerSecond<bvar::PassiveStatus<int64_t> > _switch_per_second;
    bvar::PassiveStatus<int64_t> _cumulated_signal_count;
    bvar::PerSecond<bvar::PassiveStatus<int64_t> > _signal_per_second;
    bvar::PassiveStatus<std::string> _status;
    bvar::Adder<int64_t> _nbthreads;

    std::vector<std::unique_ptr<bvar::Adder<int64_t>>> _tagged_nworkers;
    std::vector<std::unique_ptr<CumulatedWithTagArgs>>
        _tagged_cumulated_worker_time_args;
    std::vector<std::unique_ptr<bvar::PassiveStatus<double>>>
        _tagged_cumulated_worker_time;
    std::vector<std::unique_ptr<bvar::PerSecond<bvar::PassiveStatus<double>>>>
        _tagged_worker_usage_second;
    std::vector<std::unique_ptr<bvar::Adder<int64_t>>> _tagged_nbthreads;

    bool _enable_priority_queue;
    int _ed_priority_queue_num_of_each_tag;
    std::vector<WorkStealingQueue<bthread_t>> _ed_priority_queues;

    size_t _pl_num_of_each_tag;
    std::vector<TaggedParkingLot> _tagged_pl;
    // Per-tag CPU binding lists.  _tag_cpus[tag] is the round-robin list of
    // CPU IDs to which workers of that tag are bound.  Empty means no binding.
    std::vector<std::vector<unsigned>> _tag_cpus;
    // Per-tag monotonic counter for round-robin CPU assignment.
    // Incremented once per worker created for that tag (in worker_thread).
    std::vector<butil::atomic<int>> _tag_next_worker_id;

#ifdef BRPC_BTHREAD_TRACER
    TaskTracer _task_tracer;
#endif // BRPC_BTHREAD_TRACER

};

inline bvar::LatencyRecorder& TaskControl::exposed_pending_time() {
    bvar::LatencyRecorder* pt = _pending_time.load(butil::memory_order_consume);
    if (!pt) {
        pt = create_exposed_pending_time();
    }
    return *pt;
}

inline bvar::Adder<int64_t>& TaskControl::tag_nworkers(bthread_tag_t tag) {
    return *_tagged_nworkers[tag];
}

inline bvar::Adder<int64_t>& TaskControl::tag_nbthreads(bthread_tag_t tag) {
    return *_tagged_nbthreads[tag];
}

template <typename F>
inline void TaskControl::for_each_task_group(F const& f) {
    if (_init.load(butil::memory_order_acquire) == false) {
        return;
    }
    for (size_t i = 0; i < _tagged_groups.size(); ++i) {
        auto ngroup = tag_ngroup(i).load(butil::memory_order_relaxed);
        auto& groups = tag_group(i);
        for (size_t j = 0; j < ngroup; ++j) {
            f(groups[j]);
        }
    }
}

}  // namespace bthread

#endif  // BTHREAD_TASK_CONTROL_H
