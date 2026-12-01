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

#if BRPC_WITH_GDR

#include <iostream>
#include <chrono>
#include <gflags/gflags.h>
#include <sys/stat.h>
#include "butil/fast_rand.h"
#include "gpu_block_pool.h"
namespace butil {
namespace gdr {
DEFINE_int32(gdr_block_size_kb, 512, "gdr block size in KB");
DEFINE_int32(max_gdr_regions, 32, "max num of gdr regions");

#define CHECK_CUDA(call)  \
do {                                                                     \
    auto _sts = (call);                                                    \
    if (_sts != cudaSuccess) {                                             \
        LOG(FATAL) << " cuda error:"                                       \
        << (cudaGetErrorString(_sts)) << std::string(" at ")    \
        << __FILE__ << ": " << __LINE__;                        \
    }                                                                      \
} while (0);

// Returns the GPU block size in bytes derived from FLAGS_gdr_block_size_kb.
// Returns 0 if the flag is invalid (<= 0 KB, or a byte size no larger than
// the 32-byte iobuf block header): BlockPoolAllocator divides region_size
// by block_size (division by zero on 0), and a block no larger than the
// iobuf block header would make the recv block size underflow. Callers
// (GlobalGdrInitializeOrDieImpl / RdmaEndpoint::GlobalGdrInitialize) must
// treat 0 as a fatal configuration error.
size_t GetGdrBlockSize() {
    const int64_t block_size =
        static_cast<int64_t>(FLAGS_gdr_block_size_kb) * 1024;
    if (FLAGS_gdr_block_size_kb <= 0 || block_size <= 32 /* IOBUF_BLOCK_HEADER_LEN */) {
        LOG(ERROR) << "Invalid gdr_block_size_kb=" << FLAGS_gdr_block_size_kb
                   << " (must be a positive value whose byte size is larger"
                   << " than the 32-byte iobuf block header)";
        return 0;
    }
    return static_cast<size_t>(block_size);
}

// NOTE: both helpers are called from extendRegion() (and thus from
// AllocateRaw) while a ScopedCudaDevice already made `gpu_id' current and
// recorded the caller's previous device. They must therefore NOT switch
// devices themselves -- a nested switch would overwrite the recorded previous
// device and leak this pool's device into the calling thread -- and they must
// not call cudaSetDevice on the way out either. Keeping them switch-free is
// what makes the "restore the caller's device" guarantee hold for the whole
// pool, including the path where the region allocation fails.
void* get_gpu_mem(int gpu_id, int64_t gpu_mem_size) {
    void *d_data;

    LOG(INFO) << "try to alloc " << gpu_mem_size << " bytes from gpu " << gpu_id;

    CHECK_CUDA(cudaMalloc(&d_data, gpu_mem_size));
    CHECK_CUDA(cudaDeviceSynchronize());
    return (void *)d_data;
}

void* get_cpu_mem(int gpu_id, int64_t cpu_mem_size) {
    LOG(INFO) << "try to alloc " << cpu_mem_size << " bytes from gpu " << gpu_id << "on host";

    void* mem = nullptr;

    CHECK_CUDA(cudaMallocHost(&mem, cpu_mem_size));

    CHECK_CUDA(cudaDeviceSynchronize());

    return mem;
}


BlockPoolAllocators* BlockPoolAllocators::GetInstance() {
    return ::Singleton<BlockPoolAllocators,
                       LeakySingletonTraits<BlockPoolAllocators>>::get();
}

void BlockPoolAllocators::init(int gpu_id, ibv_pd* pd, size_t gpu_block_size) {
    LOG(INFO) << "set GPU BlockPoolAllocator for " << gpu_id;
    size_t region_size = 1024LL * 1024 * 1024;
    _gpu_mem_alloc = new BlockPoolAllocator(gpu_id, true, pd, gpu_block_size, region_size);

    // The host-side pool hands out small fixed-size blocks for D2H copies.
    region_size = 32LL * 1024 * 1024;
    const size_t cpu_block_size = 512;
    _cpu_mem_alloc = new BlockPoolAllocator(gpu_id, false, pd, cpu_block_size, region_size);

    _gpu_stream_pool = new GPUStreamPool(gpu_id);
}

bool InitGPUBlockPool(int gpu_id, ibv_pd* pd) {
    // Route the GPU block size through GetGdrBlockSize(): it validates
    // FLAGS_gdr_block_size_kb (rejects <= 0 KB and byte sizes no larger than
    // the 32-byte iobuf block header, with int64 math so a huge flag cannot
    // overflow) and returns 0 on violation. Constructing BlockPoolAllocator
    // with a zero block size would divide by zero in REGION_SIZE and with an
    // undersized one would make the recv block size underflow, so treat 0 as
    // a fatal configuration error here. (GlobalGdrInitializeOrDieImpl
    // re-checks this before calling in, so the process normally exits before
    // reaching this point; this guard keeps InitGPUBlockPool safe standalone.)
    const size_t block_size = GetGdrBlockSize();
    if (block_size == 0) {
        LOG(ERROR) << "InitGPUBlockPool: invalid FLAGS_gdr_block_size_kb="
                   << FLAGS_gdr_block_size_kb
                   << "; refusing to initialize the GPU memory pool";
        errno = EINVAL;
        return false;
    }
    BlockPoolAllocators::GetInstance()->init(gpu_id, pd, block_size);
    return true;
}

class BlockHeaderList {
  public:
    BlockHeaderList() {
        objects_.reserve(kMaxObjects);
    }
    virtual ~BlockHeaderList() {
        for (size_t i = 0; i < objects_.size(); i++) {
            delete objects_[i];
      }
    }

