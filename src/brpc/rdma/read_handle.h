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

#ifndef BRPC_RDMA_READ_HANDLE_H
#define BRPC_RDMA_READ_HANDLE_H

#if BRPC_WITH_RDMA
#include <memory>
#include <utility>
#include "butil/iobuf.h"
#include "butil/macros.h"

namespace brpc {
namespace rdma {

struct ReceiveSlot;

// Move-only RAII handle owning one consumer reference to a pooled ReceiveSlot.
// Moving transfers ownership with zero atomic operations.
class ReadReceiveHandle {
public:
    ReadReceiveHandle() = default;
    explicit ReadReceiveHandle(std::shared_ptr<ReceiveSlot> slot)
        : _slot(std::move(slot)) {}
    ReadReceiveHandle(ReadReceiveHandle&& other) noexcept = default;
    ReadReceiveHandle& operator=(ReadReceiveHandle&& other) noexcept = default;
    DISALLOW_COPY_AND_ASSIGN(ReadReceiveHandle);

    ~ReadReceiveHandle() = default;

    bool valid() const { return _slot != nullptr; }
    ReceiveSlot* get() const { return _slot.get(); }

    // Wait on the slot's 4-state status_butex until DMA completes or is refused,
    // or the connection fails. Appends the completed target to *payload once.
    bool WaitAndTake(butil::IOBuf* payload, int* allocation_error);
    void Reset() { _slot.reset(); }

private:
    std::shared_ptr<ReceiveSlot> _slot;
};

}  // namespace rdma
}  // namespace brpc
#endif  // BRPC_WITH_RDMA

#endif  // BRPC_RDMA_READ_HANDLE_H
