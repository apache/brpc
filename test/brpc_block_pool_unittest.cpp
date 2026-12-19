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


#include <errno.h>
#include <gtest/gtest.h>
#include <gflags/gflags.h>
#if BRPC_WITH_RDMA
#include <infiniband/verbs.h>
#include <sys/mman.h>
#include "bthread/bthread.h"
#include "butil/memory/scope_guard.h"
#include "butil/time.h"
#include "brpc/rdma/block_pool.h"

class BlockPoolTest : public ::testing::Test {
protected:
    BlockPoolTest() { }
    ~BlockPoolTest() { }
};

namespace brpc {
namespace rdma {
DECLARE_int32(rdma_memory_pool_initial_size_mb);
DECLARE_int32(rdma_memory_pool_increase_size_mb);
DECLARE_int32(rdma_memory_pool_max_regions);
DECLARE_int32(rdma_memory_pool_buckets);
DECLARE_bool(rdma_memory_pool_user_specified_memory);
extern ibv_mr* (*IbvRegMr)(ibv_pd*, void*, size_t, int);
extern bool RegisterPoolRegionForTest(void*, size_t, butil::IOBuf::MemoryRegistration*);
extern void DestroyBlockPool();
extern int GetBlockType(void* buf);
extern size_t GetGlobalLen(int block_type);
extern size_t GetRegionNum();
}
}

using namespace brpc::rdma;
using RdmaAccess = butil::IOBuf::RdmaAccess;

static bool DummyCallback(void*, size_t,
                          butil::IOBuf::MemoryRegistration* keys) {
    *keys = {1, 0};
    return true;
}

static bool g_fail_register = false;
static bool ConditionalCallback(void*, size_t,
                                butil::IOBuf::MemoryRegistration* keys) {
    if (g_fail_register) {
        errno = EINVAL;
        return false;
    }
    *keys = {1, 0};
    return true;
}

TEST_F(BlockPoolTest, single_thread) {
    FLAGS_rdma_memory_pool_initial_size_mb = 1024;
    FLAGS_rdma_memory_pool_increase_size_mb = 1024;
    FLAGS_rdma_memory_pool_max_regions = 16;
    FLAGS_rdma_memory_pool_buckets = 4;
    EXPECT_TRUE(InitBlockPool(DummyCallback, RdmaAccess::LOCAL_ONLY));

    size_t num = 1024;
    void* buf[num];
    for (size_t i = 0; i < num; ++i) {
        buf[i] = AllocBlock(GetBlockSize(0));
        EXPECT_TRUE(buf[i] != nullptr);
        EXPECT_EQ(0, GetBlockType(buf[i]));
    }
    EXPECT_EQ(1u, GetRegionId(buf[0]));
    uint32_t lkey = 0;
    uint32_t rkey = 0;
    EXPECT_TRUE(GetPoolLKey(buf[0], GetBlockSize(0), &lkey));
    EXPECT_EQ(1u, lkey);
    EXPECT_FALSE(GetPoolRKey(buf[0], GetBlockSize(0), &rkey));
    for (size_t i = 0; i < num; ++i) {
        DeallocBlock(buf[i]);
        buf[i] = nullptr;
    }
    for (size_t i = 0; i < num; ++i) {
        buf[i] = AllocBlock(GetBlockSize(0) + 1);
        EXPECT_TRUE(buf[i] != nullptr);
        EXPECT_EQ(1, GetBlockType(buf[i]));
    }
    for (int i = num - 1; i >= 0; --i) {
        DeallocBlock(buf[i]);
        buf[i] = nullptr;
    }
    for (size_t i = 0; i < num; ++i) {
        buf[i] = AllocBlock(GetBlockSize(2));
        EXPECT_TRUE(buf[i] != nullptr);
        EXPECT_EQ(2, GetBlockType(buf[i]));
    }
    for (int i = num - 1; i >= 0; --i) {
        DeallocBlock(buf[i]);
        buf[i] = nullptr;
    }

    DestroyBlockPool();
}