    BlockHeader* New() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!objects_.empty()) {
                BlockHeader* result = objects_.back();
                objects_.pop_back();
                return result;
            }
        }
        return new BlockHeader;
    }
    void Release(BlockHeader* obj) {
        obj->Reset();
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (objects_.size() < kMaxObjects) {
                objects_.push_back(obj);
                return;
            }
        }
        delete obj;
    }

  private:
    static const int kMaxObjects = 100000;

    std::mutex mu_;
    std::vector<BlockHeader*> objects_;
};

static BlockHeaderList* get_bh_list() {
    static BlockHeaderList* bh_list = new BlockHeaderList();
    return bh_list;
}

BlockPoolAllocator::BlockPoolAllocator(int gpuId, bool onGpu, ibv_pd* ibvPd,
    size_t blockSize, size_t regionSize) :
    _gpu_id(gpuId)
    , _on_gpu(onGpu)
    , _pd(ibvPd)
    , BLOCK_SIZE(std::max(blockSize, sizeof(BlockHeader)))
    , REGION_SIZE((regionSize / blockSize) * blockSize)  // 对齐到块大小的倍数
    , _free_list(nullptr)
    , _region_num(0)
    , _total_allocated(0)
    , _total_deallocated(0)
    , _peak_usage(0) {
    _regions.resize(FLAGS_max_gdr_regions);
    LOG(INFO) << "Memory Pool initialized: block_size=" << BLOCK_SIZE 
      << ", region_size=" << REGION_SIZE  << ", max_gdr_regions=" << FLAGS_max_gdr_regions
      << ", gpu_id=" << _gpu_id << ", on_gpu=" << _on_gpu << ", pd=" << _pd;

    // The very first region is required at construction time; failure here is
    // fatal because the pool would be unusable.
    if (extendRegion() != 0) {
        LOG(FATAL) << "Failed to initialize GDR memory pool (first region) on gpu "
                   << _gpu_id << ", on_gpu " << _on_gpu;
    }
}

