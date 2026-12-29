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
#include <sys/mman.h>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include "bthread/bthread.h"
#include "butil/iobuf.h"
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
DECLARE_int32(rdma_memory_pool_tls_cache_num);
DECLARE_bool(rdma_memory_pool_user_specified_memory);
DECLARE_string(rdma_recv_block_type);
extern void DestroyBlockPool();
extern int GetBlockType(void* buf);
extern size_t GetGlobalLen(int block_type);
extern size_t GetRegionNum();
void InstallIOBufHooksForTest();
}
}

using namespace brpc::rdma;

static bool DummyCallback(void*, size_t, RdmaAccess, MemoryRegistration* keys) {
    *keys = {1, 0};
    return true;
}

static bool g_fail_register = false;
static bool ConditionalCallback(void*, size_t, RdmaAccess, MemoryRegistration* keys) {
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

TEST_F(BlockPoolTest, registration_preserves_callback_error) {
    FLAGS_rdma_memory_pool_initial_size_mb = 32;
    FLAGS_rdma_memory_pool_increase_size_mb = 32;
    FLAGS_rdma_memory_pool_max_regions = 1;
    FLAGS_rdma_memory_pool_buckets = 1;
    auto check = [](RegisterCallback callback, int expected) {
        errno = EAGAIN;
        const bool ok = InitBlockPool(callback, RdmaAccess::LOCAL_ONLY);
        const int error = errno;
        EXPECT_FALSE(ok);
        EXPECT_EQ(expected, error);
        EXPECT_EQ(0u, GetRegionNum());
        DestroyBlockPool();
    };
    check([](void*, size_t, RdmaAccess, MemoryRegistration*) { return false; }, EIO);
    check([](void*, size_t, RdmaAccess, MemoryRegistration*) {
        errno = ENOMEM;
        return false;
    }, ENOMEM);
}

TEST_F(BlockPoolTest, keys_cover_only_the_registered_range) {
    FLAGS_rdma_memory_pool_initial_size_mb = 32;
    FLAGS_rdma_memory_pool_increase_size_mb = 32;
    FLAGS_rdma_memory_pool_max_regions = 1;
    FLAGS_rdma_memory_pool_buckets = 1;
    static char* base;
    static size_t length;
    auto register_region = [](void* addr, size_t size, RdmaAccess, MemoryRegistration* keys) {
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

TEST_F(BlockPoolTest, dump_during_user_registration) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    FLAGS_rdma_memory_pool_user_specified_memory = true;
    FLAGS_rdma_memory_pool_buckets = 1;
    auto register_region = [](void* addr, size_t size, RdmaAccess access,
                              MemoryRegistration* keys) {
        // ExtendBlockPoolByUser holds extend_lock while calling us.
        std::ostringstream os;
        DumpMemoryPoolInfo(os);
        EXPECT_NE(std::string::npos,
                  os.str().find("\tFor block size 8192:\n\t\tBucket 0: {0, 0}\n"))
            << os.str();
        return DummyCallback(addr, size, access, keys);
    };
    ASSERT_TRUE(InitBlockPool(register_region, RdmaAccess::LOCAL_ONLY));
    BUTIL_SCOPE_EXIT { DestroyBlockPool(); };

    void* region = nullptr;
    ASSERT_EQ(0, posix_memalign(&region, 4096, 1024 * 1024));
    ASSERT_EQ(region, ExtendBlockPoolByUser(region, 1, 0));
    std::ostringstream os;
    DumpMemoryPoolInfo(os);
    EXPECT_NE(std::string::npos,
              os.str().find("\tFor block size 8192:\n\t\tBucket 0: {0, 1048576}\n"))
        << os.str();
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

TEST_F(BlockPoolTest, dump_info_after_thread_exit) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    FLAGS_rdma_memory_pool_initial_size_mb = 64;
    FLAGS_rdma_memory_pool_increase_size_mb = 64;
    FLAGS_rdma_memory_pool_max_regions = 2;
    FLAGS_rdma_memory_pool_buckets = 4;
    FLAGS_rdma_memory_pool_tls_cache_num = 128;
    ASSERT_TRUE(InitBlockPool(DummyCallback, RdmaAccess::LOCAL_ONLY));
    BUTIL_SCOPE_EXIT { DestroyBlockPool(); };

    // Keep enough pthreads alive simultaneously so their combined stack+TLS
    // mappings exceed glibc's stack cache (~40 MiB) and get munmap'd on exit.
    constexpr size_t kNumThreads = 24;
    std::mutex mu;
    std::condition_variable cv;
    size_t ready = 0;
    bool release = false;

    std::vector<std::thread> threads;
    threads.reserve(kNumThreads);
    for (size_t i = 0; i < kNumThreads; ++i) {
        threads.emplace_back([&]() {
            void* buf = AllocBlock(GetBlockSize(0));
            EXPECT_NE(nullptr, buf);
            if (buf != nullptr) {
                EXPECT_EQ(0, DeallocBlock(buf));
            }

            std::unique_lock<std::mutex> lk(mu);
            if (++ready == kNumThreads) {
                cv.notify_all();
            }
            cv.wait(lk, [&]() { return release; });
        });
    }

    {
        std::unique_lock<std::mutex> lk(mu);
        cv.wait(lk, [&]() { return ready == kNumThreads; });

        std::ostringstream active_oss;
        DumpMemoryPoolInfo(active_oss);
        const std::string active_dump = active_oss.str();
        EXPECT_NE(std::string::npos, active_dump.find("\tThread 23: "))
            << active_dump;
        EXPECT_EQ(std::string::npos, active_dump.find("\tThread 24:"))
            << active_dump;

        release = true;
    }
    cv.notify_all();
    for (auto& t : threads) {
        t.join();
    }

    void* main_buf = AllocBlock(GetBlockSize(0));
    ASSERT_NE(nullptr, main_buf);
    EXPECT_EQ(0, DeallocBlock(main_buf));

    std::ostringstream oss;
    DumpMemoryPoolInfo(oss);
    const std::string dump = oss.str();
    const std::string prefix = "\tThread 0: ";
    const size_t pos = dump.find(prefix);
    ASSERT_NE(std::string::npos, pos) << dump;
    const size_t cached_bytes = std::stoull(dump.substr(pos + prefix.size()));
    EXPECT_GE(cached_bytes, GetBlockSize(0)) << dump;
    EXPECT_EQ(0u, cached_bytes % GetBlockSize(0)) << dump;
    EXPECT_EQ(std::string::npos, dump.find("\tThread 1:")) << dump;

    // Exercise concurrent thread registration/exit against DumpMemoryPoolInfo.
    std::atomic<bool> stop{false};
    std::atomic<size_t> dumps_done{0};
    std::thread dumper([&]() {
        while (!stop.load(std::memory_order_relaxed) ||
               dumps_done.load(std::memory_order_relaxed) == 0) {
            std::ostringstream sink;
            DumpMemoryPoolInfo(sink);
            dumps_done.fetch_add(1, std::memory_order_relaxed);
        }
    });
    for (int round = 0; round < 16 ||
                    dumps_done.load(std::memory_order_relaxed) == 0; ++round) {
        std::vector<std::thread> batch;
        batch.reserve(4);
        for (int j = 0; j < 4; ++j) {
            batch.emplace_back([]() {
                void* p = AllocBlock(GetBlockSize(0));
                EXPECT_NE(nullptr, p);
                if (p != nullptr) {
                    EXPECT_EQ(0, DeallocBlock(p));
                }
            });
        }
        for (auto& t : batch) {
            t.join();
        }
    }
    stop.store(true, std::memory_order_relaxed);
    dumper.join();
    EXPECT_GT(dumps_done.load(std::memory_order_relaxed), 0u);

    std::ostringstream final_oss;
    DumpMemoryPoolInfo(final_oss);
    const std::string final_dump = final_oss.str();
    EXPECT_NE(std::string::npos, final_dump.find("\tThread 0: ")) << final_dump;
    EXPECT_EQ(std::string::npos, final_dump.find("\tThread 1:")) << final_dump;
}

TEST_F(BlockPoolTest, recycle_prefetched_tls_blocks_on_alloc_only_thread_exit) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    FLAGS_rdma_recv_block_type = "default";
    constexpr int32_t kPoolMB = 32;
    FLAGS_rdma_memory_pool_initial_size_mb = kPoolMB;
    FLAGS_rdma_memory_pool_increase_size_mb = kPoolMB;
    FLAGS_rdma_memory_pool_max_regions = 1;
    FLAGS_rdma_memory_pool_buckets = 1;
    FLAGS_rdma_memory_pool_tls_cache_num = 128;
    ASSERT_TRUE(InitBlockPool(DummyCallback, RdmaAccess::LOCAL_ONLY));
    BUTIL_SCOPE_EXIT { DestroyBlockPool(); };

    auto expect_dump_idle_size = [](size_t idle_bytes) {
        std::ostringstream os;
        DumpMemoryPoolInfo(os);
        const std::string expected =
            "\tFor block size " + std::to_string(GetBlockSize(0)) +
            ":\n\t\tBucket 0: {" + std::to_string(idle_bytes) + ", 0}\n";
        EXPECT_NE(std::string::npos, os.str().find(expected))
            << "Expected " << expected << os.str();
    };

    // Populate the global idle list with single-block nodes via a worker exit.
    std::thread seeder([]() {
        std::vector<void*> bufs(64, nullptr);
        for (size_t i = 0; i < bufs.size(); ++i) {
            bufs[i] = AllocBlock(GetBlockSize(0));
            ASSERT_NE(nullptr, bufs[i]);
        }
        for (void* p : bufs) {
            EXPECT_EQ(0, DeallocBlock(p));
        }
    });
    seeder.join();
    const size_t total_bytes = static_cast<size_t>(kPoolMB) * 1024 * 1024;
    EXPECT_EQ(total_bytes, GetGlobalLen(0));
    expect_dump_idle_size(total_bytes);

    // An alloc-only thread prefetches extra single-block nodes into TLS during
    // AllocBlock() and exits without ever calling DeallocBlock().
    void* handed_off = nullptr;
    std::thread producer([&]() {
        handed_off = AllocBlock(GetBlockSize(0));
        ASSERT_NE(nullptr, handed_off);
        EXPECT_LT(GetGlobalLen(0), total_bytes - GetBlockSize(0));
        expect_dump_idle_size(GetGlobalLen(0));
    });
    producer.join();
    EXPECT_EQ(total_bytes - GetBlockSize(0), GetGlobalLen(0));
    expect_dump_idle_size(total_bytes - GetBlockSize(0));
    EXPECT_EQ(0, DeallocBlock(handed_off));

    const size_t total_blocks = total_bytes / GetBlockSize(0);
    std::vector<void*> all_blocks(total_blocks, nullptr);
    for (size_t i = 0; i < total_blocks; ++i) {
        all_blocks[i] = AllocBlock(GetBlockSize(0));
        ASSERT_NE(nullptr, all_blocks[i]) << "Leaked blocks at index " << i;
    }
    EXPECT_EQ(0u, GetGlobalLen(0));
    expect_dump_idle_size(0);

    for (void* p : all_blocks) {
        EXPECT_EQ(0, DeallocBlock(p));
    }
    expect_dump_idle_size(GetGlobalLen(0));
}

static auto SaveIOBufHooks() {
    const auto alloc = butil::iobuf::blockmem_allocate.load(butil::memory_order_acquire);
    const auto dealloc = butil::iobuf::blockmem_deallocate.load(butil::memory_order_acquire);
    return butil::MakeScopeGuard([alloc, dealloc] {
        butil::iobuf::blockmem_allocate.store(alloc, butil::memory_order_release);
        butil::iobuf::blockmem_deallocate.store(dealloc, butil::memory_order_release);
    });
}

TEST_F(BlockPoolTest, rdma_hooks_release_preexisting_iobuf_block) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    FLAGS_rdma_memory_pool_user_specified_memory = true;
    // Allocate a block with a single reference, outside the IOBuf TLS cache.
    auto* block = butil::iobuf::create_block();
    ASSERT_NE(nullptr, block);
    ASSERT_TRUE(InitBlockPool(DummyCallback, RdmaAccess::LOCAL_ONLY));
    BUTIL_SCOPE_EXIT { DestroyBlockPool(); };
    auto restore_hooks = SaveIOBufHooks();

    static thread_local void* tracked;
    static thread_local int releases;
    tracked = block;
    releases = 0;
    const auto track_free = +[](void* buf) {
        if (buf == tracked) {
            ++releases;
            errno = EBADF;
        }
        ::free(buf);
    };
    butil::iobuf::blockmem_deallocate.store(track_free, butil::memory_order_release);
    InstallIOBufHooksForTest();
    EXPECT_NE(track_free, butil::iobuf::blockmem_deallocate.load(butil::memory_order_acquire));
    errno = EAGAIN;
    block->dec_ref();
    EXPECT_EQ(EAGAIN, errno);
    EXPECT_EQ(1, releases);
    tracked = nullptr;
}

