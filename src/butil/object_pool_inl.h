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

// bthread - An M:N threading library to make applications more concurrent.

// Date: Sun Jul 13 15:04:18 CST 2014

#ifndef BUTIL_OBJECT_POOL_INL_H
#define BUTIL_OBJECT_POOL_INL_H

#include <iostream>                       // std::ostream
#include <pthread.h>                      // pthread_mutex_t
#include <algorithm>                      // std::max, std::min
#include <vector>

#include "butil/atomicops.h"              // butil::atomic
#include "butil/macros.h"                 // BAIDU_CACHELINE_ALIGNMENT
#include "butil/scoped_lock.h"            // BAIDU_SCOPED_LOCK
#include "butil/thread_local.h"           // BUTIL_THREAD_LOCAL
#include "butil/time.h"                   // monotonic_time_us
#include "butil/memory/aligned_memory.h"  // butil::AlignedMemory
#include "butil/debug/address_annotations.h"

#ifdef BUTIL_OBJECT_POOL_NEED_FREE_ITEM_NUM
#define BAIDU_OBJECT_POOL_FREE_ITEM_NUM_ADD1                    \
    (_global_nfree.fetch_add(1, butil::memory_order_relaxed))
#define BAIDU_OBJECT_POOL_FREE_ITEM_NUM_SUB1                    \
    (_global_nfree.fetch_sub(1, butil::memory_order_relaxed))
#else
#define BAIDU_OBJECT_POOL_FREE_ITEM_NUM_ADD1
#define BAIDU_OBJECT_POOL_FREE_ITEM_NUM_SUB1
#endif

namespace butil {

template <typename T, size_t NITEM>
struct ObjectPoolFreeChunk {
    size_t nfree;
    T* ptrs[NITEM];
}; 
// for gcc 3.4.5
template <typename T>
struct ObjectPoolFreeChunk<T, 0> {
    size_t nfree;
    T* ptrs[0];
};

struct ObjectPoolInfo {
    size_t local_pool_num;
    size_t block_group_num;
    size_t block_num;
    size_t item_num;
    size_t block_item_num;
    size_t free_chunk_item_num;
    size_t total_size;
#ifdef BUTIL_OBJECT_POOL_NEED_FREE_ITEM_NUM
    size_t free_item_num;
#endif
};

static const size_t OP_MAX_BLOCK_NGROUP = 65536;
static const size_t OP_GROUP_NBLOCK_NBIT = 16;
static const size_t OP_GROUP_NBLOCK = (1UL << OP_GROUP_NBLOCK_NBIT);
static const size_t OP_INITIAL_FREE_LIST_SIZE = 1024;

template <typename T>
class ObjectPoolBlockItemNum {
public:
#ifdef BUTIL_USE_ASAN
    // ASan manual poisoning requires slots to start at 8-byte boundaries.
    typedef AlignedMemory<sizeof(T), __alignof__(T) < 8 ? 8 : __alignof__(T)> BlockItem;
#else
    typedef AlignedMemory<sizeof(T), __alignof__(T)> BlockItem;
#endif

private:
    static const size_t N1 = ObjectPoolBlockMaxSize<T>::value / sizeof(BlockItem);
    static const size_t N2 = (N1 < 1 ? 1 : N1);
public:
    static const size_t value =
        N2 > ObjectPoolBlockMaxItem<T>::value ? ObjectPoolBlockMaxItem<T>::value : N2;
};

template <typename T>
class BAIDU_CACHELINE_ALIGNMENT ObjectPool {
private:
#ifdef BUTIL_USE_ASAN
    static void asan_poison_memory_region(T* ptr) {
        if (!ObjectPoolWithASanPoison<T>::value || nullptr == ptr) {
            return;
        }
        // Marks the object as addressable.
        BUTIL_ASAN_POISON_MEMORY_REGION(ptr, sizeof(T));
    }
    static void asan_unpoison_memory_region(T* ptr) {
        if (!ObjectPoolWithASanPoison<T>::value || nullptr == ptr) {
            return;
        }
        // Marks the object as unaddressable.
        BUTIL_ASAN_UNPOISON_MEMORY_REGION(ptr, sizeof(T));
    }
#define OBJECT_POOL_ASAN_POISON_MEMORY_REGION(ptr) asan_poison_memory_region(ptr)
#define OBJECT_POOL_ASAN_UNPOISON_MEMORY_REGION(ptr) asan_unpoison_memory_region(ptr)
#else
#define OBJECT_POOL_ASAN_POISON_MEMORY_REGION(ptr) ((void)(ptr))
#define OBJECT_POOL_ASAN_UNPOISON_MEMORY_REGION(ptr) ((void)(ptr))
#endif // BUTIL_USE_ASAN

public:
    static const size_t BLOCK_NITEM = ObjectPoolBlockItemNum<T>::value;
    static const size_t FREE_CHUNK_NITEM = BLOCK_NITEM;