BlockPoolAllocator::~BlockPoolAllocator() {
#ifdef DEBUG
    printStatistics();
#endif

    // cudaFree/cudaFreeHost act on the calling thread's current device, which
    // is arbitrary for a bthread (it may be a worker that never touched
    // CUDA). Pin the thread to this pool's device for the frees and restore it
    // afterwards so the thread state is not polluted by a teardown.
    ScopedCudaDevice device_guard(_gpu_id);
    if (!device_guard.ok()) {
        LOG(ERROR) << "Fail to switch to cuda device " << _gpu_id
                   << " while destroying the memory pool (on_gpu " << _on_gpu
                   << "); the region memory may be freed on the wrong device";
    }

    for (int i = 0; i < FLAGS_max_gdr_regions; i++) {
        Region* r = &_regions[i];
        if (!r->mr) {
            continue;
        }

        LOG(INFO) << "try to free " << r->size << " bytes from gpu " << _gpu_id << ", _on_gpu " << _on_gpu;
        ibv_dereg_mr(r->mr);
        if (_on_gpu) {
            CHECK_CUDA(cudaFree(reinterpret_cast<void*>(r->start)));
        } else {
            CHECK_CUDA(cudaFreeHost(reinterpret_cast<void*>(r->start)));
        }
    }
}

// NOTE: _regions is written by extendRegion() under _pool_mutex (from
// AllocateRaw). Readers must hold _pool_mutex (or otherwise synchronize) so
// they cannot observe a half-published region (e.g. aligned_start set but
// mr still null) while another thread extends the pool.
Region* BlockPoolAllocator::GetRegion(const void* buf) {
    if (!buf) {
        errno = EINVAL;
        return nullptr;
    }
    Region* r = nullptr;
    uintptr_t addr = (uintptr_t)buf;
    for (int i = 0; i < FLAGS_max_gdr_regions; ++i) {
        if (_regions[i].aligned_start == 0) {
            break;
        }
        if (addr >= _regions[i].aligned_start &&
                addr < _regions[i].aligned_start + _regions[i].aligned_size) {
            r = &_regions[i];
            break;
        }
    }
    return r;
}

uint32_t BlockPoolAllocator::get_lkey(const void* buf) {
    // Hold _pool_mutex so GetRegion cannot race with a concurrent
    // extendRegion() publishing the next region entry.
    std::lock_guard<std::mutex> lock(_pool_mutex);
    Region* r = GetRegion(buf);
    if (!r) {
        LOG(ERROR) << "can not get a region for buf " << buf;
        return 0;
    }
    
    if (!r->mr) {
        LOG(FATAL) << "region has not been registered into rdma yet, addr:" << r->start;
        return 0;
    }

    return r->mr->lkey;
}

void* BlockPoolAllocator::AllocateRaw(size_t num_bytes) {
    if (num_bytes == 0) {
        return nullptr;
    }
    if (num_bytes > BLOCK_SIZE) {
        // A single block cannot satisfy the request; fail gracefully instead of
        // aborting the whole server.
        LOG(ERROR) << "try to alloc " << num_bytes
                   << " bytes, bigger than block_size " << BLOCK_SIZE;
        errno = ENOMEM;
        return nullptr;
    }

#ifdef DEBUG
    auto startTime = std::chrono::high_resolution_clock::now();
#endif

    std::lock_guard<std::mutex> lock(_pool_mutex);

    if (!_free_list) {
        if (extendRegion() != 0) {
            // Out of regions or registration failed; let the caller handle it.
            errno = ENOMEM;
            return nullptr;
        }
    }

    BlockHeader* block = _free_list;
    // The free list is only fed by extendRegion (addresses inside its own
    // region) and DeallocateRaw (validated there), so an address outside
    // every region must mean pool corruption. Validate BEFORE unlinking: a
    // failure after unlinking would drop the block from the free list with no
    // owner, leaking that block permanently and shrinking the pool a bit more
    // on every retry.
    if (GetRegion(block->addr) == nullptr) {
        LOG(ERROR) << "AllocateRaw: free-list address " << block->addr
                   << " does not belong to any region of the pool (gpu "
                   << _gpu_id << ", on_gpu " << _on_gpu << ")";
        errno = EFAULT;
        return nullptr;
    }
    _free_list = _free_list->next;

    void* addr = block->addr;
    get_bh_list()->Release(block);

    _total_allocated++;
    _peak_usage = std::max(_peak_usage, _total_allocated - _total_deallocated);

#ifdef DEBUG
    auto endTime = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::nanoseconds>(endTime - startTime);

    if (duration.count() > 1000) {
        LOG(INFO) << "Slow allocation: " << duration.count() << " ns";
    }
#endif

    return addr;
}

