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
#include <new>
#include <type_traits>
#include <utility>

#include "butil/containers/linked_list.h"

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
    struct GlobalFreeChunk : LinkNode<GlobalFreeChunk> {
        int64_t push_us;
        bool from_cold;
        size_t nfree;
        T* ptrs[0];

        void destroy() {
            this->~GlobalFreeChunk();
            free(this);
        }
    };
    typedef LinkedList<GlobalFreeChunk> ChunkList;

private:
    // Assemble privately, then publish all objects with one lock acquisition.
    // Only reclaimable types instantiate these methods. The objects stay
    // poisoned while idle, including the link embedded in each object.
    struct DormantBatch {
        T* first = nullptr;
        T* last = nullptr;

        void push(T* obj) {
            OBJECT_POOL_ASAN_UNPOISON_MEMORY_REGION(obj);
            static_cast<ObjectPoolReclaimable<T>*>(obj)->_next = first;
            OBJECT_POOL_ASAN_POISON_MEMORY_REGION(obj);
            if (!first) {
                last = obj;
            }
            first = obj;
        }

        void publish(T*& head) {
            if (last) {
                OBJECT_POOL_ASAN_UNPOISON_MEMORY_REGION(last);
                static_cast<ObjectPoolReclaimable<T>*>(last)->_next = head;
                OBJECT_POOL_ASAN_POISON_MEMORY_REGION(last);
                head = first;
            }
        }
    };