TEST_F(BlockPoolTest, registration_preserves_fallback_error) {
    FLAGS_rdma_memory_pool_initial_size_mb = 32;
    FLAGS_rdma_memory_pool_increase_size_mb = 32;
    FLAGS_rdma_memory_pool_max_regions = 1;
    FLAGS_rdma_memory_pool_buckets = 1;
    const auto old_register = IbvRegMr;
    BRPC_SCOPE_EXIT { IbvRegMr = old_register; };

    constexpr int kSilentFailure = -1;
    static int first_error;
    static int fallback_error;
    static int attempts;
    IbvRegMr = [](ibv_pd*, void*, size_t, int access) -> ibv_mr* {
        const int entry_errno = errno;
        const bool first = attempts++ == 0;
        EXPECT_EQ(0, entry_errno);
        EXPECT_EQ(IBV_ACCESS_LOCAL_WRITE | (first ? IBV_ACCESS_RELAXED_ORDERING : 0), access);
        const int error = first ? first_error : fallback_error;
        if (error == 0) {
            static ibv_mr mr{};
            return &mr;
        }
        if (error != kSilentFailure) {
            errno = error;
        }
        return nullptr;
    };
    auto check = [](int first, int fallback, int expected) {
        first_error = first;
        fallback_error = fallback;
        attempts = 0;
        errno = EAGAIN;
        const bool ok = InitBlockPool(RegisterPoolRegionForTest, RdmaAccess::LOCAL_ONLY);
        const int error = errno;
        BRPC_SCOPE_EXIT { DestroyBlockPool(); };
        EXPECT_EQ(2, attempts);
        ASSERT_EQ(expected == 0, ok);
        if (!ok) {
            EXPECT_EQ(expected, error);
            EXPECT_EQ(0u, GetRegionNum());
            return;
        }
        void* block = AllocBlock(GetRdmaBlockSize());
        ASSERT_NE(nullptr, block);
        uint32_t lkey = 1;
        EXPECT_TRUE(GetPoolLKey(block, GetRdmaBlockSize(), &lkey));
        EXPECT_EQ(0u, lkey);
        EXPECT_EQ(0, DeallocBlock(block));
    };
    check(kSilentFailure, kSilentFailure, EIO);
    check(EOPNOTSUPP, kSilentFailure, EIO);
    check(kSilentFailure, ENOMEM, ENOMEM);
    check(EOPNOTSUPP, 0, 0);
}

TEST_F(BlockPoolTest, keys_cover_only_the_registered_range) {
    FLAGS_rdma_memory_pool_initial_size_mb = 32;
    FLAGS_rdma_memory_pool_increase_size_mb = 32;
    FLAGS_rdma_memory_pool_max_regions = 1;
    FLAGS_rdma_memory_pool_buckets = 1;
    static char* base;
    static size_t length;
    auto register_region = [](void* addr, size_t size,
                              butil::IOBuf::MemoryRegistration* keys) {
        base = static_cast<char*>(addr);
        length = size;
        *keys = {0, 0};
        return true;
    };
    for (RdmaAccess access : {RdmaAccess::LOCAL_ONLY, RdmaAccess::REMOTE_READ}) {
        ASSERT_TRUE(InitBlockPool(register_region, access));
        BRPC_SCOPE_EXIT { DestroyBlockPool(); };
        uint32_t lkey = 1;
        uint32_t rkey = 1;
        EXPECT_TRUE(GetPoolLKey(base, length, &lkey));
        EXPECT_EQ(0u, lkey);
        EXPECT_EQ(access == RdmaAccess::REMOTE_READ, GetPoolRKey(base, length, &rkey));
        if (access == RdmaAccess::REMOTE_READ) {
            EXPECT_EQ(0u, rkey);
        }
        EXPECT_TRUE(GetPoolLKey(base + length - 1, 1, &lkey));
        EXPECT_EQ(access == RdmaAccess::REMOTE_READ, GetPoolRKey(base + length - 1, 1, &rkey));
        EXPECT_FALSE(GetPoolLKey(base + length - 1, 2, &lkey));
        EXPECT_FALSE(GetPoolRKey(base + length - 1, 2, &rkey));
        EXPECT_FALSE(GetPoolLKey(base, 0, &lkey));
        EXPECT_FALSE(GetPoolRKey(base, 0, &rkey));
        EXPECT_FALSE(GetPoolLKey(base, SIZE_MAX, &lkey));
        EXPECT_FALSE(GetPoolRKey(base, SIZE_MAX, &rkey));
        EXPECT_FALSE(GetPoolLKey(base + length, 1, &lkey));
    }
}

static void* AllocAndDealloc(void* arg) {
    uintptr_t i = (uintptr_t)arg;
    int len = GetBlockSize(i % 3);
    int iterations = 1000;
    while (iterations > 0) {
        void* buf = AllocBlock(len);
        EXPECT_TRUE(buf != nullptr);
        EXPECT_EQ(i % 3, GetBlockType(buf));
        DeallocBlock(buf);
        --iterations;
    }
    return nullptr;
}

