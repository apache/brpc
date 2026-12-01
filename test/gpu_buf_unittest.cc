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

// Unit tests for butil::GpuBuf (BRPC_WITH_GDR only).
//
// GpuBuf's bookkeeping operations (append_user_gpu_data_with_meta, cutn,
// pop_front, cut_into_sglist_and_gpubuf, copy/assignment, clear) are pure
// host-side state manipulation: they never touch the GPU or the NIC. The
// tests therefore append host buffers as *borrowed* ranges (the borrow mode
// of append_user_gpu_data_with_meta, which is exactly how the send path
// wraps caller-registered MRs) and verify the slicing/ownership behavior.
// The pool-backed GpuBuf::append() and copy_from_gpu() require a real GPU
// and are exercised by the rdma_performance example instead.
//
// GpuBufTest (the fixture below) is also free of GPU work. The
// CudaDeviceGuardTest suite at the bottom is the exception: it drives real
// CUDA calls and skips itself when no GPU is usable.

#include <gtest/gtest.h>

#if BRPC_WITH_GDR

#include <infiniband/verbs.h>

#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <vector>

#include "butil/gpu/gpu_buf.h"
#include "butil/gpu/gpu_block_pool.h"
#include "brpc/rdma/rdma_helper.h"

namespace butil {

// Appends a host buffer as a borrowed device range (the borrow mode used by
// the send path for caller-registered MRs: null deleter, caller keeps
// ownership). The "device address" is the host buffer address, which is fine
// for bookkeeping: nothing dereferences it through the GPU in these tests.
class GpuBufTest : public ::testing::Test {
protected:
    // A deterministic non-zero lkey so the assertions can tell blocks apart.
    // Not a static constexpr member: those need out-of-class definitions
    // when odr-used, and older toolchains (gcc 8) do not inline them.
    static uint64_t LkeyBase() { return 0x11223344; }

    void SetUp() override {
        EXPECT_EQ(0, buf.append_user_gpu_data_with_meta(
                         data_a, sizeof(data_a), LkeyBase(), nullptr));
        EXPECT_EQ(0, buf.append_user_gpu_data_with_meta(
                         data_b, sizeof(data_b), LkeyBase() + 1, nullptr));
    }