public:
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

        template <typename Pred>
        void extract_dormant(DormantBatch& batch, Pred& pred) {
            size_t kept = 0;
            for (size_t i = 0; i < _cur_free.nfree; ++i) {
                T* obj = _cur_free.ptrs[i];
                OBJECT_POOL_ASAN_UNPOISON_MEMORY_REGION(obj);
                if (pred(obj)) {
                    batch.push(obj);
                } else {
                    OBJECT_POOL_ASAN_POISON_MEMORY_REGION(obj);
                    _cur_free.ptrs[kept++] = obj;
                }
            }
            _cur_free.nfree = kept;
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
    void retire_local_objects(T* ptr, Pred& pred) {
        static_assert(noexcept(pred(ptr)), "retirement predicate must be noexcept");
        DormantBatch batch;
        if (LocalPool* lp = _local_pool()) {
            lp->extract_dormant(batch, pred);
        }
        batch.push(ptr);
        BAIDU_SCOPED_LOCK(_free_chunks_mutex);
        batch.publish(_dormant);
        BAIDU_OBJECT_POOL_FREE_ITEM_NUM_ADD1;
        publish_availability_locked();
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
        ChunkList batch;
        const size_t nitem = take_idle_chunks(batch, idle_us, max_items, false);
        if (batch.empty()) {
            return 0;
        }
        for (auto* node = batch.head(); node != batch.end(); node = node->next()) {
            GlobalFreeChunk* chunk = node->value();
            for (size_t i = 0; i < chunk->nfree; ++i) {
                T* obj = chunk->ptrs[i];
                OBJECT_POOL_ASAN_UNPOISON_MEMORY_REGION(obj);
                fn(obj);
                OBJECT_POOL_ASAN_POISON_MEMORY_REGION(obj);
            }
        }
        BAIDU_SCOPED_LOCK(_free_chunks_mutex);
        // Concurrent batches can finish out of order. Merge from the newest
        // end; the common case only visits the chunks being appended.
        auto* pos = _cold_chunks.tail();
        while (!batch.empty()) {
            auto* node = batch.tail();
            while (pos != _cold_chunks.end() &&
                   pos->value()->push_us > node->value()->push_us) {
                pos = pos->previous();
            }
            node->RemoveFromList();
            node->InsertAfter(pos);
        }
        publish_availability_locked();
        return nitem;
    }

    template <typename Fn>
    size_t reclaim_idle_objects(int64_t idle_us, size_t max_items, Fn& fn) {
        static_assert(noexcept(fn(std::declval<T*>())),
                      "idle object callback must be noexcept");
        if (idle_us < 0 || max_items == 0) {
            return 0;
        }
        ChunkList batch;
        const size_t nitem = take_idle_chunks(batch, idle_us, max_items, true);
        if (batch.empty()) {
            return 0;
        }
        DormantBatch dormant;
        ChunkList retries;
        while (!batch.empty()) {
            GlobalFreeChunk* chunk = batch.head()->value();
            chunk->RemoveFromList();
            size_t kept = 0;
            for (size_t i = 0; i < chunk->nfree; ++i) {
                T* obj = chunk->ptrs[i];
                OBJECT_POOL_ASAN_UNPOISON_MEMORY_REGION(obj);
                if (fn(obj)) {
                    dormant.push(obj);
                } else {
                    OBJECT_POOL_ASAN_POISON_MEMORY_REGION(obj);
                    chunk->ptrs[kept++] = obj;
                }
            }
            if (kept) {
                chunk->nfree = kept;
                retries.Append(chunk);
            } else {
                chunk->destroy();
            }
        }
        BAIDU_SCOPED_LOCK(_free_chunks_mutex);
        dormant.publish(_dormant);
        if (!retries.empty()) {
            const int64_t now = monotonic_time_us();
            while (!retries.empty()) {
                GlobalFreeChunk* chunk = retries.head()->value();
                chunk->RemoveFromList();
                chunk->push_us = now;
                (chunk->from_cold ? _cold_chunks : _free_chunks).Append(chunk);
            }
        }
        publish_availability_locked();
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
    ObjectPool() : _dormant(nullptr), _has_global_free(false) {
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
    void publish_availability_locked() {
        _has_global_free.store(!_free_chunks.empty() || !_cold_chunks.empty() ||
                               _dormant != nullptr, butil::memory_order_relaxed);
    }

    size_t take_idle_chunks(ChunkList& batch, int64_t idle_us, size_t max_items,
                            bool include_cold) {
        const int64_t deadline = monotonic_time_us() - idle_us;
        size_t nitem = 0;
        BAIDU_SCOPED_LOCK(_free_chunks_mutex);
        while (nitem < max_items) {
            GlobalFreeChunk* chunk = _free_chunks.empty() ? nullptr :
                                     _free_chunks.head()->value();
            if (include_cold && !_cold_chunks.empty()) {
                GlobalFreeChunk* cold = _cold_chunks.head()->value();
                if (!chunk || cold->push_us < chunk->push_us) {
                    chunk = cold;
                }
            }
            if (!chunk || chunk->push_us > deadline) {
                break;
            }
            chunk->from_cold = !_cold_chunks.empty() && chunk == _cold_chunks.head();
            chunk->RemoveFromList();
            batch.Append(chunk);
            nitem += chunk->nfree;
        }
        if (nitem) {
            publish_availability_locked();
        }
        return nitem;
    }

    bool pop_dormant_locked(FreeChunk&, std::false_type) { return false; }

    bool pop_dormant_locked(FreeChunk& c, std::true_type) {
        if (!_dormant) {
            return false;
        }
        // Take only the requested object. Do not put dormant objects in TLS
        // ahead of usable objects that another thread may return later.
        T* obj = _dormant;
        OBJECT_POOL_ASAN_UNPOISON_MEMORY_REGION(obj);
        auto* link = static_cast<ObjectPoolReclaimable<T>*>(obj);
        _dormant = link->_next;
        link->_next = nullptr;
        OBJECT_POOL_ASAN_POISON_MEMORY_REGION(obj);
        c.ptrs[0] = obj;
        c.nfree = 1;
        publish_availability_locked();
        return true;
    }

    bool pop_free_chunk(FreeChunk& c) {
        // Relaxed hint only. All three lists are protected by the mutex.
        if (!_has_global_free.load(butil::memory_order_relaxed)) {
            return false;
        }
        GlobalFreeChunk* chunk;
        {
            BAIDU_SCOPED_LOCK(_free_chunks_mutex);
            ChunkList& list = _free_chunks.empty() ? _cold_chunks : _free_chunks;
            if (list.empty()) {
                return pop_dormant_locked(c, std::is_base_of<ObjectPoolReclaimable<T>, T>());
            }
            chunk = list.tail()->value();
            chunk->RemoveFromList();
            publish_availability_locked();
        }
        c.nfree = chunk->nfree;
        memcpy(c.ptrs, chunk->ptrs, sizeof(*c.ptrs) * c.nfree);
        chunk->destroy();
        return true;
    }

    bool push_free_chunk(const FreeChunk& c) {
        if (c.nfree == 0) {
            return true;
        }
        void* mem = malloc(sizeof(GlobalFreeChunk) + sizeof(*c.ptrs) * c.nfree);
        if (!mem) {
            return false;
        }
        GlobalFreeChunk* chunk = new (mem) GlobalFreeChunk;
        chunk->nfree = c.nfree;
        memcpy(chunk->ptrs, c.ptrs, sizeof(*c.ptrs) * c.nfree);
        BAIDU_SCOPED_LOCK(_free_chunks_mutex);
        // Timestamp under the lock so the list is ordered by idle age.
        chunk->push_us = monotonic_time_us();
        _free_chunks.Append(chunk);
        publish_availability_locked();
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

    ChunkList _free_chunks;
    ChunkList _cold_chunks;
    T* _dormant;
    butil::atomic<bool> _has_global_free;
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