TEST_F(BlockPoolTest, multiple_thread) {
    FLAGS_rdma_memory_pool_initial_size_mb = 1024;
    FLAGS_rdma_memory_pool_increase_size_mb = 1024;
    FLAGS_rdma_memory_pool_max_regions = 16;
    FLAGS_rdma_memory_pool_buckets = 4;
    EXPECT_TRUE(InitBlockPool(DummyCallback, RdmaAccess::LOCAL_ONLY));

    uintptr_t thread_num = 32;
    bthread_t tid[thread_num];
    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    uint64_t start_time = butil::cpuwide_time_us();
    for (uintptr_t i = 0; i < thread_num; ++i) {
        ASSERT_EQ(0, bthread_start_background(&tid[i], &attr, AllocAndDealloc, (void*)i));
    }
    for (uintptr_t i = 0; i < thread_num; ++i) {
        ASSERT_EQ(0, bthread_join(tid[i], 0));
    }
    LOG(INFO) << "Total time = " << butil::cpuwide_time_us() - start_time << "us";

    DestroyBlockPool();
}

TEST_F(BlockPoolTest, extend) {
    FLAGS_rdma_memory_pool_initial_size_mb = 64;
    FLAGS_rdma_memory_pool_increase_size_mb = 64;
    FLAGS_rdma_memory_pool_max_regions = 16;
    FLAGS_rdma_memory_pool_buckets = 1;
    EXPECT_TRUE(InitBlockPool(DummyCallback, RdmaAccess::LOCAL_ONLY));

    EXPECT_EQ(1, GetRegionNum());
    size_t num = 15 * 64 * 1024 * 1024 / GetBlockSize(2);
    void* buf[num];
    for (size_t i = 0; i < num; ++i) {
        buf[i] = AllocBlock(65537);
        EXPECT_TRUE(buf[i] != nullptr);
    }
    EXPECT_EQ(16, GetRegionNum());
    for (size_t i = 0; i < num; ++i) {
        DeallocBlock(buf[i]);
    }
    EXPECT_EQ(16, GetRegionNum());

    DestroyBlockPool();
}

TEST_F(BlockPoolTest, memory_not_enough) {
    FLAGS_rdma_memory_pool_initial_size_mb = 64;
    FLAGS_rdma_memory_pool_increase_size_mb = 64;
    FLAGS_rdma_memory_pool_max_regions = 2;
    FLAGS_rdma_memory_pool_buckets = 1;
    EXPECT_TRUE(InitBlockPool(DummyCallback, RdmaAccess::LOCAL_ONLY));

    EXPECT_EQ(1, GetRegionNum());
    size_t num = 64 * 1024 * 1024 / GetBlockSize(2);
    void* buf[num];
    for (size_t i = 0; i < num; ++i) {
        buf[i] = AllocBlock(65537);
        EXPECT_TRUE(buf[i] != nullptr);
    }
    EXPECT_EQ(2, GetRegionNum());
    void* tmp = AllocBlock(65536);
    EXPECT_EQ(ENOMEM, errno);
    EXPECT_EQ(0, GetRegionId(tmp));
    for (size_t i = 0; i < num; ++i) {
        DeallocBlock(buf[i]);
    }
    EXPECT_EQ(2, GetRegionNum());

    DestroyBlockPool();
}

TEST_F(BlockPoolTest, invalid_use) {
    FLAGS_rdma_memory_pool_initial_size_mb = 64;
    FLAGS_rdma_memory_pool_increase_size_mb = 64;
    FLAGS_rdma_memory_pool_max_regions = 2;
    FLAGS_rdma_memory_pool_buckets = 1;
    EXPECT_TRUE(InitBlockPool(DummyCallback, RdmaAccess::LOCAL_ONLY));

    void* buf = AllocBlock(0);
    EXPECT_EQ(nullptr, buf);
    EXPECT_EQ(EINVAL, errno);

    buf = AllocBlock(GetBlockSize(2) + 1);
    EXPECT_EQ(nullptr, buf);
    EXPECT_EQ(EINVAL, errno);

    errno = 0;
    DeallocBlock(nullptr);
    EXPECT_EQ(EINVAL, errno);

    DestroyBlockPool();
}