    // Two distinguishable borrowed ranges of different sizes.
    char data_a[100] = {};
    char data_b[37] = {};
    GpuBuf buf;
};

TEST_F(GpuBufTest, initial_state) {
    GpuBuf empty;
    EXPECT_TRUE(empty.empty());
    EXPECT_EQ(0u, empty.size());
    EXPECT_TRUE(empty.blocks().empty());
}

TEST_F(GpuBufTest, append_user_gpu_data_with_meta) {
    EXPECT_FALSE(buf.empty());
    EXPECT_EQ(sizeof(data_a) + sizeof(data_b), buf.size());
    ASSERT_EQ(2u, buf.blocks().size());
    EXPECT_EQ(data_a, buf.blocks()[0].data);
    EXPECT_EQ(sizeof(data_a), buf.blocks()[0].length);
    EXPECT_EQ(LkeyBase(), buf.blocks()[0].lkey);
    EXPECT_EQ(data_b, buf.blocks()[1].data);
    EXPECT_EQ(sizeof(data_b), buf.blocks()[1].length);
    EXPECT_EQ(LkeyBase() + 1, buf.blocks()[1].lkey);
}

TEST_F(GpuBufTest, append_rejects_invalid_args) {
    GpuBuf b;
    EXPECT_EQ(-1, b.append_user_gpu_data_with_meta(nullptr, 8, 1, nullptr));
    EXPECT_EQ(-1, b.append_user_gpu_data_with_meta(data_a, 0, 1, nullptr));
    EXPECT_TRUE(b.empty());
}

TEST_F(GpuBufTest, append_user_data_invokes_deleter_once) {
    // Ownership mode: the deleter must run exactly once, when the last
    // GpuBuf referencing the range goes away.
    static int deleted = 0;
    deleted = 0;
    {
        GpuBuf owner;
        EXPECT_EQ(0, owner.append_user_gpu_data_with_meta(
                         data_a, sizeof(data_a), 7,
                         [](void*) { ++deleted; }));
        {
            // Copies share the allocation; the deleter still runs once at
            // the end of the outer scope.
            GpuBuf copy = owner;
            GpuBuf cut;
            // Cut HALF the range: the other half stays in `owner', which
            // keeps the allocation alive while both `copy' and `cut' die.
            // (Cutting the whole range would move the last reference out
            // and run the deleter here already.)
            EXPECT_EQ(50u, owner.cutn(&cut, 50));
            EXPECT_EQ(50u, owner.size());
        }
        EXPECT_EQ(0, deleted);  // `owner' still holds a slice
    }
    EXPECT_EQ(1, deleted);
}

TEST_F(GpuBufTest, cutn_moves_whole_blocks) {
    GpuBuf out;
    // Cut exactly the first block: it moves as a whole.
    ASSERT_EQ(sizeof(data_a), buf.cutn(&out, sizeof(data_a)));
    EXPECT_EQ(sizeof(data_b), buf.size());
    ASSERT_EQ(1u, out.blocks().size());
    EXPECT_EQ(data_a, out.blocks()[0].data);
    EXPECT_EQ(sizeof(data_a), out.blocks()[0].length);
    EXPECT_EQ(LkeyBase(), out.blocks()[0].lkey);
    // Then the second.
    ASSERT_EQ(sizeof(data_b), buf.cutn(&out, sizeof(data_b)));
    EXPECT_TRUE(buf.empty());
    ASSERT_EQ(2u, out.blocks().size());
    EXPECT_EQ(sizeof(data_a) + sizeof(data_b), out.size());
}

TEST_F(GpuBufTest, cutn_moves_and_slices) {
    GpuBuf out;
    // Cut more than data_a but less than the total: data_a moves as a whole
    // block, data_b is sliced.
    const size_t n = sizeof(data_a) + 10;
    ASSERT_EQ(n, buf.cutn(&out, n));
    EXPECT_EQ(n, out.size());
    EXPECT_EQ(sizeof(data_a) + sizeof(data_b) - n, buf.size());
    ASSERT_EQ(2u, out.blocks().size());
    EXPECT_EQ(data_a, out.blocks()[0].data);
    EXPECT_EQ(LkeyBase(), out.blocks()[0].lkey);
    EXPECT_EQ(data_b, out.blocks()[1].data);
    EXPECT_EQ(10u, out.blocks()[1].length);
    // The sliced remainder stays in the source with the same lkey.
    ASSERT_EQ(1u, buf.blocks().size());
    EXPECT_EQ(data_b + 10, buf.blocks()[0].data);
    EXPECT_EQ(sizeof(data_b) - 10, buf.blocks()[0].length);
    EXPECT_EQ(LkeyBase() + 1, buf.blocks()[0].lkey);
}

TEST_F(GpuBufTest, cutn_zero_and_null) {
    GpuBuf out;
    EXPECT_EQ(0u, buf.cutn(&out, 0));
    EXPECT_EQ(0u, buf.cutn(nullptr, 8));
    EXPECT_EQ(sizeof(data_a) + sizeof(data_b), buf.size());
}

TEST_F(GpuBufTest, cutn_more_than_size) {
    GpuBuf out;
    const size_t total = sizeof(data_a) + sizeof(data_b);
    EXPECT_EQ(total, buf.cutn(&out, total + 1000));
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(total, out.size());
    EXPECT_EQ(2u, out.blocks().size());
}

TEST_F(GpuBufTest, cutn_keeps_shared_alloc_across_copies) {
    GpuBuf out;
    ASSERT_EQ(sizeof(data_a), buf.cutn(&out, sizeof(data_a)));
    EXPECT_EQ(data_a, out.blocks()[0].data);
    // Ownership mode shares the allocation: an owned range sliced into two
    // GpuBufs must not release the memory while either is alive.
    int deleted = 0;
    {
        GpuBuf owned;
        EXPECT_EQ(0, owned.append_user_gpu_data_with_meta(
                         data_a, sizeof(data_a), 9,
                         [&deleted](void*) { ++deleted; }));
        GpuBuf first_half;
        EXPECT_EQ(50u, owned.cutn(&first_half, 50));
        EXPECT_EQ(50u, owned.size());
        EXPECT_EQ(0, deleted);  // `owned' still holds a slice
    }
    EXPECT_EQ(1, deleted);
}

TEST_F(GpuBufTest, pop_front) {
    // pop_front returns the bytes actually dropped, like cutn.
    EXPECT_EQ(sizeof(data_a), buf.pop_front(sizeof(data_a)));
    EXPECT_EQ(sizeof(data_b), buf.size());
    EXPECT_EQ(data_b, buf.blocks()[0].data);
    EXPECT_EQ(5u, buf.pop_front(5));
    EXPECT_EQ(sizeof(data_b) - 5, buf.size());
    EXPECT_EQ(data_b + 5, buf.blocks()[0].data);
    EXPECT_EQ(sizeof(data_b) - 5, buf.pop_front(100000));  // clamped
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(0u, buf.pop_front(1));  // empty is a no-op
}

TEST_F(GpuBufTest, copy_and_assign) {
    GpuBuf copy = buf;
    ASSERT_EQ(buf.size(), copy.size());
    ASSERT_EQ(2u, copy.blocks().size());
    EXPECT_EQ(buf.blocks()[0].data, copy.blocks()[0].data);
    EXPECT_EQ(buf.blocks()[1].lkey, copy.blocks()[1].lkey);

    GpuBuf assigned;
    assigned = buf;
    EXPECT_EQ(buf.size(), assigned.size());
    EXPECT_EQ(buf.blocks()[0].data, assigned.blocks()[0].data);

    // Self-assignment is a no-op.
    GpuBuf& alias = buf;
    buf = alias;
    EXPECT_EQ(sizeof(data_a) + sizeof(data_b), buf.size());

    // Copies are independent bookkeeping: cutting one does not affect the
    // other (the underlying allocation is shared, the slices are not).
    GpuBuf out;
    EXPECT_EQ(10u, copy.cutn(&out, 10));
    EXPECT_EQ(buf.size() - 10, copy.size());
    EXPECT_EQ(sizeof(data_a) + sizeof(data_b), buf.size());
}

TEST_F(GpuBufTest, clear) {
    buf.clear();
    EXPECT_TRUE(buf.empty());
    EXPECT_TRUE(buf.blocks().empty());
}

TEST_F(GpuBufTest, cut_into_sglist_and_gpubuf_basic) {
    ibv_sge sglist[4];
    size_t sge_index = 0;
    GpuBuf moved;
    bool in_pool = true;
    const size_t total = sizeof(data_a) + sizeof(data_b);
    EXPECT_EQ(total, buf.cut_into_sglist_and_gpubuf(
                         sglist, &sge_index, &moved, 4, total, &in_pool));
    ASSERT_EQ(2u, sge_index);
    // sge entries mirror the blocks: address, length, and lkey travel
    // together, no region lookup.
    EXPECT_EQ((uint64_t)data_a, sglist[0].addr);
    EXPECT_EQ((uint32_t)sizeof(data_a), sglist[0].length);
    EXPECT_EQ((uint32_t)LkeyBase(), sglist[0].lkey);
    EXPECT_EQ((uint64_t)data_b, sglist[1].addr);
    EXPECT_EQ((uint32_t)sizeof(data_b), sglist[1].length);
    EXPECT_EQ((uint32_t)(LkeyBase() + 1), sglist[1].lkey);
    // The bytes were moved into `moved' and the source is drained.
    EXPECT_TRUE(buf.empty());
    EXPECT_EQ(total, moved.size());
    // Device bytes must never be inlined into the WQE.
    EXPECT_FALSE(in_pool);
}

TEST_F(GpuBufTest, cut_into_sglist_and_gpubuf_max_len_trims_last) {
    ibv_sge sglist[4];
    size_t sge_index = 0;
    GpuBuf moved;
    bool in_pool = true;
    const size_t n = sizeof(data_a) + 10;
    EXPECT_EQ(n, buf.cut_into_sglist_and_gpubuf(
                    sglist, &sge_index, &moved, 4, n, &in_pool));
    ASSERT_EQ(2u, sge_index);
    EXPECT_EQ((uint32_t)sizeof(data_a), sglist[0].length);
    EXPECT_EQ(10u, sglist[1].length);  // trimmed to max_len
    EXPECT_EQ(n, moved.size());
    EXPECT_EQ(sizeof(data_b) - 10, buf.size());
    // The trimmed remainder keeps its lkey for the next WQE.
    EXPECT_EQ(LkeyBase() + 1, buf.blocks()[0].lkey);
    EXPECT_FALSE(in_pool);
}

TEST_F(GpuBufTest, cut_into_sglist_and_gpubuf_sge_limit) {
    // max_sge is the upper bound on *sge_index (same convention as the
    // IOBuf version): with sge_index already at 1 only one more entry fits.
    ibv_sge sglist[4];
    size_t sge_index = 1;  // pretend one entry is already used by host data
    sglist[0].addr = 0xdeadbeef;
    GpuBuf moved;
    bool in_pool = true;
    EXPECT_EQ(sizeof(data_a), buf.cut_into_sglist_and_gpubuf(
                                  sglist, &sge_index, &moved, 2,
                                  100000, &in_pool));
    EXPECT_EQ(2u, sge_index);
    // The only entry appended lands in sglist[1] and carries data_a; the
    // untouched entries beyond the limit keep their old contents.
    EXPECT_EQ((uint64_t)data_a, sglist[1].addr);
    EXPECT_EQ((uint64_t)0xdeadbeef, sglist[0].addr);
    EXPECT_EQ(sizeof(data_a), moved.size());
    EXPECT_EQ(sizeof(data_b), buf.size());
    EXPECT_FALSE(in_pool);
}

TEST_F(GpuBufTest, cut_into_sglist_and_gpubuf_invalid_args) {
    ibv_sge sglist[4];
    size_t sge_index = 0;
    GpuBuf moved;
    bool in_pool = true;
    EXPECT_EQ(0u, buf.cut_into_sglist_and_gpubuf(
                      nullptr, &sge_index, &moved, 4, 100, &in_pool));
    EXPECT_EQ(0u, buf.cut_into_sglist_and_gpubuf(
                      sglist, nullptr, &moved, 4, 100, &in_pool));
    EXPECT_EQ(0u, buf.cut_into_sglist_and_gpubuf(
                      sglist, &sge_index, nullptr, 4, 100, &in_pool));
    EXPECT_EQ(0u, buf.cut_into_sglist_and_gpubuf(
                      sglist, &sge_index, &moved, 4, 0, &in_pool));  // max_len 0
    EXPECT_FALSE(buf.empty());  // nothing was cut
    EXPECT_TRUE(in_pool);       // and in_pool is untouched
}

TEST_F(GpuBufTest, cut_into_sglist_and_gpubuf_null_in_pool) {
    // in_pool may be null: the caller opts out of the inline hint, the cut
    // itself proceeds normally.
    ibv_sge sglist[4];
    size_t sge_index = 0;
    GpuBuf moved;
    EXPECT_EQ(sizeof(data_a), buf.cut_into_sglist_and_gpubuf(
                                  sglist, &sge_index, &moved, 4,
                                  sizeof(data_a), nullptr));
    EXPECT_EQ(1u, sge_index);
    EXPECT_EQ(sizeof(data_a), moved.size());
    EXPECT_EQ(sizeof(data_b), buf.size());
}

TEST_F(GpuBufTest, cut_into_sglist_and_gpubuf_empty_source) {
    GpuBuf empty;
    ibv_sge sglist[4];
    size_t sge_index = 0;
    GpuBuf moved;
    bool in_pool = true;
    EXPECT_EQ(0u, empty.cut_into_sglist_and_gpubuf(
                      sglist, &sge_index, &moved, 4, 100, &in_pool));
    EXPECT_EQ(0u, sge_index);
    EXPECT_TRUE(in_pool);
}

TEST_F(GpuBufTest, cut_into_sglist_and_gpubuf_drains_in_wqe_chunks) {
    // The send path calls this repeatedly until the message is drained,
    // each call producing at most max_sge entries / max_len bytes. Simulate
    // a small WQE and drain the whole GpuBuf across several calls.
    ibv_sge sglist[1];
    GpuBuf in_flight[3];
    const size_t total = sizeof(data_a) + sizeof(data_b);
    size_t drained = 0;
    int calls = 0;
    while (!buf.empty()) {
        size_t sge_index = 0;
        bool in_pool = true;
        const size_t len = buf.cut_into_sglist_and_gpubuf(
                               sglist, &sge_index, &in_flight[calls], 1,
                               60, &in_pool);
        EXPECT_GT(len, 0u);
        EXPECT_LE(len, 60u);
        EXPECT_EQ(1u, sge_index);
        EXPECT_FALSE(in_pool);
        drained += len;
        ++calls;
        ASSERT_LT(calls, 10);
    }
    EXPECT_EQ(total, drained);
    EXPECT_EQ(3, calls);  // 100 + 37 bytes at <= 60 per WQE => 3 chunks
    size_t moved = 0;
    for (const GpuBuf& g : in_flight) {
        moved += g.size();
    }
    EXPECT_EQ(total, moved);
}

// ---------------------------------------------------------------------------
// ScopedCudaDevice: the guard that keeps CUDA's per-host-thread current device
// from leaking out of the GDR pool.
//
// cudaSetDevice is per-host-thread state while brpc runs work on bthreads that
// migrate between pthreads, so every device-dependent CUDA call of the pool
// (region allocation/free, stream pool creation/destruction, D2H/D2D copies)
// must run under this guard. If it did not, a worker that had never touched
// CUDA would silently be left on the pool's device, and any later CUDA call
// the user makes on that worker would target the wrong device.
//
// These tests need a real GPU and a second device to observe the restore; they
// skip themselves when either is missing.
// ---------------------------------------------------------------------------

class CudaDeviceGuardTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (cudaGetDeviceCount(&device_count) != cudaSuccess ||
            device_count <= 0) {
            GTEST_SKIP() << "no usable CUDA device; skipping device guard test";
        }
        ASSERT_EQ(cudaSuccess, cudaGetDevice(&original_device));
    }

    void TearDown() override {
        // Leave the thread the way we found it even if an assertion aborted
        // the test body early, so later tests are not affected.
        cudaSetDevice(original_device);
    }

    // A device different from the thread's current one, or -1 when the machine
    // has only that device (then the "restore" behavior cannot be observed).
    int AnotherDevice() const {
        for (int i = 0; i < device_count; ++i) {
            if (i != original_device) {
                return i;
            }
        }
        return -1;
    }

    // Current device of this thread, or -1 when the query fails.
    int CurrentDevice() const {
        int dev = -1;
        if (cudaGetDevice(&dev) != cudaSuccess) {
            return -1;
        }
        return dev;
    }

    int device_count {0};
    int original_device {0};
};