    // Free objects are batched in a FreeChunk before they're added to
    // global list(_free_chunks).
    typedef ObjectPoolFreeChunk<T, FREE_CHUNK_NITEM> FreeChunk;
    struct GlobalFreeChunk {
        int64_t push_us;
        size_t nfree;
        T* ptrs[0];
    };
    typedef typename ObjectPoolBlockItemNum<T>::BlockItem BlockItem;

    // When a thread needs memory, it allocates a Block. To improve locality,
    // items in the Block are only used by the thread.
    // To support cache-aligned objects, align Block.items by cacheline.
    struct BAIDU_CACHELINE_ALIGNMENT Block {
        BlockItem items[BLOCK_NITEM];
        // Written by the owning LocalPool and read by describe_objects().
        // Publish the count after construction so statistics never observe a
        // partially constructed object.
        butil::atomic<size_t> nitem;

        Block() : nitem(0) {}
    };

    // An Object addresses at most OP_MAX_BLOCK_NGROUP BlockGroups,
    // each BlockGroup addresses at most OP_GROUP_NBLOCK blocks. So an
    // object addresses at most OP_MAX_BLOCK_NGROUP * OP_GROUP_NBLOCK Blocks.
    struct BlockGroup {
        butil::atomic<size_t> nblock;
        butil::atomic<Block*> blocks[OP_GROUP_NBLOCK];

        BlockGroup() : nblock(0) {
            // We fetch_add nblock in add_block() before setting the entry,
            // thus address_resource() may sees the unset entry. Initialize
            // all entries to nullptr makes such address_resource() return nullptr.
            memset(static_cast<void*>(blocks), 0, sizeof(butil::atomic<Block*>) * OP_GROUP_NBLOCK);
        }
    };

    // Each thread has an instance of this class.
    class BAIDU_CACHELINE_ALIGNMENT LocalPool {
    public:
        explicit LocalPool(ObjectPool* pool)
            : _pool(pool)
            , _cur_block(nullptr)
            , _cur_block_index(0) {
            _cur_free.nfree = 0;
        }

        ~LocalPool() {
            // Add to global _free if there're some free objects
            if (_cur_free.nfree) {
                _pool->push_free_chunk(_cur_free);
            }

            _pool->clear_from_destructor_of_local_pool();
        }

        static void delete_local_pool(void* arg) {
            delete (LocalPool*)arg;
        }

        // We need following macro to construct T with different CTOR_ARGS
        // which may include parenthesis because when T is POD, "new T()"
        // and "new T" are different: former one sets all fields to 0 which
        // we don't want.
#define BAIDU_OBJECT_POOL_GET(CTOR_ARGS)                                \
        /* Fetch local free ptr */                                      \
        if (_cur_free.nfree) {                                          \
            BAIDU_OBJECT_POOL_FREE_ITEM_NUM_SUB1;                       \
            return _cur_free.ptrs[--_cur_free.nfree];                   \
        }                                                               \
        /* Fetch a FreeChunk from global.                               \
           TODO: Popping from _free needs to copy a FreeChunk which is  \
           costly, but hardly impacts amortized performance. */         \
        if (_pool->pop_free_chunk(_cur_free)) {                         \
            BAIDU_OBJECT_POOL_FREE_ITEM_NUM_SUB1;                       \
            return _cur_free.ptrs[--_cur_free.nfree];                   \
        }                                                               \
        T* obj = nullptr;                                                  \
        /* Fetch memory from local block */                             \
        if (_cur_block) {                                                \
            const size_t nitem =                                        \
                _cur_block->nitem.load(butil::memory_order_relaxed);    \
            if (nitem < BLOCK_NITEM) {                                  \
                auto item = _cur_block->items + nitem;                  \
                obj = new (item->void_data()) T CTOR_ARGS;              \
                if (!ObjectPoolValidator<T>::validate(obj)) {           \
                    obj->~T();                                          \
                    return nullptr;                                     \
                }                                                       \
                /* It's poisoned prior to use. */                       \
                OBJECT_POOL_ASAN_POISON_MEMORY_REGION(obj);             \
                _cur_block->nitem.store(nitem + 1,                       \
                                        butil::memory_order_release);    \
                return obj;                                             \
            }                                                           \
        }                                                               \
        /* Fetch a Block from global */                                 \
        _cur_block = add_block(&_cur_block_index);                      \
        if (_cur_block != nullptr) {                                       \
            const size_t nitem =                                        \
                _cur_block->nitem.load(butil::memory_order_relaxed);    \
            auto item = _cur_block->items + nitem;                      \
            obj = new (item->void_data()) T CTOR_ARGS;                  \
            if (!ObjectPoolValidator<T>::validate(obj)) {               \
                obj->~T();                                              \
                return nullptr;                                            \
            }                                                           \
            /* It's poisoned prior to use. */                           \
            OBJECT_POOL_ASAN_POISON_MEMORY_REGION(obj);                 \
            _cur_block->nitem.store(nitem + 1,                           \
                                    butil::memory_order_release);        \
            return obj;                                                 \
        }                                                               \
        return nullptr;                                                    \
 

