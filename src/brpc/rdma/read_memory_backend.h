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

#ifndef BRPC_RDMA_READ_MEMORY_BACKEND_H
#define BRPC_RDMA_READ_MEMORY_BACKEND_H

#if BRPC_WITH_RDMA

#include <cstddef>
#include <functional>

namespace brpc {
namespace rdma {

// Supplies raw storage for whole READ target regions (set both callbacks or
// neither). Callbacks may run concurrently. allocate returns at least bytes of
// writable memory (any alignment; the pool pads to align segments to page_size)
// or nullptr. free receives the original base pointer after NIC deregistration
// succeeds; if deregistration fails, free is skipped and kept pinned so any
// captured backing-storage owner outlives the pinned mapping.
// Neither callback may directly or indirectly destroy the owning allocator.
struct ReadTargetMemoryBackend {
    std::function<void*(size_t bytes)> allocate;
    std::function<void(void* base)> free;
};

}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_WITH_RDMA
#endif  // BRPC_RDMA_READ_MEMORY_BACKEND_H