TEST_F(CudaDeviceGuardTest, restores_previous_device_on_exit) {
    const int other = AnotherDevice();
    if (other < 0) {
        GTEST_SKIP() << "only one CUDA device; nothing to switch to";
    }
    ASSERT_EQ(cudaSuccess, cudaSetDevice(other));
    EXPECT_EQ(other, CurrentDevice());
    {
        gdr::ScopedCudaDevice guard(original_device);
        EXPECT_TRUE(guard.ok());
        // Inside the scope the thread is on the guarded device.
        EXPECT_EQ(original_device, CurrentDevice());
    }
    // The caller's device is back, not the guarded one.
    EXPECT_EQ(other, CurrentDevice());
}

TEST_F(CudaDeviceGuardTest, is_a_no_op_on_the_same_device) {
    // Already on the target device: the guard must not switch (and therefore
    // has nothing to restore), which keeps the hot path free of CUDA calls
    // beyond the single cudaGetDevice probe.
    {
        gdr::ScopedCudaDevice guard(original_device);
        EXPECT_TRUE(guard.ok());
        EXPECT_EQ(original_device, CurrentDevice());
    }
    EXPECT_EQ(original_device, CurrentDevice());
}

TEST_F(CudaDeviceGuardTest, nested_guards_restore_the_innermost_device) {
    const int other = AnotherDevice();
    if (other < 0) {
        GTEST_SKIP() << "only one CUDA device; nesting cannot be observed";
    }
    ASSERT_EQ(cudaSuccess, cudaSetDevice(other));
    {
        gdr::ScopedCudaDevice outer(original_device);
        EXPECT_EQ(original_device, CurrentDevice());
        {
            gdr::ScopedCudaDevice inner(other);
            EXPECT_EQ(other, CurrentDevice());
        }
        // The inner guard restores what the outer one installed...
        EXPECT_EQ(original_device, CurrentDevice());
    }
    // ...and the outer one restores the thread's original device.
    EXPECT_EQ(other, CurrentDevice());
}