TEST_F(BlockPoolTest, dump_info) {
    FLAGS_rdma_memory_pool_initial_size_mb = 64;
    FLAGS_rdma_memory_pool_increase_size_mb = 64;
    FLAGS_rdma_memory_pool_max_regions = 2;
    FLAGS_rdma_memory_pool_buckets = 4;
    EXPECT_TRUE(InitBlockPool(DummyCallback, RdmaAccess::LOCAL_ONLY));
    DumpMemoryPoolInfo(std::cout);
    void* buf = AllocBlock(8192);
    DumpMemoryPoolInfo(std::cout);
    DeallocBlock(buf);
    DumpMemoryPoolInfo(std::cout);
    DestroyBlockPool();
}

TEST_F(BlockPoolTest, extend_by_user_default_deleter) {
    const size_t kRegionMB = 4;
    const size_t kRegionBytes = kRegionMB * 1024 * 1024;
    bool inited = false;

    BUTIL_SCOPE_EXIT {
        if (inited) {
            DestroyBlockPool();
        }
        FLAGS_rdma_memory_pool_user_specified_memory = false;
        g_fail_register = false;
    };

    FLAGS_rdma_memory_pool_user_specified_memory = true;
    FLAGS_rdma_memory_pool_initial_size_mb = 64;
    FLAGS_rdma_memory_pool_increase_size_mb = 64;
    FLAGS_rdma_memory_pool_max_regions = 1;
    FLAGS_rdma_memory_pool_buckets = 4;
    ASSERT_TRUE(InitBlockPool(ConditionalCallback, RdmaAccess::LOCAL_ONLY));
    inited = true;

    // Legacy 3-argument API defaults to free() for backward compatibility.
    ExtendBlockPoolOptions default_opt;
    auto* default_fn = default_opt.deleter.target<decltype(&::free)>();
    ASSERT_NE(nullptr, default_fn);
    EXPECT_TRUE(*default_fn == &::free);

    void* region1 = nullptr;
    ASSERT_EQ(0, posix_memalign(&region1, 4096, kRegionBytes));
    g_fail_register = true;
    errno = 0;
    EXPECT_EQ(nullptr, ExtendBlockPoolByUser(region1, kRegionMB, 0));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(0u, GetRegionNum());

    void* region2 = nullptr;
    ASSERT_EQ(0, posix_memalign(&region2, 4096, kRegionBytes));
    g_fail_register = false;
    EXPECT_EQ(region2, ExtendBlockPoolByUser(region2, kRegionMB, 0));
    EXPECT_EQ(1u, GetRegionNum());

    void* buf = AllocBlock(GetBlockSize(0));
    ASSERT_NE(nullptr, buf);
    EXPECT_EQ(0, GetBlockType(buf));
    EXPECT_EQ(0, DeallocBlock(buf));

    // DestroyBlockPool() frees region2 via its default deleter.
    DestroyBlockPool();
    inited = false;
}