TEST_F(BlockPoolTest, iobuf_tls_exit_after_recycle_all) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    FLAGS_rdma_recv_block_type = "default";
    constexpr int32_t kPoolMB = 32;
    FLAGS_rdma_memory_pool_initial_size_mb = kPoolMB;
    FLAGS_rdma_memory_pool_increase_size_mb = kPoolMB;
    FLAGS_rdma_memory_pool_max_regions = 1;
    FLAGS_rdma_memory_pool_buckets = 1;
    FLAGS_rdma_memory_pool_tls_cache_num = 16;
    ASSERT_TRUE(InitBlockPool(DummyCallback, RdmaAccess::LOCAL_ONLY));
    BUTIL_SCOPE_EXIT { DestroyBlockPool(); };
    auto restore_hooks = SaveIOBufHooks();
    InstallIOBufHooksForTest();

    // share_tls_block() registers remove_tls_block_chain before block_pool
    // registers its thread_atexit hook. LIFO teardown runs RecycleAll first and
    // then releases IOBuf's TLS block back into DeallocBlock().
    constexpr size_t kNumThreads = 24;
    std::mutex mu;
    std::condition_variable cv;
    size_t ready = 0;
    bool release = false;

    std::vector<std::thread> threads;
    threads.reserve(kNumThreads);
    for (size_t i = 0; i < kNumThreads; ++i) {
        threads.emplace_back([&]() {
            butil::IOBuf buf;
            const std::string payload(GetBlockSize(0), 'a');
            EXPECT_EQ(0, buf.append(payload));
            buf.clear();

            std::unique_lock<std::mutex> lk(mu);
            if (++ready == kNumThreads) {
                cv.notify_all();
            }
            cv.wait(lk, [&]() { return release; });
        });
    }

    {
        std::unique_lock<std::mutex> lk(mu);
        cv.wait(lk, [&]() { return ready == kNumThreads; });

        std::ostringstream active_oss;
        DumpMemoryPoolInfo(active_oss);
        const std::string active_dump = active_oss.str();
        EXPECT_NE(std::string::npos, active_dump.find("\tThread 23: "))
            << active_dump;
        EXPECT_EQ(std::string::npos, active_dump.find("\tThread 24:"))
            << active_dump;

        release = true;
    }
    cv.notify_all();
    for (auto& t : threads) {
        t.join();
    }

    std::ostringstream oss;
    DumpMemoryPoolInfo(oss);
    const std::string dump = oss.str();
    EXPECT_EQ(std::string::npos, dump.find("\tThread 0:")) << dump;

    const size_t total_blocks =
        (static_cast<size_t>(kPoolMB) * 1024 * 1024) / GetBlockSize(0);
    std::vector<void*> all_blocks(total_blocks, nullptr);
    for (size_t i = 0; i < total_blocks; ++i) {
        all_blocks[i] = AllocBlock(GetBlockSize(0));
        ASSERT_NE(nullptr, all_blocks[i]) << "Leaked blocks at index " << i;
    }
    for (void* p : all_blocks) {
        EXPECT_EQ(0, DeallocBlock(p));
    }
}

#endif  // if BRPC_WITH_RDMA

int main(int argc, char* argv[]) {
    testing::InitGoogleTest(&argc, argv);
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true);
    return RUN_ALL_TESTS();
}