void BlockPoolAllocator::DeallocateRaw(void* ptr) {
    if (!ptr) return;

    std::lock_guard<std::mutex> lock(_pool_mutex);

    // Reject pointers that do not belong to this pool (mirrors the CPU-side
    // DeallocBlock, which fails with ERANGE for addresses outside every
    // region): a foreign pointer must not enter the free list, where it
    // would later be handed out as a normal pool block.
    if (GetRegion(ptr) == nullptr) {
        LOG(ERROR) << "DeallocateRaw: ptr " << ptr
                   << " does not belong to this memory pool (gpu "
                   << _gpu_id << ", on_gpu " << _on_gpu
                   << "); refusing to free it";
        errno = ERANGE;
        return;
    }

    BlockHeader* block = get_bh_list()->New();
    block->addr = ptr;
    block->next = _free_list;
    _free_list = block;

    _total_deallocated++;
}

void BlockPoolAllocator::printStatistics() const {
    LOG(INFO) << "=== Memory Pool Statistics ===";
    LOG(INFO) << "Total regions: " << _region_num
        << ", Total blocks allocated: " << _total_allocated
        << ", Total blocks deallocated: " << _total_deallocated
        << ", Current usage: " << (_total_allocated - _total_deallocated) << " blocks"
        << ", Peak usage: " << _peak_usage << " blocks"
        << ", Memory efficiency: "
        << (static_cast<double>(_total_allocated - _total_deallocated) /
                (_region_num * (REGION_SIZE / BLOCK_SIZE)) * 100)
        << "%";
}