// ---------------------------------------------------------------------------
// Pool entry points that call into CUDA.
//
// The regression these guard: BlockPoolAllocator used to switch the calling
// thread's device (region allocation through get_gpu_mem/get_cpu_mem, region
// teardown in the destructor) and never restore it, so any bthread that
// touched the pool pinned its worker pthread to the GPU -- later CUDA calls by
// the user on that worker would then target the wrong device.
//
// A pool region is allocated and registered with RDMA at construction time, so
// these tests need brpc's global RDMA state (a real HCA). They are skipped
// when RDMA is unavailable.
// ---------------------------------------------------------------------------

class CudaDevicePoolTest : public CudaDeviceGuardTest {
protected:
    void SetUp() override {
        CudaDeviceGuardTest::SetUp();
        if (!brpc::rdma::IsRdmaAvailable()) {
            GTEST_SKIP() << "RDMA is not available; skipping pool device test";
        }
    }
};

TEST_F(CudaDevicePoolTest, pool_operations_do_not_change_the_caller_device) {
    const int other = AnotherDevice();
    if (other < 0) {
        GTEST_SKIP() << "only one CUDA device; a leak is not observable";
    }
    ASSERT_EQ(cudaSuccess, cudaSetDevice(other));

    // A tiny region keeps the test fast: 16 blocks of 4KB.
    const size_t block_size = 4096;
    const size_t region_size = block_size * 16;

    {
        // Construction allocates and registers the first region on
        // original_device through extendRegion().
        gdr::BlockPoolAllocator pool(original_device, /*onGpu=*/true,
                                     brpc::rdma::GetRdmaPd(), block_size, region_size);
        EXPECT_EQ(other, CurrentDevice())
            << "constructing the pool changed the calling thread's device";

        // The first region is ready, so this allocation does not extend the
        // pool; it must still leave the thread alone.
        void* block = pool.AllocateRaw(block_size);
        ASSERT_NE(nullptr, block);
        EXPECT_EQ(other, CurrentDevice())
            << "allocating a pool block changed the calling thread's device";
        pool.DeallocateRaw(block);
        EXPECT_EQ(other, CurrentDevice());
    }
    // Destruction frees the regions with cudaFree on the pool's device.
    EXPECT_EQ(other, CurrentDevice())
        << "destroying the pool changed the calling thread's device";

    // The host (pinned) pool goes through cudaMallocHost, which is also
    // device-dependent through the calling thread's current device.
    {
        gdr::BlockPoolAllocator host_pool(original_device, /*onGpu=*/false,
                                          brpc::rdma::GetRdmaPd(), block_size,
                                          region_size);
        EXPECT_EQ(other, CurrentDevice())
            << "constructing the host pool changed the calling thread's device";
    }
    EXPECT_EQ(other, CurrentDevice())
        << "destroying the host pool changed the calling thread's device";
}