        inline T* get() {
            BAIDU_OBJECT_POOL_GET();
        }

        template<typename... Args>
        inline T* get(Args&&... args) {
            BAIDU_OBJECT_POOL_GET((std::forward<Args>(args)...));
        }

#undef BAIDU_OBJECT_POOL_GET

        inline int return_object(T* ptr) {
            // TODO. Refer to ASan to implement a efficient quarantine mechanism.
            OBJECT_POOL_ASAN_POISON_MEMORY_REGION(ptr);

            // Return to local free list
            if (_cur_free.nfree < ObjectPool::free_chunk_nitem()) {
                _cur_free.ptrs[_cur_free.nfree++] = ptr;
                BAIDU_OBJECT_POOL_FREE_ITEM_NUM_ADD1;
                return 0;
            }
            // Local free list is full, return it to global.
            // For copying issue, check comment in upper get()
            if (_pool->push_free_chunk(_cur_free)) {
                _cur_free.nfree = 1;
                _cur_free.ptrs[0] = ptr;
                BAIDU_OBJECT_POOL_FREE_ITEM_NUM_ADD1;
                return 0;
            }
            return -1;
        }

        // Move ptr and locally cached free objects matching pred to the
        // dormant list; the others stay cached in their original order.
        template <typename Pred>
        inline int retire_object(T* ptr, Pred& pred) {
            OBJECT_POOL_ASAN_POISON_MEMORY_REGION(ptr);
            FreeChunk kept;
            T* retired[FREE_CHUNK_NITEM + 1];
            size_t nretired = 0;
            kept.nfree = 0;
            for (size_t i = 0; i < _cur_free.nfree; ++i) {
                T* obj = _cur_free.ptrs[i];
                OBJECT_POOL_ASAN_UNPOISON_MEMORY_REGION(obj);
                const bool retire = pred(obj);
                OBJECT_POOL_ASAN_POISON_MEMORY_REGION(obj);
                if (retire) {
                    retired[nretired++] = obj;
                } else {
                    kept.ptrs[kept.nfree++] = obj;
                }
            }
            retired[nretired++] = ptr;
            if (!_pool->push_dormant_objects(retired, nretired)) {
                // Leave the local cache unchanged; fall back to a plain return.
                return return_object(ptr);
            }
            _cur_free.nfree = kept.nfree;
            memcpy(_cur_free.ptrs, kept.ptrs, sizeof(*kept.ptrs) * kept.nfree);
            BAIDU_OBJECT_POOL_FREE_ITEM_NUM_ADD1;
            return 0;
        }

        inline bool free_empty() const {
            return 0 == _cur_free.nfree;
        }

    private:
        ObjectPool* _pool;
        Block* _cur_block;
        size_t _cur_block_index;
        FreeChunk _cur_free;
    };

    inline bool local_free_empty() {
        LocalPool* lp = get_or_new_local_pool();
        if (BAIDU_LIKELY(lp != nullptr)) {
            return lp->free_empty();
        }
        return true;
    }

    template <typename... Args>
    inline T* get_object(Args&&... args) {
        LocalPool* lp = get_or_new_local_pool();
        T* ptr = nullptr;
        if (BAIDU_LIKELY(lp != nullptr)) {
            ptr = lp->get(std::forward<Args>(args)...);
            OBJECT_POOL_ASAN_UNPOISON_MEMORY_REGION(ptr);
        }
        return ptr;
    }

