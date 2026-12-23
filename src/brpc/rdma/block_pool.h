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

#ifndef BRPC_RDMA_BLOCK_POOL_H
#define BRPC_RDMA_BLOCK_POOL_H

#if BRPC_WITH_RDMA

#include <functional>
#include <iosfwd>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

namespace brpc {
namespace rdma {

// This is used as a memory pool for RDMA. The reason why we use memory
// pool is that RDMA transmission requires data in a "registered" space.
// We first get a large bulk of memory by tcmalloc (or other memory
// allocator). Then we call ibv_reg_mr to register this bulk. Every time we
// want to use a piece of memory to send/recv with RDMA, we allocate it from
// memory pool instead of tcmalloc.
//
// It is called block_pool due to the unit of memory allocation is block,
// not byte. That means that when the caller wants to get a piece of
// memory smaller than the block size, the pool will still return a whole
// block for it. Apparently, this mechanism may introduce waste of memory.
// However, since in brpc the memory pool is only used by IOBuf, which
// always requires block allocation, we believe that block_pool is a better
// design than the byte-based memory pool.
//
// Because the initial size of block_pool (default: 1GB) may not enough, we
// hope that the pool is scalable, which means that it can be enlarged when
// there is no more memory in the pool. Therefore, we introduce the concept
// of region. Every bulk of memory got from tcmalloc is called a region.
// Each region is registered once; all blocks in that region share its keys.
//
// Since IOBuf supports different block size, the block_pool also supports
// several block sizes: 8KB(default), 64KB and 2MB. The block allocated to
// the caller is the block with minimum size which is larger than the
// applied size. For example, if the caller needs a buffer with a size of
// 9KB, block_pool will allocate a 64KB-block for it. Please remember that
// different-size blocks are in different regions.
//
// Currently, the block_pool supports 16 regions at most. If there is more than
// one region, the complexity of finding which region an address belongs to
// is O(n). Here n is the number of regions. In order to avoid race conditions
// among threads, we do not use more efficient search data structure.
// Therefore, DO NOT rely on the scalable feature of block_pool too much. The
// developper should estimate the consumption of memory used for RDMA in
// advance as possible as she/he can. Besides, if it is possible, please use
// one size of blocks only.
//
// The block_pool is thread-safe, so that the caller can call it in different
// threads. However, before calling allocation and deallocation, the caller
// must call initialization of the block_pool. Otherwise the behavior is
// undefined.

struct MemoryRegistration {
    uint32_t lkey{0};
    uint32_t rkey{0};
};

enum class RdmaAccess { LOCAL_ONLY, REMOTE_READ };

// Register a region and supply its RDMA keys. Return true on success.
// Zero is a valid value for either key.
using RegisterCallback = bool (*)(void*, size_t, RdmaAccess, MemoryRegistration*);

// Initialize the block pool. The access mode controls rkey availability.
bool InitBlockPool(RegisterCallback register_keys, RdmaAccess access);

typedef std::function<void(void*)> RegionDeleter;

struct ExtendBlockPoolOptions {
    // Releases `region_base` if extension fails (or in DestroyBlockPool()).
    // A region added successfully stays live for the rest of the process.
    // Defaults to `::free`; set empty if the caller keeps ownership.
    // Must not throw or call back into the block pool.
    RegionDeleter deleter = ::free;
};

// Add user memory to the block pool when --rdma_memory_pool_user_specified_memory
// is enabled. `region_base` must be 4096-byte aligned; `region_size` is in MB.
// bRPC takes ownership and releases `region_base` on failure via `free` (3-arg)
// or `options.deleter` (4-arg). Returns `region_base`, or nullptr with errno set.
void* ExtendBlockPoolByUser(void* region_base, size_t region_size, int block_type);
void* ExtendBlockPoolByUser(void* region_base, size_t region_size, int block_type,
                            const ExtendBlockPoolOptions& options);

// Allocate a buf with length at least @a size (require: size>0)
// Return the address allocated, nullptr if failed and errno is set.
void* AllocBlock(size_t size);

// Deallocate the buf (require: buf!=nullptr)
// Return 0 if success, -1 if failed and errno is set.
// If the given buf is not in any region, the errno is ERANGE.
int DeallocBlock(void* buf);

// Legacy helper returning the lkey of buf's pool region, or 0 if not found.
// Prefer GetPoolLKey(), which bounds-checks [buf, buf + size) and supports lkey == 0.
uint32_t GetRegionId(const void* buf);

// Query local or remote RDMA keys for [buf, buf + size) within a single region.
// GetPoolLKey checks both block_pool and SrqReceivePool; GetPoolRKey checks only
// block_pool and requires RdmaAccess::REMOTE_READ.
bool GetPoolLKey(const void* buf, size_t size, uint32_t* lkey);
bool GetPoolRKey(const void* buf, size_t size, uint32_t* rkey);

// Return the block size of given block type
// type=0: BLOCK_DEFAULT(8KB)
// type=1: BLOCK_LARGE(64KB)
// type=2: BLOCK_HUGE(2MB)
size_t GetBlockSize(int type);

size_t GetRdmaBlockSize();

int GetRdmaBlockType();

// Dump memory pool information
void DumpMemoryPoolInfo(std::ostream& os);

}  // namespace rdma
}  // namespace brpc

#endif  // if BRPC_WITH_RDMA

#endif  // BRPC_RDMA_BLOCK_POOL_H