TEST_F(CudaDevicePoolTest, stream_pool_operations_do_not_change_the_caller_device) {
    const int other = AnotherDevice();
    if (other < 0) {
        GTEST_SKIP() << "only one CUDA device; a leak is not observable";
    }
    ASSERT_EQ(cudaSuccess, cudaSetDevice(other));

    const size_t bytes = 4096;
    {
        // Streams are created on the pool's device; the guard must restore the
        // caller's device once they exist.
        gdr::GPUStreamPool stream_pool(original_device);
        EXPECT_EQ(other, CurrentDevice())
            << "constructing the stream pool changed the calling thread's device";

        // A D2D copy runs on the pool's streams and must not leak the device
        // either (this is the path bthreads take on the send/receive side).
        // The buffers are allocated on the thread's own device on purpose: the
        // copy is expected to target original_device, so reading them back is
        // not needed here -- only the thread's device state is asserted.
        void* src = nullptr;
        void* dst = nullptr;
        ASSERT_EQ(cudaSuccess, cudaMalloc(&src, bytes));
        ASSERT_EQ(cudaSuccess, cudaMalloc(&dst, bytes));
        std::vector<void*> srcs(1, src);
        std::vector<int64_t> lens(1, static_cast<int64_t>(bytes));
        stream_pool.fast_d2d(srcs, lens, dst);
        EXPECT_EQ(other, CurrentDevice())
            << "a D2D copy changed the calling thread's device";
        cudaFree(src);
        cudaFree(dst);
    }
    EXPECT_EQ(other, CurrentDevice())
        << "destroying the stream pool changed the calling thread's device";
}