int BlockPoolAllocator::extendRegion() {
    if (_region_num == FLAGS_max_gdr_regions) {
        LOG(ERROR) << "Gdr Memory pool reaches max regions (" << FLAGS_max_gdr_regions << ")";
        errno = ENOMEM;
        return -1;
    }

    auto startTime = std::chrono::high_resolution_clock::now();
    void* ptr = nullptr;
    void* aligned_ptr = nullptr;
    int alignment = 4096;

    // The region memory is allocated on this pool's device, which is not
    // necessarily the calling thread's current device (bthreads migrate
    // between pthreads). Pin the thread for the whole allocation and restore
    // its device on exit -- including the failure paths below, which free the
    // memory they just allocated on the same device.
    ScopedCudaDevice device_guard(_gpu_id);
    if (!device_guard.ok()) {
        LOG(ERROR) << "Fail to switch to cuda device " << _gpu_id
                   << " to extend the memory pool (on_gpu " << _on_gpu << ")";
        return -1;
    }

    if (_on_gpu) {
        ptr = get_gpu_mem(_gpu_id, REGION_SIZE);
    } else {
        ptr = get_cpu_mem(_gpu_id, REGION_SIZE);
    }
    if (ptr == nullptr) {
        LOG(ERROR) << "Failed to allocate region memory on gpu " << _gpu_id
                   << ", _on_gpu " << _on_gpu;
        return -1;
    }

    aligned_ptr = (void*)(((uintptr_t)ptr + alignment - 1) & ~(alignment - 1));

    int64_t aligned_bytes = REGION_SIZE;
    if (ptr != aligned_ptr) {
        uintptr_t region_end = uintptr_t(ptr) + REGION_SIZE;
        uintptr_t aligned_end_ptr = region_end & ~(alignment - 1);
        aligned_bytes = uintptr_t(aligned_end_ptr) - uintptr_t(aligned_ptr);
        LOG(WARNING) << "addr is not aligned with 4096: " << ptr << ", aligned_bytes: " << aligned_bytes
            << ", region_size: " << REGION_SIZE;
    }

    LOG(INFO) << "reg_mr for ptr: " << aligned_ptr << ", size:" << aligned_bytes;
    // IBV_ACCESS_RELAXED_ORDERING is only available on newer libibverbs; guard
    // it so the build does not break on older toolchains.
    int access_flags =
            IBV_ACCESS_LOCAL_WRITE |
            IBV_ACCESS_REMOTE_READ |
            IBV_ACCESS_REMOTE_WRITE;
#ifdef IBV_ACCESS_RELAXED_ORDERING
    access_flags |= IBV_ACCESS_RELAXED_ORDERING;
#endif
    auto mr = ibv_reg_mr(_pd, aligned_ptr, aligned_bytes, access_flags);

    if (!mr) {
        LOG(ERROR) << "Failed to register MR: " << strerror(errno)
            << ", _pd " << _pd << ", aligned_ptr:" << aligned_ptr;
        // Free the region memory we just allocated so it is not leaked.
        if (_on_gpu) {
            cudaFree(reinterpret_cast<void*>(ptr));
        } else {
            cudaFreeHost(reinterpret_cast<void*>(ptr));
        }
        return -1;
    } else {
        LOG(INFO) << "Success to register MR: "
            << ", _pd " << _pd << ", aligned_ptr:" << aligned_ptr;
    }

    LOG(INFO) << "try to init region, _region_num:" << _region_num;
    size_t blockCount = aligned_bytes / BLOCK_SIZE;
    Region* region = &_regions[_region_num++];
    region->start = (uintptr_t)ptr;
    region->aligned_start = (uintptr_t)aligned_ptr;
    region->mr = mr;
    region->size = REGION_SIZE;
    region->aligned_size = aligned_bytes;
    region->blockCount = blockCount;


    LOG(INFO) << "try to insert list, _free_list:" << _free_list << ", blockCount:" << blockCount;
    BlockHeader* lastBlock = nullptr;
    for (size_t i = 0; i < blockCount; ++i) {
        BlockHeader* block = get_bh_list()->New();
        block->addr = reinterpret_cast<void*>(static_cast<char*>(aligned_ptr) + i * BLOCK_SIZE);
        if (lastBlock != nullptr) {
            lastBlock->next = block;
        } else {
            _free_list = block;
        }
        lastBlock = block;
    }

    if (lastBlock) {
        lastBlock->next = nullptr;
    }

    auto endTime = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::nanoseconds>(endTime - startTime);

    LOG(INFO) << "Extended region #" << _region_num << ": " << blockCount 
        << " blocks (" << (REGION_SIZE / (1024 * 1024)) << " MB)" << ", _on_gpu " << _on_gpu
        << ", cost " << duration.count()  << " ns";
    return 0;
}

GPUStreamPool::GPUStreamPool(int gpu_id) :
                    _gpu_id(gpu_id) {
    // Streams are bound to the device that was current when they were created,
    // so create them on this pool's device; restore the caller's device on
    // exit like every other CUDA entry point of the pool does.
    ScopedCudaDevice device_guard(_gpu_id);
    if (!device_guard.ok()) {
        LOG(FATAL) << "Fail to switch to cuda device " << _gpu_id
                   << " to create the GPU stream pool";
    }
    _d2d_streams.resize(kMaxConcurrent);
    _d2h_streams.resize(kMaxConcurrent);
    for (int i = 0; i < kMaxConcurrent; i++) {
        CHECK_CUDA(cudaStreamCreate(&_d2d_streams[i]));
        CHECK_CUDA(cudaStreamCreate(&_d2h_streams[i]));
    }
    CHECK_CUDA(cudaDeviceSynchronize());
}

