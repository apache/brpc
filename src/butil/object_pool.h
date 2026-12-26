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

#ifndef BUTIL_OBJECT_POOL_H
#define BUTIL_OBJECT_POOL_H

#include <cstddef>                       // size_t
#include <cstdint>
#include "butil/type_traits.h"

// ObjectPool is a derivative class of ResourcePool to allocate and
// reuse fixed-size objects without identifiers.

namespace butil {

// Specialize following classes to override default parameters for type T.
//   namespace butil {
//     template <> struct ObjectPoolBlockMaxSize<Foo> {
//       static const size_t value = 1024;
//     };
//   }

// Memory is allocated in blocks. Object slots in each block are limited by
// ObjectPoolBlockMaxSize<T>::value bytes and ObjectPoolBlockMaxItem<T>::value
// objects. Slot size includes alignment padding, such as that required by ASan.
// With a positive item limit, each block holds at least one object even if its
// slot exceeds the byte limit. Block metadata and allocator overhead are excluded.
template <typename T> struct ObjectPoolBlockMaxSize {
    static const size_t value = 64 * 1024; // bytes
};
template <typename T> struct ObjectPoolBlockMaxItem {
    static const size_t value = 256;
};

// Free objects of each thread are grouped into a chunk before they are merged
// to the global list. The object count is at most
// ObjectPoolFreeChunkMaxItem<T>::value(), capped by the number of slots in a block.
template <typename T> struct ObjectPoolFreeChunkMaxItem {
    static size_t value() { return 256; }
};

// ObjectPool calls this function on newly constructed objects. If this
// function returns false, the object is destructed immediately and
// get_object() shall return nullptr. This is useful when the constructor
// failed internally(namely ENOMEM).
template <typename T> struct ObjectPoolValidator {
    static bool validate(const T*) { return true; }
};

// Opt in to reclamation by publicly deriving T from ObjectPoolReclaimable<T>.
// Its link lets the pool retire objects without allocating, even under ENOMEM.
// Ordinary pooled types need no extra storage.
template <typename T>
class ObjectPoolReclaimable {
    template <typename> friend class ObjectPool;
    T* _next = nullptr;
};

template <typename T>
struct ObjectPoolWithASanPoison : true_type {};

}  // namespace butil

#include "butil/object_pool_inl.h"

namespace butil {

// Whether if FreeChunk of LocalPool is empty.
template <typename T> inline bool local_pool_free_empty() {
    return ObjectPool<T>::singleton()->local_free_empty();
}

// Get an object typed |T|. The object should be cleared before usage.
// NOTE: If there are no arguments, T must be default-constructible.
template <typename T, typename... Args>
inline T* get_object(Args&&... args) {
    return ObjectPool<T>::singleton()->get_object(std::forward<Args>(args)...);
}

// Return the object |ptr| back. The object is NOT destructed and will be
// returned by later get_object<T>. Similar with free/delete, validity of
// the object is not checked, user shall not return a not-yet-allocated or
// already-returned object otherwise behavior is undefined.
// Returns 0 when successful, -1 otherwise.
template <typename T> inline int return_object(T* ptr) {
    return ObjectPool<T>::singleton()->return_object(ptr);
}

// Return |ptr| like return_object(), but put it, together with the objects
// cached by the calling thread for which |pred| returns true, into the dormant
// list, which is reused only after the regular and cold global free lists are
// empty. Other cached objects stay in the thread cache. Use this when |ptr|
// could not restore resources released by reclaim_idle_objects(), so that it
// and similar cached objects do not shadow usable objects in the global pool.
// T must derive from ObjectPoolReclaimable<T>. No allocation or destruction
// is required. pred must be noexcept and must not modify the objects.
// The caller's thread-local cache is compacted in place. pred must not yield
// or suspend the calling bthread, or directly or indirectly reenter ObjectPool<T>.
template <typename T, typename Pred>
inline void retire_local_objects(T* ptr, Pred& pred) {
    ObjectPool<T>::singleton()->retire_local_objects(ptr, pred);
}

// Reclaim all allocated objects typed T if caller is the last thread called
// this function, otherwise do nothing. You rarely need to call this function
// manually because it's called automatically when each thread quits.
template <typename T> inline void clear_objects() {
    ObjectPool<T>::singleton()->clear_objects();
}

// Get description of objects typed T.
// This function is possibly slow because it iterates internal structures.
// Don't use it frequently like a "getter" function.
template <typename T> ObjectPoolInfo describe_objects() {
    return ObjectPool<T>::singleton()->describe_objects();
}

// Process objects cached globally for at least idle_us (monotonic time).
// Exclusively borrow whole chunks until at least max_items objects are selected
// or no eligible chunks remain, then invoke fn outside the pool lock. The count
// may exceed max_items by at most ObjectPool<T>::FREE_CHUNK_NITEM - 1 objects.
// Use SIZE_MAX to process all eligible global chunks in one call.
// fn must be noexcept, preserve each object's lifetime/address,
// and leave it reusable. Borrowers restore any resources released by fn.
// Processed chunks become cold and are reused only after the regular global
// free list is empty. They are not processed again until borrowed and returned
// to the global free list.
// Return the number of objects passed to fn, regardless of its effects.
// TLS caches are untouched. Finish all calls before clearing a pool in tests.
template <typename T, typename Fn>
inline size_t process_idle_objects(int64_t idle_us, size_t max_items, Fn& fn) {
    return ObjectPool<T>::singleton()->process_idle_objects(idle_us, max_items, fn);
}

// Reclaim objects cached globally (regular and cold chunks) for at least
// idle_us (monotonic time), oldest first. Whole chunks are borrowed until at
// least max_items objects are selected or no eligible chunks remain; fn runs
// outside the pool lock. fn must be noexcept and return true when the object
// no longer needs reclamation, or false to retry it later. Successful objects
// become dormant; only failures return to the original free or cold list with
// a refreshed timestamp. Dormant objects are reused after both lists are empty.
// T must derive from ObjectPoolReclaimable<T>; fn must keep each object alive
// and reusable. TLS caches are untouched. Return the number passed to fn.
template <typename T, typename Fn>
inline size_t reclaim_idle_objects(int64_t idle_us, size_t max_items, Fn& fn) {
    return ObjectPool<T>::singleton()->reclaim_idle_objects(idle_us, max_items, fn);
}

}  // namespace butil

#endif  // BUTIL_OBJECT_POOL_H
