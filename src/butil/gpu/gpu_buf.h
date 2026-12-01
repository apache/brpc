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

// GpuBuf: the device-memory counterpart of IOBuf. Like IOBuf aggregates
// host-memory blocks, GpuBuf aggregates device-memory blocks (either blocks
// borrowed from the GDR block pool or caller-registered device ranges).
// GpuBuf never converts itself into host data implicitly: the only way to
// read the bytes on host is an explicit copy_from_gpu(). This keeps IOBuf's
// host-memory contract intact everywhere else in brpc.
//
// Naming follows IOBuf's lower-case style (append_*/cutn/pop_front/...).

#ifndef BUTIL_GPU_GPU_BUF_H
#define BUTIL_GPU_GPU_BUF_H

#if BRPC_WITH_GDR

#include <functional>
#include <memory>
#include <vector>

// Forward declaration: GpuBuf only takes ibv_sge* in its signature, so the
// wide ibv_sge definition is kept out of this widely included header.
struct ibv_sge;

namespace butil {

class GpuBuf {
public:
    struct Block {
        // Keeps the underlying allocation alive while any slice of it is
        // referenced by a GpuBuf. For pool blocks the deleter returns the
        // block to the GDR block pool; for caller-registered ranges it calls
        // the caller-supplied deleter (send side: after NIC completion).
        std::shared_ptr<void> alloc;
        // Device address of this slice (may point into the middle of `alloc').
        char* data;
        size_t length;
        // Local key of the memory region covering `data'. Filled by brpc:
        // pool blocks get it from the block pool; caller-registered ranges
        // get it from the append_user_gpu_data_with_meta() `meta' argument
        // (the caller queried it when registering the MR). Needed by the
        // RDMA paths to build sge lists without host-side region lookups.
        uint32_t lkey;
    };

    GpuBuf() = default;
    ~GpuBuf() = default;

    GpuBuf(GpuBuf&& rhs) = default;
    GpuBuf& operator=(GpuBuf&& rhs) = default;

    GpuBuf(const GpuBuf& rhs);
    GpuBuf& operator=(const GpuBuf& rhs);

    // Append a caller-registered device range. `data' must point to memory
    // whose MR is registered with the NIC. `meta' is the local key of that MR
    // (queried by the caller at registration time); it is carried on the
    // block so the RDMA send path can build sge entries directly.
    // `deleter' is invoked (on the last GpuBuf holding this range) when brpc
    // is done reading the memory, i.e. after the send completion for the WQE
    // that read it. A null deleter means the caller keeps full ownership and
    // brpc only borrows the range.
    int append_user_gpu_data_with_meta(void* data, size_t size, uint64_t meta,
                                       std::function<void(void*)> deleter);

    // Append n bytes from the continuous device buffer `data' (the GpuBuf
    // counterpart of IOBuf::append(void*, size_t)). Device-memory blocks are
    // allocated from the GDR block pool and the bytes are copied in with
    // device-to-device copies (GPUStreamPool::fast_d2d), so the source range
    // may be any device buffer (registered or not). The result is a pool-
    // backed GpuBuf whose blocks carry the pool lkey and are reusable for
    // RDMA sends. Returns 0 on success, -1 otherwise (allocation failure,
    // GPU stream pool unavailable, or copy error). The call is atomic: on
    // failure every block appended by this call is released back to the pool
    // and the GpuBuf is left exactly as it was before the call.
    int append(const void* data, size_t n);

    // Cut n bytes from the front side and APPEND to `out' (zero copy: only
    // block bookkeeping is moved). Returns bytes actually cut.
    size_t cutn(GpuBuf* out, size_t n);

    // Drop n bytes from the front side. Returns bytes actually dropped.
    size_t pop_front(size_t n);

    // Copy [pos, pos + n) bytes into the user-provided continuous buffer
    // `d' (the GpuBuf counterpart of the removed IOBuf::copy_from_gpu).
    // The aggregated blocks are non-contiguous in device memory; this is the
    // single explicit way out for the bytes. `d' may point to host memory
    // (to_gpu == false, D2H via the GPU stream pool) or device memory
    // (to_gpu == true, D2D). Returns bytes actually copied.
    size_t copy_from_gpu(void* d, size_t n, size_t pos = 0,
                         bool to_gpu = false) const;

    // Cut the front of this GpuBuf into an ibv_sge list and move the sliced
    // blocks into `to' (the GpuBuf counterpart of IOBuf's
    // cut_into_sglist_and_iobuf). At most `max_sge' - *sge_index entries are
    // appended and at most `max_len' bytes are cut; the last entry is trimmed
    // when it would exceed `max_len'. Block lkeys are carried on the blocks,
    // so no host-side region lookup happens here.
    //
    // `*in_pool' is always cleared to false when any byte is cut: the bytes
    // live in device memory, so the caller must not inline them into the WQE
    // (IBV_SEND_INLINE makes the CPU copy the payload, which cannot read
    // device addresses). The parameter exists to mirror the IOBuf signature.
    //
    // Returns the bytes included in the sglist (always > 0 on success), or 0
    // when nothing could be cut (`max_sge' exhausted, `max_len' reached, or
    // this GpuBuf empty). Unlike the IOBuf version this never fails: device
    // blocks always carry their lkey.
    size_t cut_into_sglist_and_gpubuf(ibv_sge* sglist, size_t* sge_index,
                                      GpuBuf* to, size_t max_sge,
                                      size_t max_len, bool* in_pool);

    // Total size in bytes.
    size_t size() const { return _size; }
    bool empty() const { return _size == 0; }

    // Blocks in order; used by the RDMA send path to build sge lists.
    const std::vector<Block>& blocks() const { return _blocks; }

    void clear();

private:
    std::vector<Block> _blocks;
    size_t _size = 0;
};

}  // namespace butil

#endif  // BRPC_WITH_GDR
#endif  // BUTIL_GPU_GPU_BUF_H
