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

#ifndef BRPC_READ_HANDLE_H
#define BRPC_READ_HANDLE_H

#include <stdint.h>
#include <memory>
#include <utility>
#include "butil/atomicops.h"
#include "butil/iobuf.h"
#include "butil/macros.h"

namespace brpc {

#if BRPC_WITH_RDMA || BRPC_WITH_URMA
// Shared by the transport and one message consumer. A transport can extend
// this state with its own allocation, queue and transfer bookkeeping.
struct ReadCompletion {
    enum State : uint32_t {
        SLOT_PENDING = 0,
        SLOT_WAITING = 1,
        SLOT_READY = 2,
        SLOT_FAILED = 3,
    };

    ReadCompletion() = default;
    DISALLOW_COPY_AND_ASSIGN(ReadCompletion);

    ~ReadCompletion();

    // Allocate `status_butex` on first use and reset the completion to
    // SLOT_PENDING. Callers must clear `target` when recycling a completion and
    // call Init() before publishing a new transfer to either side.
    bool Init();
    void Signal(State target_state);

    // Synchronizes the transport and the consumer in WaitAndTake().
    //
    //                        WaitAndTake(): CAS(acq_rel)
    //   SLOT_PENDING(0) --------------------------------> SLOT_WAITING(1)
    //          |                                                 |
    //          | Signal(): CAS(acq_rel)                          | Signal(): CAS(acq_rel)
    //          | (fast path: no butex_wake)                      | + butex_wake(nosignal) + flush
    //          v                                                 v
    //   SLOT_READY(2) / SLOT_FAILED(3) <-------------------------+
    //
    // Terminal states (SLOT_READY / SLOT_FAILED) are sticky until the slot is
    // recycled. Producers publish `target` and `allocation_error` before the
    // acq_rel CAS; the consumer reads them after observing SLOT_READY(acquire).
    butil::atomic<uint32_t>* status_butex{nullptr};
    int allocation_error{0};
    butil::IOBuf target;
};

// Move-only consumer reference. Moving transfers ownership without
// incrementing the reference count of the transport's completion.
class ReadReceiveHandle {
public:
    ReadReceiveHandle() = default;
    explicit ReadReceiveHandle(std::shared_ptr<ReadCompletion> slot)
        : _slot(std::move(slot)) {}
    ReadReceiveHandle(ReadReceiveHandle&& other) noexcept = default;
    ReadReceiveHandle& operator=(ReadReceiveHandle&& other) noexcept = default;
    DISALLOW_COPY_AND_ASSIGN(ReadReceiveHandle);

    ~ReadReceiveHandle() = default;

    bool valid() const { return _slot != nullptr; }
    ReadCompletion* get() const { return _slot.get(); }

    // Consume the completion once. Success appends the bulk bytes to payload
    // or sets allocation_error on refusal. A transport failure returns false.
    bool WaitAndTake(butil::IOBuf* payload, int* allocation_error);
    void Reset() { _slot.reset(); }

private:
    std::shared_ptr<ReadCompletion> _slot;
};
#else
// Keep ordinary messages compact when no transport can defer READ delivery.
class ReadReceiveHandle {
public:
    bool valid() const { return false; }
    bool WaitAndTake(butil::IOBuf*, int*) { return true; }
    void Reset() {}
};
#endif

}  // namespace brpc

#endif  // BRPC_READ_HANDLE_H
