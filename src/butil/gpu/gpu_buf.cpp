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
// specific language governing permissions and
// limitations under the License.

#include "butil/gpu/gpu_buf.h"

#if BRPC_WITH_GDR

#include <algorithm>
#include <infiniband/verbs.h>

#include "butil/logging.h"
#include "butil/gpu/gpu_block_pool.h"

namespace butil {

namespace {

// RAII wrapper that returns a pool block to its allocator on destruction.
struct PoolBlockReleaser {
    gdr::BlockPoolAllocator* allocator;
    void* ptr;
    void operator()(void*) const {
        if (allocator != nullptr && ptr != nullptr) {
            allocator->DeallocateRaw(ptr);
        }
    }
};

}  // namespace

GpuBuf::GpuBuf(const GpuBuf& rhs)
    : _blocks(rhs._blocks), _size(rhs._size) {}

GpuBuf& GpuBuf::operator=(const GpuBuf& rhs) {
    if (this != &rhs) {
        _blocks = rhs._blocks;
        _size = rhs._size;
    }
    return *this;
}

int GpuBuf::append_user_gpu_data_with_meta(void* data, size_t size,
                                           uint64_t meta,
                                           std::function<void(void*)> deleter) {
    if (data == nullptr || size == 0) {
        LOG(ERROR) << "append_user_gpu_data_with_meta: invalid data=" << data
                   << " size=" << size;
        return -1;
    }
    Block b;
    if (deleter) {
        b.alloc = std::shared_ptr<void>(data, deleter);
    } else {
        // Borrowed range: nothing to release, but keep a non-null owner so
        // all Block fields are uniformly populated.
        b.alloc = std::shared_ptr<void>(data, [](void*) {});
    }
    b.data = static_cast<char*>(data);
    b.length = size;
    b.lkey = static_cast<uint32_t>(meta);
    _blocks.push_back(std::move(b));
    _size += size;
    return 0;
}

int GpuBuf::append(const void* data, size_t n) {
    if (n == 0) {
        return 0;
    }
    if (data == nullptr) {
        LOG(ERROR) << "GpuBuf::append: null data with n=" << n;
        return -1;
    }
    gdr::BlockPoolAllocator* allocator =
            gdr::BlockPoolAllocators::GetInstance()->get_gpu_allocator();
    gdr::GPUStreamPool* pool =
            gdr::BlockPoolAllocators::GetInstance()->get_gpu_stream_pool();
    if (allocator == nullptr || pool == nullptr) {
        LOG(ERROR) << "GpuBuf::append: gpu block pool or stream pool is unavailable";
        return -1;
    }

    const int64_t block_size = allocator->get_block_size();
    if (block_size <= 0) {
        LOG(ERROR) << "GpuBuf::append: invalid pool block size " << block_size;
        return -1;
    }

    // Snapshot the state so a mid-way failure can be rolled back: callers
    // treat -1 as "nothing was appended", and a partially appended buf would
    // otherwise make the announced device_attachment_size disagree with the
    // bytes actually sent.
    const size_t saved_nblocks = _blocks.size();
    const size_t saved_size = _size;

    const char* src = static_cast<const char*>(data);
    size_t remaining = n;
    while (remaining > 0) {
        const size_t take = std::min(remaining, (size_t)block_size);
        // AllocateRaw only hands out whole pool blocks (num_bytes > BLOCK_SIZE
        // always fails), so always request the full block and slice it.
        void* block = allocator->AllocateRaw(block_size);
        if (block == nullptr) {
            LOG(ERROR) << "GpuBuf::append: fail to allocate gpu pool block of "
                       << block_size << " bytes, rolling back "
                       << (_blocks.size() - saved_nblocks) << " appended block(s)";
            // Destroying the new blocks returns them to the pool through the
            // PoolBlockReleaser installed in b.alloc.
            _blocks.resize(saved_nblocks);
            _size = saved_size;
            return -1;
        }
        // fast_d2d copies the src segments into one continuous dst, so copy
        // this slice in a single call. Each call synchronizes its stream, so
        // on return the block holds the bytes and may be referenced safely.
        void* src_list[1] = { const_cast<void*>(static_cast<const void*>(src)) };
        std::vector<void*> srcs(src_list, src_list + 1);
        std::vector<int64_t> lens;
        lens.push_back(static_cast<int64_t>(take));
        pool->fast_d2d(srcs, lens, block);
        // Attach the fresh pool block; the deleter returns it to the pool
        // when the last GpuBuf referencing it goes away.
        Block b;
        b.alloc = std::shared_ptr<void>(block, PoolBlockReleaser{allocator, block});
        b.data = static_cast<char*>(block);
        b.length = take;
        b.lkey = allocator->get_lkey(block);
        _blocks.push_back(std::move(b));
        _size += take;
        src += take;
        remaining -= take;
    }
    return 0;
}

size_t GpuBuf::cutn(GpuBuf* out, size_t n) {
    if (out == nullptr || n == 0) {
        return 0;
    }
    n = std::min(n, _size);
    size_t remaining = n;
    while (remaining > 0 && !_blocks.empty()) {
        Block& front = _blocks.front();
        if (front.length <= remaining) {
            remaining -= front.length;
            out->_blocks.push_back(std::move(front));
            out->_size += front.length;
            _blocks.erase(_blocks.begin());
        } else {
            Block sliced = front;
            sliced.data = front.data;
            sliced.length = remaining;
            out->_blocks.push_back(std::move(sliced));
            out->_size += remaining;
            front.data += remaining;
            front.length -= remaining;
            remaining = 0;
        }
    }
    _size -= n;
    return n;
}

size_t GpuBuf::pop_front(size_t n) {
    GpuBuf sink;
    return cutn(&sink, n);
}

size_t GpuBuf::cut_into_sglist_and_gpubuf(ibv_sge* sglist, size_t* sge_index,
                                          GpuBuf* to, size_t max_sge,
                                          size_t max_len, bool* in_pool) {
    if (sglist == nullptr || sge_index == nullptr || to == nullptr) {
        return 0;
    }
    size_t len = 0;
    while (*sge_index < max_sge && len < max_len && !_blocks.empty()) {
        Block& front = _blocks.front();
        CHECK(front.length > 0);
        const size_t take = std::min(front.length, max_len - len);
        ibv_sge& sge = sglist[*sge_index];
        sge.addr = (uint64_t)front.data;
        sge.length = (uint32_t)take;
        // The lkey travels on the block (pool block or caller-registered
        // range), so no region lookup is needed here.
        sge.lkey = front.lkey;
        ++(*sge_index);
        // cutn moves the sliced block (with its shared allocation and lkey)
        // into `to', which keeps it alive for as long as the caller needs.
        cutn(to, take);
        len += take;
    }
    if (len > 0 && in_pool != nullptr) {
        // Device memory can never be inlined into the WQE: the CPU cannot
        // read it, so IBV_SEND_INLINE would copy garbage.
        *in_pool = false;
    }
    return len;
}

size_t GpuBuf::copy_from_gpu(void* d, size_t n, size_t pos,
                             bool to_gpu) const {
    if (d == nullptr || n == 0 || pos >= _size) {
        return 0;
    }
    n = std::min(n, _size - pos);
    gdr::GPUStreamPool* pool =
            gdr::BlockPoolAllocators::GetInstance()->get_gpu_stream_pool();
    std::vector<void*> src_list;
    std::vector<int64_t> length_list;
    size_t offset = pos;
    size_t copied = 0;
    for (const Block& b : _blocks) {
        if (offset >= b.length) {
            offset -= b.length;
            continue;
        }
        const size_t take = std::min(b.length - offset, n - copied);
        if (take == 0) {
            break;
        }
        src_list.push_back(b.data + offset);
        length_list.push_back(static_cast<int64_t>(take));
        copied += take;
        offset = 0;
    }
    if (src_list.empty()) {
        return 0;
    }
    if (pool == nullptr) {
        LOG(ERROR) << "GpuBuf::copy_from_gpu: GPU stream pool is unavailable";
        return 0;
    }
    if (to_gpu) {
        pool->fast_d2d(src_list, length_list, d);
    } else {
        pool->fast_d2h(src_list, length_list, d);
    }
    return copied;
}

void GpuBuf::clear() {
    _blocks.clear();
    _size = 0;
}

}  // namespace butil

#endif  // BRPC_WITH_GDR