    inline int return_object(T* ptr) {
        LocalPool* lp = get_or_new_local_pool();
        if (BAIDU_LIKELY(lp != nullptr)) {
            return lp->return_object(ptr);
        }
        return -1;
    }

    template <typename Pred>
    inline int retire_local_objects(T* ptr, Pred& pred) {
        LocalPool* lp = get_or_new_local_pool();
        if (BAIDU_LIKELY(lp != nullptr)) {
            return lp->retire_object(ptr, pred);
        }
        return -1;
    }

    void clear_objects() {
        LocalPool* lp = _local_pool();
        if (lp) {
            _local_pool() = nullptr;
            butil::thread_atexit_cancel(LocalPool::delete_local_pool, lp);
            delete lp;
        }
    }

    inline static size_t free_chunk_nitem() {
        const size_t n = ObjectPoolFreeChunkMaxItem<T>::value();
        return (n < FREE_CHUNK_NITEM ? n : FREE_CHUNK_NITEM);
    }

    template <typename Fn>
    size_t process_idle_objects(int64_t idle_us, size_t max_items, Fn& fn) {
        static_assert(noexcept(std::declval<Fn&>()(std::declval<T*>())),
                      "idle object callback must be noexcept");
        if (idle_us < 0 || max_items == 0) {
            return 0;
        }
        std::vector<GlobalFreeChunk*> batch;
        size_t nchunk = 0;
        size_t nitem = 0;
        int64_t deadline = monotonic_time_us() - idle_us;
        {
            BAIDU_SCOPED_LOCK(_free_chunks_mutex);
            while (nchunk < _free_chunks.size() &&
                   nitem < max_items && _free_chunks[nchunk]->push_us <= deadline) {
                nitem += _free_chunks[nchunk]->nfree;
                ++nchunk;
            }
            batch.assign(_free_chunks.begin(), _free_chunks.begin() + nchunk);
            _free_chunks.erase(_free_chunks.begin(), _free_chunks.begin() + nchunk);
            publish_nchunks_locked();
        }
        for (size_t i = 0; i < nchunk; ++i) {
            for (size_t j = 0; j < batch[i]->nfree; ++j) {
                T* obj = batch[i]->ptrs[j];
                OBJECT_POOL_ASAN_UNPOISON_MEMORY_REGION(obj);
                fn(obj);
                OBJECT_POOL_ASAN_POISON_MEMORY_REGION(obj);
            }
        }
        if (nchunk != 0) {
            BAIDU_SCOPED_LOCK(_free_chunks_mutex);
            // `batch` comes from the ordered prefix of `_free_chunks`, but
            // callbacks run without the lock, so concurrent callers may finish
            // out of order. Merge to keep `_cold_chunks` ordered by push_us.
            _cold_chunks.insert(_cold_chunks.end(), batch.begin(), batch.end());
            std::inplace_merge(
                _cold_chunks.begin(), _cold_chunks.end() - batch.size(),
                _cold_chunks.end(),
                [](GlobalFreeChunk* a, GlobalFreeChunk* b) {
                    return a->push_us < b->push_us;
                });
            publish_nchunks_locked();
        }
        return nitem;
    }