TEST_F(CudaDeviceGuardTest, failed_pool_construction_does_not_change_the_device) {
    // Failure paths are the interesting ones: extendRegion() frees the memory
    // it just allocated before returning -1. That cleanup runs under the same
    // guard and must not leave the thread on the pool's device either.
    const int other = AnotherDevice();
    if (other < 0) {
        GTEST_SKIP() << "only one CUDA device; a leak is not observable";
    }
    ASSERT_EQ(cudaSuccess, cudaSetDevice(other));

    // A device that does not exist: the guard itself fails, so the pool must
    // report the error without touching the thread's device.
    const int nonexistent = device_count + 1024;
    gdr::BlockPoolAllocator broken(nonexistent, /*onGpu=*/true,
                                   /*ibvPd=*/nullptr, /*blockSize=*/4096,
                                   /*regionSize=*/4096 * 16);
    EXPECT_EQ(other, CurrentDevice())
        << "a failed pool construction changed the calling thread's device";
    EXPECT_EQ(nullptr, broken.AllocateRaw(4096));
    EXPECT_EQ(other, CurrentDevice())
        << "a failed allocation changed the calling thread's device";
}

}  // namespace butil

#else

// Keep the binary non-empty without GDR so the test target still builds.
TEST(GpuBufNoGdrTest, disabled_without_gdr) {
    GTEST_LOG_(INFO) << "BRPC_WITH_GDR is off; GpuBuf tests are skipped";
}

#endif  // BRPC_WITH_GDR