GPUStreamPool::~GPUStreamPool() {
    // cudaStreamDestroy/cudaDeviceSynchronize act on the calling thread's
    // current device; pin it to the device the streams were created on.
    ScopedCudaDevice device_guard(_gpu_id);
    if (!device_guard.ok()) {
        LOG(ERROR) << "Fail to switch to cuda device " << _gpu_id
                   << " while destroying the GPU stream pool";
    }
    CHECK_CUDA(cudaDeviceSynchronize());
    for (int i = 0; i < kMaxConcurrent; i++) {
        CHECK_CUDA(cudaStreamDestroy(_d2d_streams[i]));
        CHECK_CUDA(cudaStreamDestroy(_d2h_streams[i]));
    }
}

void GPUStreamPool::fast_d2d(std::vector<void*>& src_list,
                                  std::vector<int64_t>& length_list,
                                  void* dst) {
    int64_t offset = 0;
    int segs = src_list.size();
    if (segs == 0) return;
    if (segs != length_list.size()) {
        LOG(FATAL) << "src list size is not equal with length list size!!!";
    }
    ScopedCudaDevice device_guard(_gpu_id);
    if (!device_guard.ok()) {
        // Refuse to run on an unknown device: the copy would target the wrong
        // device (and may silently corrupt memory).
        LOG(FATAL) << "Fail to switch to cuda device " << _gpu_id
                   << " for a D2D copy";
    }

    int stream_idx = 0;
    {
        std::lock_guard<std::mutex> stream_lb_lock(_d2d_lb_lock);
        _d2d_cnt.fetch_add(1);
        stream_idx = _d2d_cnt % kMaxConcurrent;
    }
    std::lock_guard<std::mutex> stream_lock(_d2d_locks[stream_idx]);
    CHECK_CUDA(cudaStreamSynchronize(_d2d_streams[stream_idx]));
    for (int i = 0; i < segs; i++) {
        if (length_list[i] == 0) {
            continue;
        }
        CHECK_CUDA(cudaMemcpyAsync(static_cast<char*>(dst) + offset, src_list[i], length_list[i],
                    cudaMemcpyDeviceToDevice, _d2d_streams[stream_idx]));
        offset += length_list[i];
    }
    CHECK_CUDA(cudaStreamSynchronize(_d2d_streams[stream_idx]));
}

void GPUStreamPool::fast_d2h(std::vector<void*>& src_list,
                                  std::vector<int64_t>& length_list,
                                  void* dst) {
    int64_t offset = 0;
    int segs = src_list.size();
    if (segs == 0) return;
    if (segs != length_list.size()) {
        LOG(FATAL) << "src list size is not equal with length list size!!!";
    }
    ScopedCudaDevice device_guard(_gpu_id);
    if (!device_guard.ok()) {
        // Refuse to run on an unknown device: the copy would read the wrong
        // device's memory (and may silently corrupt memory).
        LOG(FATAL) << "Fail to switch to cuda device " << _gpu_id
                   << " for a D2H copy";
    }

    int stream_idx = 0;
    {
        std::lock_guard<std::mutex> stream_lb_lock(_d2h_lb_lock);
        _d2h_cnt.fetch_add(1);
        stream_idx = _d2h_cnt % kMaxConcurrent;
    }
    std::lock_guard<std::mutex> stream_lock(_d2h_locks[stream_idx]);
    CHECK_CUDA(cudaStreamSynchronize(_d2h_streams[stream_idx]));
    for (int i = 0; i < segs; i++) {
        if (length_list[i] == 0) {
            continue;
        }
        CHECK_CUDA(cudaMemcpyAsync(static_cast<char*>(dst) + offset, src_list[i], length_list[i],
                    cudaMemcpyDeviceToHost, _d2h_streams[stream_idx]));
        offset += length_list[i];
    }
    CHECK_CUDA(cudaStreamSynchronize(_d2h_streams[stream_idx]));
}

}
}

#endif // BRPC_WITH_GDR