    // Reclaim idle objects and retire their chunks to dormant so they are not
    // selected again until borrowed and returned to the global free list.
    // Both regular and cold chunks are eligible, oldest first. fn must be
    // noexcept and release resources held by the object while keeping the
    // object reusable (e.g. unmap a stack storage without destroying Wrapper).
    template <typename Fn>
    size_t reclaim_idle_objects(int64_t idle_us, size_t max_items, Fn& fn) {
        static_assert(noexcept(std::declval<Fn&>()(std::declval<T*>())),
                      "idle object callback must be noexcept");
        if (idle_us < 0 || max_items == 0) {
            return 0;
        }
        std::vector<GlobalFreeChunk*> batch;
        size_t nfree = 0;
        size_t ncold = 0;
        size_t nitem = 0;
        int64_t deadline = monotonic_time_us() - idle_us;
        {
            BAIDU_SCOPED_LOCK(_free_chunks_mutex);
            while (nitem < max_items) {
                const bool has_free = nfree < _free_chunks.size();
                const bool has_cold = ncold < _cold_chunks.size();
                if (!has_free && !has_cold) {
                    break;
                }
                const bool take_free =
                    has_free && (!has_cold ||
                                 _free_chunks[nfree]->push_us <=
                                     _cold_chunks[ncold]->push_us);
                GlobalFreeChunk* chunk = take_free ? _free_chunks[nfree]
                                                   : _cold_chunks[ncold];
                if (chunk->push_us > deadline) {
                    break;
                }
                nitem += chunk->nfree;
                batch.push_back(chunk);
                if (take_free) {
                    ++nfree;
                } else {
                    ++ncold;
                }
            }
            if (nfree != 0) {
                _free_chunks.erase(_free_chunks.begin(),
                                   _free_chunks.begin() + nfree);
            }
            if (ncold != 0) {
                _cold_chunks.erase(_cold_chunks.begin(),
                                   _cold_chunks.begin() + ncold);
            }
            publish_nchunks_locked();
        }
        for (size_t i = 0; i < batch.size(); ++i) {
            for (size_t j = 0; j < batch[i]->nfree; ++j) {
                T* obj = batch[i]->ptrs[j];
                OBJECT_POOL_ASAN_UNPOISON_MEMORY_REGION(obj);
                fn(obj);
                OBJECT_POOL_ASAN_POISON_MEMORY_REGION(obj);
            }
        }
        if (!batch.empty()) {
            BAIDU_SCOPED_LOCK(_free_chunks_mutex);
            _dormant_chunks.insert(_dormant_chunks.end(),
                                   batch.begin(), batch.end());
            publish_nchunks_locked();
        }
        return nitem;
    }

    // Number of all allocated objects, including being used and free.
    ObjectPoolInfo describe_objects() const {
        ObjectPoolInfo info;
        info.local_pool_num = _nlocal.load(butil::memory_order_relaxed);
        info.block_group_num = _ngroup.load(butil::memory_order_acquire);
        info.block_num = 0;
        info.item_num = 0;
        info.free_chunk_item_num = free_chunk_nitem();
        info.block_item_num = BLOCK_NITEM;
#ifdef BUTIL_OBJECT_POOL_NEED_FREE_ITEM_NUM
        info.free_item_num = _global_nfree.load(butil::memory_order_relaxed);
#endif

        for (size_t i = 0; i < info.block_group_num; ++i) {
            BlockGroup* bg = _block_groups[i].load(butil::memory_order_consume);
            if (nullptr == bg) {
                break;
            }
            size_t nblock = std::min(bg->nblock.load(butil::memory_order_relaxed),
                                     OP_GROUP_NBLOCK);
            info.block_num += nblock;
            for (size_t j = 0; j < nblock; ++j) {
                Block* b = bg->blocks[j].load(butil::memory_order_consume);
                if (nullptr != b) {
                    info.item_num += b->nitem.load(butil::memory_order_acquire);
                }
            }
        }
        info.total_size = info.block_num * info.block_item_num * sizeof(BlockItem);
        return info;
    }

    static inline ObjectPool* singleton() {
        ObjectPool* p = _singleton.load(butil::memory_order_consume);
        if (p) {
            return p;
        }
        pthread_mutex_lock(&_singleton_mutex);
        p = _singleton.load(butil::memory_order_consume);
        if (!p) {
            p = new ObjectPool();
            _singleton.store(p, butil::memory_order_release);
        }
        pthread_mutex_unlock(&_singleton_mutex);
        return p;
    }

private:
    ObjectPool() : _nchunks(0) {
        _free_chunks.reserve(OP_INITIAL_FREE_LIST_SIZE);
        pthread_mutex_init(&_free_chunks_mutex, nullptr);
#if defined(BUTIL_USE_ASAN) && \
    !defined(BAIDU_CLEAR_OBJECT_POOL_AFTER_ALL_THREADS_QUIT)
        // Objects returned to the pool stay ASan-poisoned (see return_object()).
        // LeakSanitizer skips poisoned memory when scanning for live pointers
        // (its `use_poisoned' option is off by default), so heap memory that is
        // only reachable through pointers stored inside pooled objects (e.g.
        // std::string buffers owned by cached protobuf messages) would be
        // falsely reported as leaked at process exit. Un-poison all pooled
        // objects right before LSan runs. LSan registers its leak check via
        // atexit() very early during sanitizer init, so this handler (registered
        // lazily on the first singleton creation) runs before it because atexit
        // handlers execute in LIFO order.
        // Not needed when BAIDU_CLEAR_OBJECT_POOL_AFTER_ALL_THREADS_QUIT is
        // defined: clear_from_destructor_of_local_pool() then destructs and
        // frees all pooled objects after the last thread quits.
        if (ObjectPoolWithASanPoison<T>::value) {
            atexit(unpoison_all_objects_before_leak_check);
        }
#endif
    }