TEST_F(BlockPoolTest, extend_by_user_custom_deleter) {
    const size_t kRegionMB = 4;
    const size_t kRegionBytes = kRegionMB * 1024 * 1024;
    bool inited = false;
    int deleter_calls = 0;

    BUTIL_SCOPE_EXIT {
        if (inited) {
            DestroyBlockPool();
        }
        FLAGS_rdma_memory_pool_user_specified_memory = false;
        g_fail_register = false;
    };

    auto alloc_mmap = []() -> void* {
        void* p = mmap(nullptr, kRegionBytes, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        return p == MAP_FAILED ? nullptr : p;
    };

    // Helper options that count deleter calls and munmap the region.
    ExtendBlockPoolOptions mmap_opt;
    mmap_opt.deleter = [&deleter_calls](void* p) {
        ++deleter_calls;
        EXPECT_EQ(0, munmap(p, kRegionBytes));
    };

    // Disabled when flag is false: invokes custom deleter on early return.
    void* region = alloc_mmap();
    ASSERT_NE(nullptr, region);
    FLAGS_rdma_memory_pool_user_specified_memory = false;
    errno = 0;
    EXPECT_EQ(nullptr, ExtendBlockPoolByUser(region, kRegionMB, 0, mmap_opt));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(1, deleter_calls);

    // Calling before InitBlockPool: invokes custom deleter on early return.
    region = alloc_mmap();
    ASSERT_NE(nullptr, region);
    FLAGS_rdma_memory_pool_user_specified_memory = true;
    errno = 0;
    EXPECT_EQ(nullptr, ExtendBlockPoolByUser(region, kRegionMB, 0, mmap_opt));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(2, deleter_calls);

    FLAGS_rdma_memory_pool_initial_size_mb = 64;
    FLAGS_rdma_memory_pool_increase_size_mb = 64;
    FLAGS_rdma_memory_pool_max_regions = 1;
    FLAGS_rdma_memory_pool_buckets = 4;
    ASSERT_TRUE(InitBlockPool(ConditionalCallback, RdmaAccess::LOCAL_ONLY));
    inited = true;
    EXPECT_EQ(0u, GetRegionNum());

    // nullptr region_base must not invoke custom deleter.
    errno = 0;
    EXPECT_EQ(nullptr, ExtendBlockPoolByUser(nullptr, kRegionMB, 0, mmap_opt));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(2, deleter_calls);

    // Unaligned pointer: invokes custom deleter with the passed pointer.
    region = alloc_mmap();
    ASSERT_NE(nullptr, region);
    void* unaligned = static_cast<char*>(region) + 64;
    void* deleted_ptr = nullptr;
    ExtendBlockPoolOptions unaligned_opt;
    unaligned_opt.deleter = [&deleted_ptr, region](void* p) {
        deleted_ptr = p;
        EXPECT_EQ(0, munmap(region, kRegionBytes));
    };
    errno = 0;
    EXPECT_EQ(nullptr, ExtendBlockPoolByUser(unaligned, kRegionMB, 0, unaligned_opt));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(unaligned, deleted_ptr);

    // Invalid block_type / region_size / too small after regularization.
    region = alloc_mmap();
    ASSERT_NE(nullptr, region);
    errno = 0;
    EXPECT_EQ(nullptr, ExtendBlockPoolByUser(region, kRegionMB, -1, mmap_opt));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(3, deleter_calls);

    region = alloc_mmap();
    ASSERT_NE(nullptr, region);
    errno = 0;
    EXPECT_EQ(nullptr, ExtendBlockPoolByUser(region, kRegionMB, 3, mmap_opt));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(4, deleter_calls);

    region = alloc_mmap();
    ASSERT_NE(nullptr, region);
    errno = 0;
    EXPECT_EQ(nullptr, ExtendBlockPoolByUser(region, 0, 0, mmap_opt));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(5, deleter_calls);

    // 4MB is smaller than 2MB (BLOCK_HUGE) * 4 buckets = 8MB.
    region = alloc_mmap();
    ASSERT_NE(nullptr, region);
    errno = 0;
    EXPECT_EQ(nullptr, ExtendBlockPoolByUser(region, kRegionMB, 2, mmap_opt));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(6, deleter_calls);

    // Registration failure (e.g., ibv_reg_mr fails): invokes custom deleter.
    region = alloc_mmap();
    ASSERT_NE(nullptr, region);
    g_fail_register = true;
    errno = 0;
    EXPECT_EQ(nullptr, ExtendBlockPoolByUser(region, kRegionMB, 0, mmap_opt));
    EXPECT_EQ(EINVAL, errno);
    EXPECT_EQ(0u, GetRegionNum());
    EXPECT_EQ(7, deleter_calls);

    // Successful extension: deleter is stored and not called yet.
    region = alloc_mmap();
    ASSERT_NE(nullptr, region);
    g_fail_register = false;
    EXPECT_EQ(region, ExtendBlockPoolByUser(region, kRegionMB, 0, mmap_opt));
    EXPECT_EQ(1u, GetRegionNum());
    EXPECT_EQ(7, deleter_calls);

    void* buf = AllocBlock(GetBlockSize(0));
    ASSERT_NE(nullptr, buf);
    EXPECT_GE(reinterpret_cast<uintptr_t>(buf), reinterpret_cast<uintptr_t>(region));
    EXPECT_LT(reinterpret_cast<uintptr_t>(buf), reinterpret_cast<uintptr_t>(region) + kRegionBytes);
    EXPECT_EQ(0, GetBlockType(buf));
    EXPECT_EQ(0, DeallocBlock(buf));

    // Reaching max_regions: fails with ENOMEM and invokes custom deleter.
    void* region2 = alloc_mmap();
    ASSERT_NE(nullptr, region2);
    errno = 0;
    EXPECT_EQ(nullptr, ExtendBlockPoolByUser(region2, kRegionMB, 0, mmap_opt));
    EXPECT_EQ(ENOMEM, errno);
    EXPECT_EQ(1u, GetRegionNum());
    EXPECT_EQ(8, deleter_calls);

    // Stateful deleter whose destructor and call both clobber errno must not
    // overwrite ENOMEM returned by ExtendBlockPoolByUser().
    struct ErrnoClobberDeleter {
        ErrnoClobberDeleter(int* c, int* d, size_t b)
            : calls(c), dtors(d), bytes(b) {}
        ErrnoClobberDeleter(const ErrnoClobberDeleter&) = default;
        ErrnoClobberDeleter& operator=(const ErrnoClobberDeleter&) = default;
        ~ErrnoClobberDeleter() {
            ++(*dtors);
            errno = 0;
        }
        void operator()(void* p) const {
            ++(*calls);
            EXPECT_EQ(0, munmap(p, bytes));
            errno = EBADF;
        }
        int* calls;
        int* dtors;
        size_t bytes;
    };
    int clobber_calls = 0;
    int clobber_dtors = 0;
    ExtendBlockPoolOptions clobber_opt;
    clobber_opt.deleter = ErrnoClobberDeleter(&clobber_calls, &clobber_dtors, kRegionBytes);
    clobber_dtors = 0;
    void* region3 = alloc_mmap();
    ASSERT_NE(nullptr, region3);
    errno = 0;
    EXPECT_EQ(nullptr, ExtendBlockPoolByUser(region3, kRegionMB, 0, clobber_opt));
    EXPECT_EQ(ENOMEM, errno);
    EXPECT_EQ(1, clobber_calls);
    EXPECT_GE(clobber_dtors, 1);

    // DestroyBlockPool() invokes the transferred custom deleter for `region`.
    DestroyBlockPool();
    inited = false;
    EXPECT_EQ(9, deleter_calls);

    // Empty deleter allows callers to retain external lifetime management.
    ASSERT_TRUE(InitBlockPool(ConditionalCallback, RdmaAccess::LOCAL_ONLY));
    inited = true;
    ExtendBlockPoolOptions noop_opt;
    noop_opt.deleter = nullptr;
    void* ext_region = alloc_mmap();
    ASSERT_NE(nullptr, ext_region);
    BUTIL_SCOPE_EXIT {
        munmap(ext_region, kRegionBytes);
    };

    g_fail_register = true;
    errno = 0;
    EXPECT_EQ(nullptr, ExtendBlockPoolByUser(ext_region, kRegionMB, 0, noop_opt));
    EXPECT_EQ(EINVAL, errno);

    g_fail_register = false;
    EXPECT_EQ(ext_region, ExtendBlockPoolByUser(ext_region, kRegionMB, 0, noop_opt));
    EXPECT_EQ(1u, GetRegionNum());

    DestroyBlockPool();
    inited = false;
}

TEST_F(BlockPoolTest, extend_by_user_size_overflow) {
    bool inited = false;
    int deleter_calls = 0;
    BUTIL_SCOPE_EXIT {
        if (inited) {
            DestroyBlockPool();
        }
        FLAGS_rdma_memory_pool_user_specified_memory = false;
    };
    FLAGS_rdma_memory_pool_initial_size_mb = 64;
    FLAGS_rdma_memory_pool_increase_size_mb = 64;
    FLAGS_rdma_memory_pool_max_regions = 4;
    FLAGS_rdma_memory_pool_buckets = 4;
    FLAGS_rdma_memory_pool_user_specified_memory = true;
    ASSERT_TRUE(InitBlockPool(DummyCallback, RdmaAccess::LOCAL_ONLY));
    inited = true;

    // Both calls must fail before the memory is used, so fake pointers suffice.
    ExtendBlockPoolOptions opt;
    opt.deleter = [&deleter_calls](void*) { ++deleter_calls; };

    // Would wrap around to 4MB if converted to bytes without a check.
    const size_t kOverflowMB = SIZE_MAX / (1024 * 1024) + 1 + 4;
    errno = 0;
    EXPECT_EQ(nullptr, ExtendBlockPoolByUser(reinterpret_cast<void*>(4096),
                                             kOverflowMB, 0, opt));
    EXPECT_EQ(EINVAL, errno);

    // The end of the range would wrap around the address space.
    errno = 0;
    EXPECT_EQ(nullptr, ExtendBlockPoolByUser(
                           reinterpret_cast<void*>(UINTPTR_MAX - 4095),
                           4, 0, opt));
    EXPECT_EQ(EINVAL, errno);

    EXPECT_EQ(2, deleter_calls);
    EXPECT_EQ(0u, GetRegionNum());
}

#endif  // if BRPC_WITH_RDMA

int main(int argc, char* argv[]) {
    testing::InitGoogleTest(&argc, argv);
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true);
    return RUN_ALL_TESTS();
}
