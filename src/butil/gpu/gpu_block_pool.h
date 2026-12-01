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
#ifndef BUTIL_GPU_GPU_BLOCK_POOL_H
#define BUTIL_GPU_GPU_BLOCK_POOL_H

#if BRPC_WITH_GDR

#include <infiniband/verbs.h>
#include <sys/types.h>
#include <stdint.h>
#include <linux/types.h>
#include <string>
#include <vector>
#include <mutex>
#include <atomic>
#include "butil/containers/hash_tables.h"
#include "butil/logging.h"
#include "butil/memory/singleton.h"
#include <cuda_runtime.h>
#include "cuda.h"

namespace butil {
namespace gdr {

size_t GetGdrBlockSize();
void* get_gpu_mem(int gpu_id, int64_t gpu_mem_size);
void* get_cpu_mem(int gpu_id, int64_t cpu_mem_size);

// RAII guard that makes `gpu_id' the current CUDA device of the calling host
// thread and restores the previous one on destruction.
//
// cudaSetDevice is per-host-thread state, but brpc's bthreads migrate between
// pthreads, so the current device of the calling thread is unpredictable (a
// worker that never touched CUDA defaults to device 0). Every CUDA call that
// depends on the current device must therefore run under this guard, so that
// (1) the call targets this pool's device and (2) a (possibly user-owned)
// thread's device state is left exactly as it was found.
//
// The guard is a no-op when the calling thread is already on `gpu_id'.
// `ok()' reports whether the switch (and later the restore) succeeded; on
// failure the thread may be left on the wrong device, so callers must not
// issue device-dependent CUDA calls and should report the error instead.
class ScopedCudaDevice {
public:
    explicit ScopedCudaDevice(int gpu_id) {
        int current = -1;
        if (cudaGetDevice(&current) != cudaSuccess) {
            // Without knowing the current device we cannot restore it; assume
            // the default device 0 so a later destructor still has a target.
            current = 0;
            _ok = false;
        }
        if (current == gpu_id) {
            // Already on the right device: nothing to switch and nothing to
            // restore, so the thread state is trivially preserved.
            return;
        }
        _saved = current;
        if (cudaSetDevice(gpu_id) != cudaSuccess) {
            LOG(ERROR) << "Fail to set cuda device to " << gpu_id;
            _ok = false;
        }
    }

    ~ScopedCudaDevice() {
        if (_saved < 0) {
            return;
        }
        if (cudaSetDevice(_saved) != cudaSuccess) {
            // The caller's thread now points at the wrong device; report it
            // loudly because every later CUDA call on this thread is suspect.
            LOG(ERROR) << "Fail to restore cuda device to " << _saved;
        }
    }

    ScopedCudaDevice(const ScopedCudaDevice&) = delete;
    ScopedCudaDevice& operator=(const ScopedCudaDevice&) = delete;

    // True when the thread is on the requested device and the previous device
    // was recorded for restoration.
    bool ok() const { return _ok; }

private:
    // Device the thread was on before the switch; -1 when no switch happened.
    int _saved {-1};
    bool _ok {true};
};

bool InitGPUBlockPool(int gpu_id, ibv_pd* pd);

struct Region {
    Region() { start = 0; aligned_start = 0;}
    uintptr_t start;
    uintptr_t aligned_start;

    size_t size;
    size_t aligned_size;
    size_t blockCount;
    struct ibv_mr *mr {nullptr};
};

struct BlockHeader {
    BlockHeader() { addr = nullptr; next = nullptr;}
    void Reset() { addr = nullptr; next = nullptr; }
    void* addr;
    BlockHeader* next;
};

class BlockPoolAllocator {
  private:
    int _gpu_id;
    bool _on_gpu;
    ibv_pd* _pd {nullptr};

    const size_t BLOCK_SIZE;
    const size_t REGION_SIZE;

    BlockHeader* _free_list;
    int _region_num {0};
    std::vector<Region> _regions;
    std::mutex _pool_mutex;

    // stat
    size_t _total_allocated;
    size_t _total_deallocated;
    size_t _peak_usage;

  public:
    explicit BlockPoolAllocator(int gpuId,
                                bool onGpu, ibv_pd* ibvPd,
                                size_t blockSize, size_t regionSize);

    ~BlockPoolAllocator();

    // All CUDA work (freeing the regions, allocating them on demand) happens
    // under ScopedCudaDevice, so it targets `_gpu_id' and leaves the calling
    // thread's current device untouched.
    void* AllocateRaw(size_t num_bytes);

    void DeallocateRaw(void* ptr);

    void printStatistics() const;

    int64_t getCurrentUsage() const {
      return _total_allocated - _total_deallocated;
    }

    int64_t getTotalMemory() const {
      return _region_num * REGION_SIZE;
    }

    int64_t get_block_size() const {
      return BLOCK_SIZE;
    }

    Region* GetRegion(const void* buf);

    uint32_t get_lkey(const void* buf);

  private:
    // Extend the pool by one region.
    // Returns 0 on success; -1 on failure (e.g. allocation/registration error,
    // or max regions reached) with errno/LOG set. Does NOT abort the process.
    int extendRegion();
};

class GPUStreamPool {
public:
    explicit GPUStreamPool(int gpu_id);

    ~GPUStreamPool();

    GPUStreamPool(const GPUStreamPool&) = delete;
    GPUStreamPool& operator=(const GPUStreamPool&) = delete;

    void fast_d2h(std::vector<void*>& src_list, std::vector<int64_t>& length_list, void* dst);

    void fast_d2d(std::vector<void*>& src_list, std::vector<int64_t>& length_list, void* dst);

    static constexpr int kMaxConcurrent = 32;
private:
    int _gpu_id {-1};
    std::atomic<int64_t> _d2h_cnt {0};
    std::atomic<int64_t> _d2d_cnt {0};
    std::mutex _d2h_locks[kMaxConcurrent];
    std::mutex _d2d_locks[kMaxConcurrent];
    std::mutex _d2h_lb_lock;
    std::mutex _d2d_lb_lock;
    std::vector<cudaStream_t> _d2h_streams;
    std::vector<cudaStream_t> _d2d_streams;
};

class BlockPoolAllocators {
public:
    // Returns the process-wide leaky singleton instance. Created on first
    // access via butil::Singleton and intentionally never destroyed (GPU/RDMA
    // resources outlive normal static destructors).
    static BlockPoolAllocators* GetInstance();

    BlockPoolAllocators() {}
    ~BlockPoolAllocators() {}

    void init(int gpu_id, ibv_pd* pd, size_t gpu_block_size);

    BlockPoolAllocator* get_gpu_allocator() {
        return _gpu_mem_alloc;
    }

    BlockPoolAllocator* get_cpu_allocator() {
        return _cpu_mem_alloc;
    }

    GPUStreamPool* get_gpu_stream_pool() {
        return _gpu_stream_pool;
    }

private:
    // Allow DefaultSingletonTraits::New() to construct the instance.
    friend struct DefaultSingletonTraits<BlockPoolAllocators>;

    BlockPoolAllocator* _gpu_mem_alloc {nullptr};
    BlockPoolAllocator* _cpu_mem_alloc {nullptr};
    GPUStreamPool*      _gpu_stream_pool {nullptr};
};
}
}

#endif // BRPC_WITH_GDR

#endif
