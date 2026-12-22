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

#ifndef BRPC_RDMA_HELPER_H
#define BRPC_RDMA_HELPER_H

#if BRPC_WITH_RDMA

#include <infiniband/verbs.h>
#include <string>
#include <functional>
#include "brpc/rdma/block_pool.h"
#include "bthread/types.h"
#include "butil/iobuf.h"

namespace brpc {
namespace rdma {

// Initialize RDMA at startup before concurrent IOBuf use. Installs the
// process-wide block allocators and exits on failure.
void GlobalRdmaInitializeOrDie();

// Initialize RDMA polling mode with tag
bool InitPollingModeWithTag(bthread_tag_t tag,
                            std::function<void(void)> callback = nullptr,
                            std::function<void(void)> init_fn = nullptr,
                            std::function<void(void)> release_fn = nullptr);

void ReleasePollingModeWithTag(bthread_tag_t tag);

// Register the given base address for local writes only. Return its lkey, or 0
// on failure, including if the provider assigns lkey == 0. If the return value
// is 0 and errno is EBUSY, rollback failed and the range is still registered.
// Keep the buffer alive and retry TryDeregisterMemoryForRdma(buf) until it
// succeeds before freeing or reusing the buffer. This overload reports EAGAIN
// for EBUSY from the registration provider. Prefer RegisterLocalMemoryForRdma
// to accept zero keys. A second registration at the same address
// requires deregistration first. Supply the lkey to append_user_data_with_meta
// when wrapping a subrange; for blocks wrapping the registration base, SEND
// can look up the current MR.
uint32_t RegisterMemoryForRdma(void* buf, size_t len);

// Register the entire range for local writes only. Sets *lkey and returns 0 on
// success (even if *lkey is 0), or returns a positive errno on failure.
// Attach to IOBuf via append_user_data_with_rdma_keys(..., RdmaAccess::LOCAL_ONLY)
// so a zero lkey is preserved.
int RegisterLocalMemoryForRdma(void* buf, size_t len, uint32_t* lkey);

// Register the entire range for local writes and remote READ. Return both keys
// and set *error to 0 on success. Either key may be zero. On failure set *error
// to a positive errno value and return {}. Supply a nonnull error pointer and
// keep the range registered while in use.
butil::IOBuf::MemoryRegistration RegisterMemoryForRdma(void* buf, size_t len, int* error);

// Deregister buf once and return 0 on success or a positive errno on failure
// (retaining the MR entry on verbs failure so the owner may retry).
int TryDeregisterMemoryForRdma(void* buf);

// Invoke free_memory only after successfully deregistering base. Skip the
// callback for unknown or already reclaimed addresses, including when the
// registration map is unavailable. While RDMA is active, offload to a
// background bthread or, if scheduling fails, a pthread. After shutdown,
// outstanding registrations are released synchronously. Do not hold locks
// needed by free_memory. If both scheduling attempts or deregistration fail,
// the range and its owner stay pinned to prevent reuse while registered.
void ReleaseRegisteredMemory(void* base, std::function<void(void*)> free_memory);

// Deregister a malloc-backed oversized appender block and free it off the CQ
// thread (its last SEND reference may drop during CQ polling).
void ReclaimRegisteredAppenderBlock(void* base);

// Best-effort synchronous deregistration.
void DeregisterMemoryForRdma(void* buf);

// Add user memory to the RDMA block pool when
// --rdma_memory_pool_user_specified_memory is enabled.
// `region_base` must be 4096-byte aligned; `region_size` is in MB.
// bRPC takes ownership: on failure the 3-arg overload calls free(region_base).
// Use the 4-arg overload with a custom (or empty) `options.deleter` for
// non-malloc memory (e.g., mmap, hugepages, cudaMallocHost).
void* UserExtendBlockPool(void* region_base, size_t region_size,
                          int block_type);
void* UserExtendBlockPool(void* region_base, size_t region_size,
                          int block_type,
                          const ExtendBlockPoolOptions& options);

// Get global RDMA context
ibv_context* GetRdmaContext();

// Get global RDMA protection domain
ibv_pd* GetRdmaPd();

// Return the lkey registered at exact base address buf, or 0 if not currently
// active (cannot distinguish unregistered memory from a valid zero lkey).
uint32_t GetLKey(void* buf);

// Return GID Index
uint8_t GetRdmaGidIndex();

// Return Global GID
ibv_gid GetRdmaGid();

// Return Global LID
uint16_t GetRdmaLid();

// Return active MTU of the RDMA port (IBV_MTU_256 .. IBV_MTU_4096).
uint32_t GetRdmaActiveMtu();

// Return suggested comp vector for CQ
int GetRdmaCompVector();

// Return current port number used
uint8_t GetRdmaPortNum();

// Get max_sge supported by the device
int GetRdmaMaxSge();

// Get the vendor ID of the device
uint32_t GetRdmaVendorId();

// Get suggested comp_vector for a new CQ
int GetCompVector();

// If the RDMA environment is available
bool IsRdmaAvailable();

// Whether the startup configuration and the selected device support SRQ.
bool IsSrqAvailable();

// Disable RDMA in the remaining lifetime of the process
void GlobalDisableRdma();

// If the given protocol supported by RDMA
bool SupportedByRdma(std::string protocol);

}  // namespace rdma
}  // namespace brpc
#else
namespace brpc {
namespace rdma {

// Initialize RDMA environment
// Exit if failed
void GlobalRdmaInitializeOrDie();

}  // namespace rdma
}  // namespace brpc
#endif  // if BRPC_WITH_RDMA

#endif  // BRPC_RDMA_HELPER_H