    ~ObjectPool() {
        pthread_mutex_destroy(&_free_chunks_mutex);
    }

#if defined(BUTIL_USE_ASAN) && \
    !defined(BAIDU_CLEAR_OBJECT_POOL_AFTER_ALL_THREADS_QUIT)
    // Un-poison every constructed object still held by the pool so that
    // LeakSanitizer can follow the pointers inside them. Only un-poisons, does
    // not destruct: the pool intentionally keeps objects alive for reuse, and
    // they remain reachable from the singleton, so they are not real leaks.
    static void unpoison_all_objects_before_leak_check() {
        if (nullptr == _singleton.load(butil::memory_order_consume)) {
            return;
        }
        const size_t ngroup = _ngroup.load(butil::memory_order_acquire);
        for (size_t i = 0; i < ngroup; ++i) {
            BlockGroup* bg = _block_groups[i].load(butil::memory_order_consume);
            if (nullptr == bg) {
                break;
            }
            const size_t nblock = std::min(
                bg->nblock.load(butil::memory_order_relaxed), OP_GROUP_NBLOCK);
            for (size_t j = 0; j < nblock; ++j) {
                Block* b = bg->blocks[j].load(butil::memory_order_consume);
                if (nullptr == b) {
                    continue;
                }
                const size_t nitem = b->nitem.load(butil::memory_order_acquire);
                for (size_t k = 0; k < nitem; ++k) {
                    asan_unpoison_memory_region((T*)&b->items[k]);
                }
            }
        }
    }
#endif

    // Create a Block and append it to right-most BlockGroup.
    static Block* add_block(size_t* index) {
        auto const new_block = new Block;
        size_t ngroup;
        do {
            ngroup = _ngroup.load(butil::memory_order_acquire);
            if (ngroup >= 1) {
                BlockGroup* const g =
                    _block_groups[ngroup - 1].load(butil::memory_order_consume);
                const size_t block_index =
                    g->nblock.fetch_add(1, butil::memory_order_relaxed);
                if (block_index < OP_GROUP_NBLOCK) {
                    g->blocks[block_index].store(
                        new_block, butil::memory_order_release);
                    *index = (ngroup - 1) * OP_GROUP_NBLOCK + block_index;
                    return new_block;
                }
                g->nblock.fetch_sub(1, butil::memory_order_relaxed);
            }
        } while (add_block_group(ngroup));

        // Fail to add_block_group.
        delete new_block;
        return nullptr;
    }

    // Create a BlockGroup and append it to _block_groups.
    // Shall be called infrequently because a BlockGroup is pretty big.
    static bool add_block_group(size_t old_ngroup) {
        BlockGroup* bg = nullptr;
        BAIDU_SCOPED_LOCK(_block_group_mutex);
        const size_t ngroup = _ngroup.load(butil::memory_order_acquire);
        if (ngroup != old_ngroup) {
            // Other thread got lock and added group before this thread.
            return true;
        }
        if (ngroup < OP_MAX_BLOCK_NGROUP) {
            bg = new BlockGroup;
            // Release fence is paired with consume fence in add_block()
            // to avoid un-constructed bg to be seen by other threads.
            _block_groups[ngroup].store(bg, butil::memory_order_release);
            _ngroup.store(ngroup + 1, butil::memory_order_release);
        }
        return bg != nullptr;
    }

    inline LocalPool* get_or_new_local_pool() {
        LocalPool* lp = _local_pool();
        if (BAIDU_LIKELY(lp != nullptr)) {
            return lp;
        }
        lp = new LocalPool(this);
        BAIDU_SCOPED_LOCK(_change_thread_mutex); //avoid race with clear()
        _local_pool() = lp;
        butil::thread_atexit(LocalPool::delete_local_pool, lp);
        _nlocal.fetch_add(1, butil::memory_order_relaxed);
        return lp;
    }

