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

#include "brpc/read_handle.h"

#if BRPC_WITH_RDMA || BRPC_WITH_URMA
#include "bthread/butex.h"
#include "bthread/unstable.h"

namespace brpc {

bool ReadCompletion::Init() {
    if (status_butex == nullptr) {
        status_butex = bthread::butex_create_checked<butil::atomic<uint32_t>>();
        if (status_butex == nullptr) {
            return false;
        }
    }
    allocation_error = 0;
    status_butex->store(SLOT_PENDING, butil::memory_order_relaxed);
    return true;
}

ReadCompletion::~ReadCompletion() {
    if (status_butex != nullptr) {
        bthread::butex_destroy(status_butex);
    }
}

void ReadCompletion::Signal(State target_state) {
    uint32_t s = status_butex->load(butil::memory_order_relaxed);
    while (s == SLOT_PENDING || s == SLOT_WAITING) {
        if (status_butex->compare_exchange_weak(
                s, target_state,
                butil::memory_order_acq_rel, butil::memory_order_relaxed)) {
            if (s == SLOT_WAITING) {
                // Let the transport finish processing completions before
                // switching to the message handler on this worker.
                bthread::butex_wake(status_butex, /*nosignal=*/true);
                bthread_flush();
            }
            break;
        }
    }
}

bool ReadReceiveHandle::WaitAndTake(butil::IOBuf* payload, int* allocation_error) {
    if (_slot == nullptr) {
        return true;
    }
    uint32_t s = _slot->status_butex->load(butil::memory_order_acquire);
    while (s == ReadCompletion::SLOT_PENDING || s == ReadCompletion::SLOT_WAITING) {
        if (s == ReadCompletion::SLOT_PENDING) {
            if (!_slot->status_butex->compare_exchange_weak(
                    s, ReadCompletion::SLOT_WAITING,
                    butil::memory_order_acq_rel, butil::memory_order_acquire)) {
                continue;
            }
            s = ReadCompletion::SLOT_WAITING;
        }
        bthread::butex_wait(_slot->status_butex, ReadCompletion::SLOT_WAITING, nullptr);
        s = _slot->status_butex->load(butil::memory_order_acquire);
    }
    bool ok = (s == ReadCompletion::SLOT_READY);
    if (ok) {
        *allocation_error = _slot->allocation_error;
        if (*allocation_error == 0) {
            payload->append(_slot->target.movable());
        }
    }
    Reset();
    return ok;
}

}  // namespace brpc
#endif  // BRPC_WITH_RDMA || BRPC_WITH_URMA
