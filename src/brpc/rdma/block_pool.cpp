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

#if BRPC_WITH_RDMA

#include <errno.h>
#include <pthread.h>
#include <ostream>
#include <stdlib.h>
#include <utility>
#include <vector>
#include <gflags/gflags.h>
#include "butil/atomicops.h"
#include "butil/fast_rand.h"
#include "butil/iobuf.h"
#include "butil/object_pool.h"
#include "butil/scoped_lock.h"
#include "butil/thread_local.h"
#include "butil/memory/scope_guard.h"
#include "brpc/rdma/block_pool.h"
#include "brpc/rdma/srq_receive_pool.h"

namespace brpc {
namespace rdma {

DEFINE_int32(rdma_memory_pool_initial_size_mb, 1024,
             "Initial size of memory pool for RDMA (MB)");
DEFINE_int32(rdma_memory_pool_increase_size_mb, 1024,
             "Increased size of memory pool for RDMA (MB)");
DEFINE_int32(rdma_memory_pool_max_regions, 3, "Max number of regions");
DEFINE_int32(rdma_memory_pool_buckets, 4, "Number of buckets to reduce race");
DEFINE_int32(rdma_memory_pool_tls_cache_num, 128, "Number of cached block in tls");
DEFINE_bool(rdma_memory_pool_user_specified_memory, false,
            "If true, the user must call UserExtendBlockPool() to extend "
            "memory. bRPC will not handle memory extension.");
DEFINE_string(rdma_recv_block_type, "default", "Default size type for recv WR: "
              "default(8KB - 32B)/large(64KB - 32B)/huge(2MB - 32B)");

static RegisterCallback g_register_cb = nullptr;
static RdmaAccess g_pool_access = RdmaAccess::LOCAL_ONLY;

// Number of bytes in 1MB
static const size_t BYTES_IN_MB = 1048576;

static const int BLOCK_DEFAULT = 0; // 8KB
static const int BLOCK_LARGE = 1;  // 64KB
static const int BLOCK_HUGE = 2;  // 2MB
static const int BLOCK_SIZE_COUNT = 3;
static size_t g_block_size[BLOCK_SIZE_COUNT] = { 8192, 65536, 2 * BYTES_IN_MB };

struct IdleNode {
    void* start;
    size_t len;
    IdleNode* next;
};

struct Region {
    uintptr_t start{};
    size_t size{};
    uint32_t block_type{BLOCK_DEFAULT};
    MemoryRegistration keys{};
};

static const int32_t RDMA_MEMORY_POOL_MIN_REGIONS = 1;
static const int32_t RDMA_MEMORY_POOL_MAX_REGIONS = 16;
static Region g_regions[RDMA_MEMORY_POOL_MAX_REGIONS];
static butil::atomic<int> g_region_num(0);

static const int32_t RDMA_MEMORY_POOL_MIN_SIZE = 32;  // 16MB
static const int32_t RDMA_MEMORY_POOL_MAX_SIZE = 1048576;  // 1TB

static const int32_t RDMA_MEMORY_POOL_MIN_BUCKETS = 1;
static const int32_t RDMA_MEMORY_POOL_MAX_BUCKETS = 16;
static size_t g_buckets = 1;

static butil::Mutex* g_dump_mutex = nullptr;

// Only for default block size
struct TlsIdleCache {
    IdleNode* list;
    butil::atomic<size_t> num;
    TlsIdleCache* prev;
    TlsIdleCache* next;
    bool registered;
    bool atexit_registered;
    bool exiting;
};
static BUTIL_THREAD_LOCAL(TlsIdleCache, tls_idle_cache,
                          {nullptr, {0}, nullptr, nullptr, false, false, false});
static pthread_mutex_t g_tls_info_mutex = PTHREAD_MUTEX_INITIALIZER;
static TlsIdleCache* g_tls_info_head = nullptr;
static TlsIdleCache* g_tls_info_tail = nullptr;

void RecycleAll();

static void RecycleAllOnThreadExit() {
    tls_idle_cache().exiting = true;
    RecycleAll();
}

static bool RegisterTlsCache(TlsIdleCache* cache) {
    if (cache->exiting) {
        return false;
    }
    if (cache->registered) {
        return true;
    }
    if (!cache->atexit_registered) {
        if (butil::thread_atexit(RecycleAllOnThreadExit) != 0) {
            return false;
        }
        cache->atexit_registered = true;
    }
    BAIDU_SCOPED_LOCK(g_tls_info_mutex);
    if (!cache->registered) {
        cache->prev = g_tls_info_tail;
        cache->next = nullptr;
        if (g_tls_info_tail != nullptr) {
            g_tls_info_tail->next = cache;
        } else {
            g_tls_info_head = cache;
        }
        g_tls_info_tail = cache;
        cache->registered = true;
    }
    return true;
}

static IdleNode* DetachTlsCache(TlsIdleCache* cache) {
    BAIDU_SCOPED_LOCK(g_tls_info_mutex);
    IdleNode* list = cache->list;
    cache->list = nullptr;
    cache->num.store(0, butil::memory_order_relaxed);
    if (cache->registered) {
        if (cache->prev != nullptr) {
            cache->prev->next = cache->next;
        } else {
            g_tls_info_head = cache->next;
        }
        if (cache->next != nullptr) {
            cache->next->prev = cache->prev;
        } else {
            g_tls_info_tail = cache->prev;
        }
        cache->prev = nullptr;
        cache->next = nullptr;
        cache->registered = false;
    }
    return list;
}

// For each block size, there are some buckets of idle list to reduce race.
struct GlobalInfo {
    std::vector<IdleNode*> idle_list[BLOCK_SIZE_COUNT];
    std::vector<butil::Mutex*> lock[BLOCK_SIZE_COUNT];
    // Free bytes in each global idle_list, excluding TLS caches.
    butil::atomic<size_t> idle_size[BLOCK_SIZE_COUNT][RDMA_MEMORY_POOL_MAX_BUCKETS];
    int region_num[BLOCK_SIZE_COUNT];
    butil::Mutex extend_lock;
    std::vector<IdleNode*> expansion_list[BLOCK_SIZE_COUNT];
    butil::atomic<size_t> expansion_size[BLOCK_SIZE_COUNT][RDMA_MEMORY_POOL_MAX_BUCKETS];
    RegionDeleter region_deleters[RDMA_MEMORY_POOL_MAX_REGIONS];
};
static GlobalInfo* g_info = nullptr;

// Writers already hold the bucket lock or extend_lock. Only diagnostics
// read these counters without the corresponding lock.
static inline void AddSizeLocked(butil::atomic<size_t>& size, size_t bytes) {
    size.store(size.load(butil::memory_order_relaxed) + bytes,
               butil::memory_order_relaxed);
}

static Region* GetRegion(const void* buf) {
    if (buf == nullptr) {
        errno = EINVAL;
        return nullptr;
    }

    uintptr_t addr = reinterpret_cast<uintptr_t>(buf);
    int count = g_region_num.load(butil::memory_order_acquire);
    for (int i = 0; i < count; ++i) {
        Region& region = g_regions[i];
        if (addr >= region.start && addr - region.start < region.size) {
            return &region;
        }
    }
    return nullptr;
}

uint32_t GetRegionId(const void* buf) {
    uint32_t lkey = 0;
    GetPoolLKey(buf, 1, &lkey);
    return lkey;
}

bool GetPoolLKey(const void* buf, size_t size, uint32_t* lkey) {
    const Region* region = GetRegion(buf);
    if (region != nullptr) {
        if (size == 0 ||
            size > region->size - (reinterpret_cast<uintptr_t>(buf) - region->start)) {
            return false;
        }
        *lkey = region->keys.lkey;
        return true;
    }
    return SrqReceivePool::GetRegionLKey(buf, size, lkey);
}

bool GetPoolRKey(const void* buf, size_t size, uint32_t* rkey) {
    // Acquire g_region_num inside GetRegion() before reading g_pool_access,
    // which InitBlockPool() writes prior to releasing the first region.
    const Region* region = GetRegion(buf);
    if (region == nullptr || g_pool_access != RdmaAccess::REMOTE_READ ||
        size == 0 ||
        size > region->size - (reinterpret_cast<uintptr_t>(buf) - region->start)) {
        return false;
    }
    *rkey = region->keys.rkey;
    return true;
}

static void* ExtendBlockPoolImpl(void* region_base, size_t region_size,
                                 int block_type, RegionDeleter* deleter) {
    IdleNode* node[RDMA_MEMORY_POOL_MAX_BUCKETS];
    size_t allocated = 0;
    auto cleanup = butil::MakeScopeGuard([&]() {
        const int saved_errno = errno;
        for (size_t i = 0; i < allocated; ++i) {
            butil::return_object<IdleNode>(node[i]);
        }
        errno = saved_errno;
    });

    int count = g_region_num.load(butil::memory_order_relaxed);
    if (count == FLAGS_rdma_memory_pool_max_regions) {
        LOG_EVERY_SECOND(ERROR) << "Memory pool reaches max regions";
        errno = ENOMEM;
        return nullptr;
    }

    // Acquire bookkeeping before registration. After a successful registration
    // the region must remain allocated for the lifetime of the MR.
    for (; allocated < g_buckets; ++allocated) {
        node[allocated] = butil::get_object<IdleNode>();
        if (node[allocated] == nullptr) {
            PLOG_EVERY_SECOND(ERROR) << "Memory not enough";
            errno = ENOMEM;
            return nullptr;
        }
    }

    MemoryRegistration keys{};
    errno = 0;
    if (!g_register_cb(region_base, region_size, g_pool_access, &keys)) {
        if (errno == 0) {
            errno = EIO;
        }
        return nullptr;
    }

    Region* region = &g_regions[count];
    region->start = reinterpret_cast<uintptr_t>(region_base);
    region->size = region_size;
    region->keys = keys;
    region->block_type = block_type;
    g_info->region_deleters[count] = deleter != nullptr ? std::move(*deleter) : nullptr;
    g_region_num.store(count + 1, butil::memory_order_release);
    cleanup.dismiss();

    for (size_t i = 0; i < g_buckets; ++i) {
        node[i]->start = (void*)(region->start + i * (region_size / g_buckets));
        node[i]->len = region_size / g_buckets;
        node[i]->next = g_info->expansion_list[block_type][i];
        g_info->expansion_list[block_type][i] = node[i];
        AddSizeLocked(g_info->expansion_size[block_type][i], node[i]->len);
    }
    g_info->region_num[block_type]++;

    return region_base;
}

// Extend the block pool with a newly allocated and registered region.
static void* ExtendBlockPool(size_t region_size, int block_type) {
    if (region_size < 1 || region_size > SIZE_MAX / BYTES_IN_MB ||
        block_type < 0 || block_type >= BLOCK_SIZE_COUNT) {
        errno = EINVAL;
        return nullptr;
    }

    if (FLAGS_rdma_memory_pool_user_specified_memory) {
        LOG_EVERY_SECOND(ERROR) << "Fail to extend new region, "
                                   "rdma_memory_pool_user_specified_memory is "
                                   "true, ExtendBlockPool is disabled";
        return nullptr;
    }

    // Regularize region size
    region_size = region_size * BYTES_IN_MB / g_block_size[block_type] / g_buckets;
    region_size *= g_block_size[block_type] * g_buckets;
    if (region_size == 0) {
        errno = EINVAL;
        return nullptr;
    }

    LOG(INFO) << "Start extend rdma memory " << region_size / BYTES_IN_MB << "MB";

    void* region_base = nullptr;
    if (posix_memalign(&region_base, 4096, region_size) != 0) {
        PLOG_EVERY_SECOND(ERROR) << "Memory not enough";
        return nullptr;
    }
    auto region_base_guard = butil::MakeScopeGuard([region_base]() {
        int saved_errno = errno;
        free(region_base);
        errno = saved_errno;
    });

    RegionDeleter deleter = ::free;
    void* ret = ExtendBlockPoolImpl(region_base, region_size, block_type, &deleter);
    if (ret != nullptr) {
        region_base_guard.dismiss();
    }
    return ret;
}

void* ExtendBlockPoolByUser(void* region_base, size_t region_size, int block_type) {
    return ExtendBlockPoolByUser(region_base, region_size, block_type,
                                 ExtendBlockPoolOptions());
}

void* ExtendBlockPoolByUser(void* region_base, size_t region_size, int block_type,
                            const ExtendBlockPoolOptions& options) {
    auto region_base_guard = butil::MakeScopeGuard([region_base, &options]() {
        if (region_base != nullptr && options.deleter) {
            int saved_errno = errno;
            options.deleter(region_base);
            errno = saved_errno;
        }
    });

    if (!FLAGS_rdma_memory_pool_user_specified_memory) {
        LOG_EVERY_SECOND(ERROR) << "User extend memory is disabled";
        errno = EINVAL;
        return nullptr;
    }
    if (!g_info) {
        LOG_EVERY_SECOND(ERROR) << "Block pool is not initialized";
        errno = EINVAL;
        return nullptr;
    }
    if (region_base == nullptr) {
        LOG_EVERY_SECOND(ERROR) << "region_base must not be nullptr";
        errno = EINVAL;
        return nullptr;
    }
    if (reinterpret_cast<uintptr_t>(region_base) % 4096 != 0) {
        LOG_EVERY_SECOND(ERROR) << "region_base must be 4096 aligned";
        errno = EINVAL;
        return nullptr;
    }
    if (region_size < 1 || region_size > SIZE_MAX / BYTES_IN_MB ||
        block_type < 0 || block_type >= BLOCK_SIZE_COUNT) {
        LOG_EVERY_SECOND(ERROR) << "Invalid region_size=" << region_size
                                << " or block_type=" << block_type;
        errno = EINVAL;
        return nullptr;
    }

    region_size =
        region_size * BYTES_IN_MB / g_block_size[block_type] / g_buckets;
    region_size *= g_block_size[block_type] * g_buckets;
    if (region_size == 0 ||
        region_size > UINTPTR_MAX - reinterpret_cast<uintptr_t>(region_base)) {
        LOG_EVERY_SECOND(ERROR) << "Invalid regularized region_size=" << region_size
                                << " for block_type=" << block_type
                                << " and buckets=" << g_buckets;
        errno = EINVAL;
        return nullptr;
    }

    RegionDeleter deleter = options.deleter;
    void* ret = nullptr;
    int saved_errno = 0;
    {
        BAIDU_SCOPED_LOCK(g_info->extend_lock);
        ret = ExtendBlockPoolImpl(region_base, region_size, block_type, &deleter);
        if (ret == nullptr) {
            saved_errno = errno;
        }
    }
    if (ret != nullptr) {
        region_base_guard.dismiss();
    } else {
        deleter = nullptr;
        errno = saved_errno;
    }
    return ret;
}

bool InitBlockPool(RegisterCallback register_keys, RdmaAccess access) {
    if (register_keys == nullptr) {
        errno = EINVAL;
        return false;
    }
    if (g_register_cb != nullptr) {
        LOG(WARNING) << "Do not initialize block pool repeatedly";
        errno = EINVAL;
        return false;
    }
    g_register_cb = register_keys;
    g_pool_access = access;
    if (FLAGS_rdma_memory_pool_max_regions < RDMA_MEMORY_POOL_MIN_REGIONS ||
        FLAGS_rdma_memory_pool_max_regions > RDMA_MEMORY_POOL_MAX_REGIONS) {
        LOG(WARNING) << "rdma_memory_pool_max_regions("
                     << FLAGS_rdma_memory_pool_max_regions << ") not in ["
                     << RDMA_MEMORY_POOL_MIN_REGIONS << ","
                     << RDMA_MEMORY_POOL_MAX_REGIONS << "]!";
        errno = EINVAL;
        return false;
    }
    if (FLAGS_rdma_memory_pool_initial_size_mb < RDMA_MEMORY_POOL_MIN_SIZE ||
        FLAGS_rdma_memory_pool_initial_size_mb > RDMA_MEMORY_POOL_MAX_SIZE) {
        LOG(WARNING) << "rdma_memory_pool_initial_size_mb("
                     << FLAGS_rdma_memory_pool_initial_size_mb << ") not in ["
                     << RDMA_MEMORY_POOL_MIN_SIZE << ","
                     << RDMA_MEMORY_POOL_MAX_SIZE << "]!";
        errno = EINVAL;
        return false;
    }
    if (FLAGS_rdma_memory_pool_increase_size_mb < RDMA_MEMORY_POOL_MIN_SIZE ||
        FLAGS_rdma_memory_pool_increase_size_mb > RDMA_MEMORY_POOL_MAX_SIZE) {
        LOG(WARNING) << "rdma_memory_pool_increase_size_mb("
                     << FLAGS_rdma_memory_pool_increase_size_mb << ") not in ["
                     << RDMA_MEMORY_POOL_MIN_SIZE << ","
                     << RDMA_MEMORY_POOL_MAX_SIZE << "]!";
        errno = EINVAL;
        return false;
    }
    if (FLAGS_rdma_memory_pool_buckets < RDMA_MEMORY_POOL_MIN_BUCKETS ||
        FLAGS_rdma_memory_pool_buckets > RDMA_MEMORY_POOL_MAX_BUCKETS) {
        LOG(WARNING) << "rdma_memory_pool_buckets("
                     << FLAGS_rdma_memory_pool_buckets << ") not in ["
                     << RDMA_MEMORY_POOL_MIN_BUCKETS << ","
                     << RDMA_MEMORY_POOL_MAX_BUCKETS << "]!";
        errno = EINVAL;
        return false;
    }
    g_buckets = FLAGS_rdma_memory_pool_buckets;
    g_info = new GlobalInfo;

    for (int i = 0; i < BLOCK_SIZE_COUNT; ++i) {
        g_info->idle_list[i].resize(g_buckets, nullptr);
        if (g_info->idle_list[i].size() != g_buckets) {
            return false;
        }
        g_info->lock[i].resize(g_buckets, nullptr);
        if (g_info->lock[i].size() != g_buckets) {
            return false;
        }
        g_info->region_num[i] = 0;
        for (size_t j = 0; j < g_buckets; ++j) {
            g_info->lock[i][j] = new butil::Mutex;
            g_info->idle_size[i][j].store(0, butil::memory_order_relaxed);
            g_info->expansion_size[i][j].store(0, butil::memory_order_relaxed);
        }
        g_info->expansion_list[i].resize(g_buckets, nullptr);
        if (g_info->expansion_list[i].size() != g_buckets) {
            return false;
        }
    }

    g_dump_mutex = new butil::Mutex;

    if (FLAGS_rdma_memory_pool_user_specified_memory) {
        return true;
    }

    if (ExtendBlockPool(FLAGS_rdma_memory_pool_initial_size_mb,
                        GetRdmaBlockType()) != nullptr) {
        return true;
    }
    return false;
}

static void MoveExpansionList2EmptyIdleList(int block_type, size_t index) {
    CHECK(nullptr == g_info->idle_list[block_type][index]);

    g_info->idle_list[block_type][index] = g_info->expansion_list[block_type][index];
    auto& expansion_size = g_info->expansion_size[block_type][index];
    AddSizeLocked(g_info->idle_size[block_type][index],
                  expansion_size.load(butil::memory_order_relaxed));
    g_info->expansion_list[block_type][index] = nullptr;
    expansion_size.store(0, butil::memory_order_relaxed);
}

static void* AllocBlockFrom(int block_type) {
    void* ptr = nullptr;
    TlsIdleCache* tls_cache = nullptr;
    if (block_type == 0) {
        tls_cache = &tls_idle_cache();
        if (tls_cache->list != nullptr) {
            size_t num = tls_cache->num.load(butil::memory_order_relaxed);
            CHECK(num > 0);
            IdleNode* n = tls_cache->list;
            tls_cache->list = n->next;
            ptr = n->start;
            butil::return_object<IdleNode>(n);
            tls_cache->num.store(num - 1, butil::memory_order_relaxed);
            return ptr;
        }
    }

    size_t index = butil::fast_rand() % g_buckets;
    BAIDU_SCOPED_LOCK(*g_info->lock[block_type][index]);
    IdleNode* node = g_info->idle_list[block_type][index];
    if (nullptr == node) {
        BAIDU_SCOPED_LOCK(g_info->extend_lock);
        node = g_info->idle_list[block_type][index];
        if (nullptr == node && nullptr != g_info->expansion_list[block_type][index]) {
            MoveExpansionList2EmptyIdleList(block_type, index);
            node = g_info->idle_list[block_type][index];
        }
        if (nullptr == node) {
            // There is no block left, extend a new region.
            if (!ExtendBlockPool(FLAGS_rdma_memory_pool_increase_size_mb, block_type)) {
                LOG_EVERY_SECOND(ERROR) << "Fail to extend new region. "
                                        << "You can set the size of memory pool larger. "
                                        << "Refer to the help message of these flags: "
                                        << "rdma_memory_pool_initial_size_mb, "
                                        << "rdma_memory_pool_increase_size_mb, "
                                        << "rdma_memory_pool_max_regions.";
                return nullptr;
            }
            MoveExpansionList2EmptyIdleList(block_type, index);
            node = g_info->idle_list[block_type][index];
        }
    }
    CHECK(nullptr != node);

    ptr = node->start;
    if (node->len > g_block_size[block_type]) {
        node->start = (char*)node->start + g_block_size[block_type];
        node->len -= g_block_size[block_type];
    } else {
        g_info->idle_list[block_type][index] = node->next;
        butil::return_object<IdleNode>(node);
    }

    // Move more blocks from global list to tls list
    size_t prefetched_bytes = 0;
    const size_t max_tls_cache = FLAGS_rdma_memory_pool_tls_cache_num > 0
        ? static_cast<size_t>(FLAGS_rdma_memory_pool_tls_cache_num) : 0;
    if (block_type == 0 && max_tls_cache > 0) {
        node = g_info->idle_list[0][index];
        if (node != nullptr && node->len <= g_block_size[0] &&
            RegisterTlsCache(tls_cache)) {
            tls_cache->list = node;
            IdleNode* last_node = nullptr;
            size_t num = 0;
            while (node != nullptr && num <= max_tls_cache / 2 &&
                   node->len <= g_block_size[0]) {
                ++num;
                prefetched_bytes += node->len;
                last_node = node;
                node = node->next;
            }
            tls_cache->num.store(num, butil::memory_order_relaxed);
            g_info->idle_list[0][index] = node;
            last_node->next = nullptr;
        }
    }

    auto& idle_size = g_info->idle_size[block_type][index];
    const size_t removed_bytes = g_block_size[block_type] + prefetched_bytes;
    idle_size.store(idle_size.load(butil::memory_order_relaxed) - removed_bytes,
                    butil::memory_order_relaxed);
    return ptr;
}

void* AllocBlock(size_t size) {
    if (size == 0 || size > g_block_size[BLOCK_SIZE_COUNT - 1]) {
        errno = EINVAL;
        return nullptr;
    }
    for (int i = 0; i < BLOCK_SIZE_COUNT; ++i) {
        if (size <= g_block_size[i]) {
            return AllocBlockFrom(i);;
        }
    }
    return nullptr;
}

void RecycleAll() {
    // Only block_type == 0 needs recycle
    IdleNode* list = DetachTlsCache(&tls_idle_cache());
    while (list != nullptr) {
        IdleNode* node = list;
        list = node->next;
        Region* r = GetRegion(node->start);
        if (!r) {
            butil::return_object<IdleNode>(node);
            continue;
        }
        uint64_t index = ((uintptr_t)node->start - r->start) * g_buckets / r->size;
        BAIDU_SCOPED_LOCK(*g_info->lock[0][index]);
        node->next = g_info->idle_list[0][index];
        g_info->idle_list[0][index] = node;
        AddSizeLocked(g_info->idle_size[0][index], node->len);
    }
}

int DeallocBlock(void* buf) {
    if (!buf) {
        errno = EINVAL;
        return -1;
    }

    Region* r = GetRegion(buf);
    if (!r) {
        if (SrqReceivePool::Recycle(buf)) {
            return 0;
        }
        errno = ERANGE;
        return -1;
    }

    IdleNode* node = butil::get_object<IdleNode>();
    if (!node) {
        PLOG_EVERY_SECOND(ERROR) << "Memory not enough";
        // May lead to block leak, but do not return -1
        return 0;
    }

    uint32_t block_type = r->block_type;
    size_t block_size = g_block_size[block_type];
    node->start = buf;
    node->len = block_size;

    if (block_type == 0) {
        TlsIdleCache& tls_cache = tls_idle_cache();
        const size_t max_tls_cache = FLAGS_rdma_memory_pool_tls_cache_num > 0
            ? static_cast<size_t>(FLAGS_rdma_memory_pool_tls_cache_num) : 0;
        size_t tls_num = tls_cache.num.load(butil::memory_order_relaxed);
        if (tls_num < max_tls_cache && RegisterTlsCache(&tls_cache)) {
            tls_cache.num.store(tls_num + 1, butil::memory_order_relaxed);
            node->next = tls_cache.list;
            tls_cache.list = node;
            return 0;
        }

        // Recycle half the cached blocks in tls for default block size
        const size_t num = max_tls_cache / 2;
        if (num > 0 && tls_num >= num) {
            size_t len = 0;
            IdleNode* new_head = tls_cache.list;
            IdleNode* recycle_tail = nullptr;
            for (size_t i = 0; i < num; ++i) {
                recycle_tail = new_head;
                len += recycle_tail->len;
                new_head = new_head->next;
            }
            uint64_t index = ((uintptr_t)buf - r->start) * g_buckets / r->size;
            BAIDU_SCOPED_LOCK(*g_info->lock[0][index]);
            recycle_tail->next = node;
            node->next = g_info->idle_list[0][index];
            g_info->idle_list[0][index] = tls_cache.list;
            AddSizeLocked(g_info->idle_size[0][index], len + node->len);
            tls_cache.list = new_head;
            tls_cache.num.store(tls_num - num, butil::memory_order_relaxed);
            return 0;
        }
    }

    uint64_t index = ((uintptr_t)buf - r->start) * g_buckets / r->size;
    BAIDU_SCOPED_LOCK(*g_info->lock[block_type][index]);
    node->next = g_info->idle_list[block_type][index];
    g_info->idle_list[block_type][index] = node;
    AddSizeLocked(g_info->idle_size[block_type][index], node->len);
    return 0;
}

size_t GetBlockSize(int type) {
    return g_block_size[type];
}

size_t GetRdmaBlockSize() {
    if (FLAGS_rdma_recv_block_type == "default") {
        return GetBlockSize(0);
    } else if (FLAGS_rdma_recv_block_type == "large") {
        return GetBlockSize(1);
    } else if (FLAGS_rdma_recv_block_type == "huge") {
        return GetBlockSize(2);
    } else {
        LOG(ERROR) << "rdma_recv_block_type incorrect "
                   << "(valid value: default/large/huge)";
        return 0;
    }
}

int GetRdmaBlockType() {
    if (FLAGS_rdma_recv_block_type == "default") {
        return BLOCK_DEFAULT;
    } else if (FLAGS_rdma_recv_block_type == "large") {
        return BLOCK_LARGE;
    } else if (FLAGS_rdma_recv_block_type == "huge") {
        return BLOCK_HUGE;
    } else {
        LOG(ERROR) << "rdma_recv_block_type incorrect "
                   << "(valid value: default/large/huge)";
        return -1;
    }
}

void DumpMemoryPoolInfo(std::ostream& os) {
    if (!g_dump_mutex) {
        return;
    }
    // Serialize dumps only. A registration callback can already hold extend_lock.
    BAIDU_SCOPED_LOCK(*g_dump_mutex);
    os << "********************* Memory Pool Info Dump **********************\n";
    os << "Region Info:\n";
    int count = g_region_num.load(butil::memory_order_acquire);
    for (int i = 0; i < count; ++i) {
        os << "\tRegion " << i << ":\n"
           << "\t\tBase Addr: " << g_regions[i].start << "\n"
           << "\t\tSize: " << g_regions[i].size << "\n"
           << "\t\tBlock Type: " << g_regions[i].block_type << "\n"
           << "\t\tId: " << g_regions[i].keys.lkey << "\n";
    }
    os << "Idle List Info:\n";
    for (int i = 0; i < BLOCK_SIZE_COUNT; ++i) {
        os << "\tFor block size " << GetBlockSize(i) << ":\n";
        for (size_t j = 0; j < g_buckets; ++j) {
            os << "\t\tBucket " << j << ": {"
               << g_info->idle_size[i][j].load(butil::memory_order_relaxed)
               << ", " << g_info->expansion_size[i][j].load(butil::memory_order_relaxed)
               << "}\n";
        }
    }
    std::vector<size_t> tls_cached_bytes;
    {
        BAIDU_SCOPED_LOCK(g_tls_info_mutex);
        for (TlsIdleCache* cache = g_tls_info_head; cache != nullptr;
             cache = cache->next) {
            tls_cached_bytes.push_back(
                cache->num.load(butil::memory_order_relaxed) *
                g_block_size[BLOCK_DEFAULT]);
        }
    }
    os << "Thread Local Cache Info:\n";
    for (size_t i = 0; i < tls_cached_bytes.size(); ++i) {
        os << "\tThread " << i << ": " << tls_cached_bytes[i] << "\n";
    }
    os << "******************************************************************\n";
}

// Just for UT
void DestroyBlockPool() {
    IdleNode* detached_tls_nodes = nullptr;
    {
        BAIDU_SCOPED_LOCK(g_tls_info_mutex);
        TlsIdleCache* cache = g_tls_info_head;
        g_tls_info_head = nullptr;
        g_tls_info_tail = nullptr;
        while (cache != nullptr) {
            TlsIdleCache* next_cache = cache->next;
            IdleNode* node = cache->list;
            if (node != nullptr) {
                IdleNode* tail = node;
                while (tail->next != nullptr) {
                    tail = tail->next;
                }
                tail->next = detached_tls_nodes;
                detached_tls_nodes = node;
            }
            cache->list = nullptr;
            cache->num.store(0, butil::memory_order_relaxed);
            cache->prev = nullptr;
            cache->next = nullptr;
            cache->registered = false;
            cache = next_cache;
        }
    }
    while (detached_tls_nodes != nullptr) {
        IdleNode* tmp = detached_tls_nodes->next;
        butil::return_object<IdleNode>(detached_tls_nodes);
        detached_tls_nodes = tmp;
    }
    for (int i = 0; i < BLOCK_SIZE_COUNT; ++i) {
        for (size_t j = 0; j < g_buckets; ++j) {
            IdleNode* node = g_info->idle_list[i][j];
            while (node) {
                IdleNode* tmp = node->next;
                butil::return_object<IdleNode>(node);
                node = tmp;
            }
            g_info->idle_list[i][j] = nullptr;
            node = g_info->expansion_list[i][j];
            while (node) {
                IdleNode* tmp = node->next;
                butil::return_object<IdleNode>(node);
                node = tmp;
            }
            g_info->expansion_list[i][j] = nullptr;
            // Release the per-bucket mutexes allocated in InitBlockPool.
            delete g_info->lock[i][j];
            g_info->lock[i][j] = nullptr;
        }
    }
    delete g_dump_mutex;
    g_dump_mutex = nullptr;
    // Callers must ensure no blocks are in use and all MRs are deregistered.
    int count = g_region_num.load(butil::memory_order_acquire);
    for (int i = 0; i < count; ++i) {
        if (g_regions[i].start == 0) {
            break;
        }
        void* start = (void*)g_regions[i].start;
        RegionDeleter deleter = std::move(g_info->region_deleters[i]);
        g_regions[i].start = 0;
        g_regions[i].size = 0;
        g_regions[i].block_type = BLOCK_DEFAULT;
        g_regions[i].keys = {};
        g_info->region_deleters[i] = nullptr;
        if (deleter) {
            deleter(start);
        }
    }
    delete g_info;
    g_info = nullptr;
    g_region_num.store(0, butil::memory_order_relaxed);
    g_register_cb = nullptr;
}

// Just for UT
int GetBlockType(void* buf) {
    Region* r = GetRegion(buf);
    if (!r) {
        return -1;
    }
    return r->block_type;
}

// Just for UT
size_t GetGlobalLen(int block_type) {
    size_t len = 0;
    for (size_t i = 0; i < g_buckets; ++i) {
        IdleNode* node = g_info->idle_list[block_type][i];
        while (node) {
            len += node->len;
            node = node->next;
        }
    }
    return len;
}

// Just for UT
size_t GetRegionNum() {
    return g_region_num.load(butil::memory_order_acquire);
}

}  // namespace rdma
}  // namespace brpc

#endif  // if BRPC_WITH_RDMA