    void clear_from_destructor_of_local_pool() {
        // Remove tls
        _local_pool() = nullptr;

        // Do nothing if there're active threads.
        if (_nlocal.fetch_sub(1, butil::memory_order_relaxed) != 1) {
            return;
        }

        // Can't delete global even if all threads(called ObjectPool
        // functions) quit because the memory may still be referenced by 
        // other threads. But we need to validate that all memory can
        // be deallocated correctly in tests, so wrap the function with 
        // a macro which is only defined in unittests.
#ifdef BAIDU_CLEAR_OBJECT_POOL_AFTER_ALL_THREADS_QUIT
        BAIDU_SCOPED_LOCK(_change_thread_mutex);  // including acquire fence.
        // Do nothing if there're active threads.
        if (_nlocal.load(butil::memory_order_relaxed) != 0) {
            return;
        }
        // All threads exited and we're holding _change_thread_mutex to avoid
        // racing with new threads calling get_object().

        // Clear global free list.
        FreeChunk dummy;
        while (pop_free_chunk(dummy));

        // Delete all memory
        const size_t ngroup = _ngroup.exchange(0, butil::memory_order_relaxed);
        for (size_t i = 0; i < ngroup; ++i) {
            BlockGroup* bg = _block_groups[i].load(butil::memory_order_relaxed);
            if (nullptr == bg) {
                break;
            }
            size_t nblock = std::min(bg->nblock.load(butil::memory_order_relaxed),
                                     OP_GROUP_NBLOCK);
            for (size_t j = 0; j < nblock; ++j) {
                Block* b = bg->blocks[j].load(butil::memory_order_relaxed);
                if (nullptr == b) {
                    continue;
                }
                const size_t nitem = b->nitem.load(butil::memory_order_acquire);
                for (size_t k = 0; k < nitem; ++k) {
                    T* obj = (T*)&b->items[k];
                    // Unpoison to avoid affecting other allocator.
                    OBJECT_POOL_ASAN_UNPOISON_MEMORY_REGION(obj);
                    obj->~T();
                }
                delete b;
            }
            delete bg;
        }

        memset(_block_groups, 0, sizeof(BlockGroup*) * OP_MAX_BLOCK_NGROUP);
#endif
    }

private:
    void publish_nchunks_locked() {
        _nchunks.store(_free_chunks.size() + _cold_chunks.size() +
                       _dormant_chunks.size(),
                       butil::memory_order_relaxed);
    }

    bool pop_free_chunk(FreeChunk& c) {
        // This relaxed load is only a hint that avoids contending on the
        // mutex when all shared free lists are empty. The lists remain
        // protected by `_free_chunks_mutex` below.
        if (_nchunks.load(butil::memory_order_relaxed) == 0) {
            return false;
        }
        pthread_mutex_lock(&_free_chunks_mutex);
        std::vector<GlobalFreeChunk*>* list = &_free_chunks;
        if (list->empty()) {
            list = &_cold_chunks;
        }
        if (list->empty()) {
            list = &_dormant_chunks;
        }
        if (list->empty()) {
            pthread_mutex_unlock(&_free_chunks_mutex);
            return false;
        }
        GlobalFreeChunk* p = list->back();
        list->pop_back();
        publish_nchunks_locked();
        pthread_mutex_unlock(&_free_chunks_mutex);
        c.nfree = p->nfree;
        memcpy(c.ptrs, p->ptrs, sizeof(*p->ptrs) * p->nfree);
        free(p);
        return true;
    }

    bool push_free_chunk(const FreeChunk& c) {
        if (c.nfree == 0) {
            return true;
        }
        GlobalFreeChunk* p = (GlobalFreeChunk*)malloc(
            offsetof(GlobalFreeChunk, ptrs) + sizeof(*c.ptrs) * c.nfree);
        if (!p) {
            return false;
        }
        p->nfree = c.nfree;
        memcpy(p->ptrs, c.ptrs, sizeof(*c.ptrs) * c.nfree);
        pthread_mutex_lock(&_free_chunks_mutex);
        // Timestamp under the lock so the list is ordered by idle age.
        p->push_us = monotonic_time_us();
        _free_chunks.push_back(p);
        publish_nchunks_locked();
        pthread_mutex_unlock(&_free_chunks_mutex);
        return true;
    }

    // Global chunks are copied into a FreeChunk by pop_free_chunk(), so each
    // must hold at most FREE_CHUNK_NITEM objects. Accepts up to one local
    // cache plus one object. Pushes all or nothing.
    bool push_dormant_objects(T* const* ptrs, size_t n) {
        const size_t nchunk = (n + FREE_CHUNK_NITEM - 1) / FREE_CHUNK_NITEM;
        GlobalFreeChunk* chunks[2];
        if (n == 0 || nchunk > 2) {
            return false;
        }
        for (size_t i = 0; i < nchunk; ++i) {
            const size_t m = std::min(n - i * FREE_CHUNK_NITEM, FREE_CHUNK_NITEM);
            chunks[i] = (GlobalFreeChunk*)malloc(
                offsetof(GlobalFreeChunk, ptrs) + sizeof(*ptrs) * m);
            if (!chunks[i]) {
                for (size_t j = 0; j < i; ++j) {
                    free(chunks[j]);
                }
                return false;
            }
            chunks[i]->nfree = m;
            memcpy(chunks[i]->ptrs, ptrs + i * FREE_CHUNK_NITEM,
                   sizeof(*ptrs) * m);
        }
        pthread_mutex_lock(&_free_chunks_mutex);
        const int64_t now = monotonic_time_us();
        for (size_t i = 0; i < nchunk; ++i) {
            chunks[i]->push_us = now;
            _dormant_chunks.push_back(chunks[i]);
        }
        publish_nchunks_locked();
        pthread_mutex_unlock(&_free_chunks_mutex);
        return true;
    }
    
    static butil::static_atomic<ObjectPool*> _singleton;
    static pthread_mutex_t _singleton_mutex;
    static BUTIL_THREAD_LOCAL(LocalPool*, _local_pool, nullptr);
    static butil::static_atomic<long> _nlocal;
    static butil::static_atomic<size_t> _ngroup;
    static pthread_mutex_t _block_group_mutex;
    static pthread_mutex_t _change_thread_mutex;
    static butil::static_atomic<BlockGroup*> _block_groups[OP_MAX_BLOCK_NGROUP];

    std::vector<GlobalFreeChunk*> _free_chunks;
    // Processed idle chunks, reused only when `_free_chunks` is empty.
    std::vector<GlobalFreeChunk*> _cold_chunks;
    // Chunks whose resources were reclaimed; reused only after regular and
    // cold chunks are empty.
    std::vector<GlobalFreeChunk*> _dormant_chunks;
    butil::atomic<size_t> _nchunks;
    pthread_mutex_t _free_chunks_mutex;

#ifdef BUTIL_OBJECT_POOL_NEED_FREE_ITEM_NUM
    static butil::static_atomic<size_t> _global_nfree;
#endif
};

// Declare template static variables:

template <typename T>
const size_t ObjectPool<T>::FREE_CHUNK_NITEM;

template <typename T>
butil::static_atomic<ObjectPool<T>*> ObjectPool<T>::_singleton = BUTIL_STATIC_ATOMIC_INIT(nullptr);

template <typename T>
pthread_mutex_t ObjectPool<T>::_singleton_mutex = PTHREAD_MUTEX_INITIALIZER;

template <typename T>
static_atomic<long> ObjectPool<T>::_nlocal = BUTIL_STATIC_ATOMIC_INIT(0);

template <typename T>
butil::static_atomic<size_t> ObjectPool<T>::_ngroup = BUTIL_STATIC_ATOMIC_INIT(0);

template <typename T>
pthread_mutex_t ObjectPool<T>::_block_group_mutex = PTHREAD_MUTEX_INITIALIZER;

template <typename T>
pthread_mutex_t ObjectPool<T>::_change_thread_mutex = PTHREAD_MUTEX_INITIALIZER;

template <typename T>
butil::static_atomic<typename ObjectPool<T>::BlockGroup*>
ObjectPool<T>::_block_groups[OP_MAX_BLOCK_NGROUP] = {};

#ifdef BUTIL_OBJECT_POOL_NEED_FREE_ITEM_NUM
template <typename T>
butil::static_atomic<size_t> ObjectPool<T>::_global_nfree = BUTIL_STATIC_ATOMIC_INIT(0);
#endif

inline std::ostream& operator<<(std::ostream& os,
                                ObjectPoolInfo const& info) {
    return os << "local_pool_num: " << info.local_pool_num
              << "\nblock_group_num: " << info.block_group_num
              << "\nblock_num: " << info.block_num
              << "\nitem_num: " << info.item_num
              << "\nblock_item_num: " << info.block_item_num
              << "\nfree_chunk_item_num: " << info.free_chunk_item_num
              << "\ntotal_size: " << info.total_size
#ifdef BUTIL_OBJECT_POOL_NEED_FREE_ITEM_NUM
              << "\nfree_num: " << info.free_item_num
#endif
        ;
}
}  // namespace butil

#endif  // BUTIL_OBJECT_POOL_INL_H
