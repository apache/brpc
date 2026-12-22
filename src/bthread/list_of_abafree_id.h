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

// Date: Mon Jun 20 11:57:23 CST 2016

#ifndef BTHREAD_LIST_OF_ABAFREE_ID_H
#define BTHREAD_LIST_OF_ABAFREE_ID_H

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <deque>
#include <vector>
#include "butil/macros.h"

namespace bthread {

// A container for storing identifiers that may be invalidated.

// [Basic Idea]
// identifiers are remembered for error notifications. While insertions are 
// easy, removals are hard to be done in O(1) time. More importantly, 
// insertions are often done in one thread, while removals come from many
// threads simultaneously. Think about the usage in brpc::Socket, most 
// bthread_id_t are inserted by one thread (the thread calling non-contended
// Write or the KeepWrite thread), but removals are from many threads 
// processing responses simultaneously.

// [The approach]
// Don't remove old identifiers eagerly, replace them when new ones are inserted.

// IdTraits MUST have {
//   // #identifiers in each block
//   static const size_t BLOCK_SIZE = 63;
//
//   // Max #entries. Often has close relationship with concurrency, 65536
//   // is "huge" for most apps.
//   static const size_t MAX_ENTRIES = 65536;
//   // Initial GC length, when the number of blocks reaches this length, 
//   // start to initiate list GC operation. It will release useless blocks
//   static const size_t INIT_GC_SIZE = 4096;
//
//   // Initial value of id. Id with the value is treated as invalid.
//   static const Id ID_INIT = ...;
//
//   // Returns true if the id is valid. The "validness" must be permanent or
//   // stable for a very long period (to make the id ABA-free).
//   static bool exists(Id id);
// }

// This container is NOT thread-safe right now, and shouldn't be
// an issue in current usages throughout brpc.
template <typename Id, typename IdTraits> 
class ListOfABAFreeId {
public:
    ListOfABAFreeId();
    ~ListOfABAFreeId();

    // Add an identifier into the list.
    int add(Id id);

    // Apply fn(id) to all identifiers.
    template <typename Fn>
    void apply(const Fn& fn);

    // Put #entries of each level into `counts'
    // Returns #levels.
    size_t get_sizes(size_t* counts, size_t n);

private:
    DISALLOW_COPY_AND_ASSIGN(ListOfABAFreeId);
    struct IdBlock {
        Id ids[IdTraits::BLOCK_SIZE];
        IdBlock* next;
    };
    void forward_index();

    struct TempIdBlock {
        IdBlock* block;
        uint32_t index;
        uint32_t nblock;
    };

    int gc();
    int add_to_temp_list(TempIdBlock* temp_list, Id id);
    void free_list(IdBlock* block);

    IdBlock* _cur_block;
    uint32_t _cur_index;
    uint32_t _nblock;
    IdBlock _head_block;
    IdBlock* _reuse_block;
    uint32_t _reuse_budget;
    uint32_t _next_gc_size;
    bool _in_gc_cooldown;
    std::chrono::steady_clock::time_point _gc_cooldown_until;
};

// [impl.]

template <typename Id, typename IdTraits> 
ListOfABAFreeId<Id, IdTraits>::ListOfABAFreeId()
        : _cur_block(&_head_block),
          _cur_index(0),
          _nblock(1),
          _reuse_block(nullptr),
          _reuse_budget(0),
          _next_gc_size(IdTraits::INIT_GC_SIZE),
          _in_gc_cooldown(false) {
    static_assert(IdTraits::MAX_ENTRIES > IdTraits::BLOCK_SIZE * 2,
                  "MAX_ENTRIES should be greater than 2 * IdTraits::BLOCK_SIZE");
    const size_t max_gc_size = IdTraits::MAX_ENTRIES - IdTraits::BLOCK_SIZE * 2;
    if (_next_gc_size > max_gc_size) {
        _next_gc_size = static_cast<uint32_t>(max_gc_size);
    }
    for (size_t i = 0; i < IdTraits::BLOCK_SIZE; ++i) {
        _head_block.ids[i] = IdTraits::ID_INIT;
    }
    _head_block.next = nullptr;
}

template <typename Id, typename IdTraits> 
ListOfABAFreeId<Id, IdTraits>::~ListOfABAFreeId() {
    _cur_block = nullptr;
    _cur_index = 0;
    _nblock = 0;
    for (IdBlock* p = _head_block.next; p != nullptr;) {
        IdBlock* saved_next = p->next;
        delete p;
        p = saved_next;
    }
    _head_block.next = nullptr;
}

template <typename Id, typename IdTraits> 
inline void ListOfABAFreeId<Id, IdTraits>::forward_index() {
    if (++_cur_index >= IdTraits::BLOCK_SIZE) {
        _cur_index = 0;
        if (_cur_block->next) {
            _cur_block = _cur_block->next;
        } else {
            _cur_block = &_head_block;
        }
    }
}

template <typename Id, typename IdTraits> 
int ListOfABAFreeId<Id, IdTraits>::add(Id id) {
    // Scan for at most 4 positions, if any of them is empty, use the position.
    Id* saved_pos[4];
    for (size_t i = 0; i < arraysize(saved_pos); ++i) {
        Id* const pos = _cur_block->ids + _cur_index;
        forward_index();
        // The position is not used.
        if (*pos == IdTraits::ID_INIT || !IdTraits::exists(*pos)) {
            *pos = id;
            return 0;
        }
        saved_pos[i] = pos;
    }
    // If the number of slots exceeds the GC threshold or MAX_ENTRIES, run GC.
    // Checking MAX_ENTRIES before GC would permanently lock out GC once
    // _nblock grows past MAX_ENTRIES / BLOCK_SIZE.
    const size_t cur_entries = static_cast<size_t>(_nblock) * IdTraits::BLOCK_SIZE;
    if (cur_entries > _next_gc_size || cur_entries > IdTraits::MAX_ENTRIES) {
        // At high density a few short-lived IDs can be surrounded by long-lived
        // ones. Revisit their block before scanning the entire list again.
        if (_reuse_budget != 0) {
            --_reuse_budget;
            for (size_t i = 0; i < IdTraits::BLOCK_SIZE; ++i) {
                Id& slot = _reuse_block->ids[i];
                if (slot == IdTraits::ID_INIT || !IdTraits::exists(slot)) {
                    slot = id;
                    _cur_block = _reuse_block;
                    _cur_index = i;
                    forward_index();
                    return 0;
                }
            }
        }
        static const int64_t kGcFullCooldownMs = 200;
        if (_in_gc_cooldown) {
            if (std::chrono::steady_clock::now() < _gc_cooldown_until) {
                return EAGAIN;
            }
            _in_gc_cooldown = false;
        }
        uint32_t before_gc_blocks = _nblock;
        int rc = gc();
        if (rc != 0) {
            if (rc == EAGAIN) {
                _in_gc_cooldown = true;
                _gc_cooldown_until = std::chrono::steady_clock::now() +
                                     std::chrono::milliseconds(kGcFullCooldownMs);
            }
            return rc;
        }
        // To avoid frequent GC operations, double _next_gc_size when GC
        // reclaims less than 3/4 of _next_gc_size, and let it decay back
        // toward INIT_GC_SIZE once GC becomes effective again.
        static_assert(IdTraits::MAX_ENTRIES > IdTraits::BLOCK_SIZE * 2,
                      "MAX_ENTRIES should be greater than 2 * IdTraits::BLOCK_SIZE");
        const size_t max_gc_size = IdTraits::MAX_ENTRIES - IdTraits::BLOCK_SIZE * 2;
        const uint32_t reclaimed_blocks =
                before_gc_blocks > _nblock ? (before_gc_blocks - _nblock) : 0;
        const size_t after_gc_entries = static_cast<size_t>(_nblock) * IdTraits::BLOCK_SIZE;
        if (static_cast<size_t>(reclaimed_blocks) * IdTraits::BLOCK_SIZE <
            (_next_gc_size - (_next_gc_size >> 2))) {
            size_t next_gc = std::max(static_cast<size_t>(_next_gc_size) << 1, after_gc_entries);
            if (next_gc > max_gc_size) {
                next_gc = max_gc_size;
            }
            _next_gc_size = static_cast<uint32_t>(next_gc);
        } else {
            const size_t init_gc_size = IdTraits::INIT_GC_SIZE < max_gc_size
                    ? IdTraits::INIT_GC_SIZE : max_gc_size;
            if (_next_gc_size > init_gc_size) {
                size_t shrunk = std::max<size_t>(
                        init_gc_size,
                        std::max<size_t>(_next_gc_size >> 1, after_gc_entries * 2));
                if (shrunk < _next_gc_size) {
                    _next_gc_size = static_cast<uint32_t>(shrunk);
                }
            }
        }

        _cur_block->ids[_cur_index] = id;
        forward_index();
        return 0;
    }
    // The list is considered to be "crowded", add a new block and scatter
    // the conflict identifiers by inserting an empty entry after each of
    // them, so that even if the identifiers are still valid when we walk
    // through the area again, we can find an empty entry.

    // The new block is inserted as if it's inserted between xxxx and yyyy,
    // where xxxx are the 4 conflict identifiers.
    //  [..xxxxyyyy] -> [..........]
    //    block A        block B
    //
    //  [..xxxx....] -> [......yyyy] -> [..........]
    //    block A        new block      block B
    IdBlock* new_block = new IdBlock;
    ++_nblock;
    for (size_t i = 0; i < _cur_index; ++i) {
        new_block->ids[i] = IdTraits::ID_INIT;
    }
    for (size_t i = _cur_index; i < IdTraits::BLOCK_SIZE; ++i) {
        new_block->ids[i] = _cur_block->ids[i];
        _cur_block->ids[i] = IdTraits::ID_INIT;
    }
    new_block->next = _cur_block->next;
    _cur_block->next = new_block;
    // Scatter the conflict identifiers.
    //  [..xxxx....] -> [......yyyy] -> [..........]
    //    block A        new block      block B
    //
    //  [..x.x.x.x.] -> [......yyyy] -> [..........]
    //    block A        new block      block B
    _cur_block->ids[_cur_index] = *saved_pos[2];
    *saved_pos[2] = *saved_pos[1];
    *saved_pos[1] = IdTraits::ID_INIT;
    forward_index();
    forward_index();
    _cur_block->ids[_cur_index] = *saved_pos[3];
    *saved_pos[3] = IdTraits::ID_INIT;
    forward_index();
    _cur_block->ids[_cur_index] = id;
    forward_index();
    return 0;
}

template <typename Id, typename IdTraits>
int ListOfABAFreeId<Id, IdTraits>::gc() {
    static_assert(IdTraits::MAX_ENTRIES > IdTraits::BLOCK_SIZE * 2,
                  "MAX_ENTRIES should be greater than 2 * IdTraits::BLOCK_SIZE");
    _reuse_block = nullptr;
    _reuse_budget = 0;
    size_t live_count = 0;
    IdBlock* expired_block = nullptr;
    uint32_t expired_index = 0;
    for (IdBlock* p = &_head_block; p != nullptr; p = p->next) {
        for (size_t i = 0; i < IdTraits::BLOCK_SIZE; ++i) {
            if (p->ids[i] != IdTraits::ID_INIT) {
                if (IdTraits::exists(p->ids[i])) {
                    ++live_count;
                } else {
                    p->ids[i] = IdTraits::ID_INIT;
                    if (expired_block == nullptr) {
                        expired_block = p;
                        expired_index = i;
                    }
                }
            }
        }
    }
    // Reserve _head_block plus the tail block in tmp_id_block so the compacted
    // list stays within MAX_ENTRIES and always leaves an empty slot at _cur_index.
    const size_t max_live = IdTraits::MAX_ENTRIES - IdTraits::BLOCK_SIZE * 2;
    if (live_count > max_live) {
        return EAGAIN;
    }
    // Only pad an empty slot after each live id when the 2x layout fits within
    // MAX_ENTRIES; otherwise compact densely so gc() never inflates past MAX_ENTRIES.
    const bool insert_empty_slot = (live_count <= max_live / 2);
    // A dense rebuild needs floor(live_count / BLOCK_SIZE) data blocks
    // plus the tail and head. If it cannot shrink this list at the threshold
    // cap, keep the existing blocks and start at a slot we just cleared.
    if (!insert_empty_slot && expired_block != nullptr &&
        static_cast<size_t>(_nblock) * IdTraits::BLOCK_SIZE > max_live &&
        live_count / IdTraits::BLOCK_SIZE + 2 >= _nblock) {
        _cur_block = expired_block;
        _cur_index = expired_index;
        // Bound the extra probes to one list's worth of slots so that a
        // later drop in concurrency can still trigger a shrinking GC.
        _reuse_block = expired_block;
        _reuse_budget = _nblock;
        return 0;
    }

    IdBlock* new_block = new IdBlock;
    // reset head block
    for (size_t i = 0; i < IdTraits::BLOCK_SIZE; ++i) {
        new_block->ids[i] = IdTraits::ID_INIT;
    }
    new_block->next = nullptr;

    TempIdBlock tmp_id_block;
    tmp_id_block.block = new_block;
    tmp_id_block.nblock = 1;
    tmp_id_block.index = 0;

    // Copy surviving entries (dead slots were already cleared to ID_INIT above)
    // without re-calling IdTraits::exists().
    int rc = 0;
    for (IdBlock* p = &_head_block; p != nullptr && rc == 0; p = p->next) {
        for (size_t i = 0; i < IdTraits::BLOCK_SIZE; ++i) {
            if (p->ids[i] != IdTraits::ID_INIT) {
                rc = add_to_temp_list(&tmp_id_block, p->ids[i]);
                if (rc != 0) {
                    break;
                }
                if (insert_empty_slot) {
                    rc = add_to_temp_list(&tmp_id_block, IdTraits::ID_INIT);
                    if (rc != 0) {
                        break;
                    }
                }
            }
        }
    }

    if (rc != 0) {
        free_list(new_block);
        return rc;
    }

    // reset head block
    for (size_t i = 0; i < IdTraits::BLOCK_SIZE; ++i) {
        _head_block.ids[i] = IdTraits::ID_INIT;
    }

    free_list(_head_block.next);
    _cur_block = tmp_id_block.block;
    _cur_index = tmp_id_block.index;
    // nblock and head_block
    _nblock = tmp_id_block.nblock + 1;
    _head_block.next = new_block;

    return 0;
}

template <typename Id, typename IdTraits>
int ListOfABAFreeId<Id, IdTraits>::add_to_temp_list(TempIdBlock* block_list, Id id) {
    block_list->block->ids[block_list->index++] = id;
    // add new list
    if (block_list->index == IdTraits::BLOCK_SIZE) {
        block_list->index = 0;
        block_list->nblock++;
        block_list->block->next = new IdBlock;
        block_list->block = block_list->block->next;
        for (size_t i = 0; i < IdTraits::BLOCK_SIZE; ++i) {
            block_list->block->ids[i] = IdTraits::ID_INIT;
        }
        block_list->block->next = nullptr;
    }
    return 0;
}

template <typename Id, typename IdTraits>
template <typename Fn>
void ListOfABAFreeId<Id, IdTraits>::apply(const Fn& fn) {
    for (IdBlock* p = &_head_block; p != nullptr; p = p->next) {
        for (size_t i = 0; i < IdTraits::BLOCK_SIZE; ++i) {
            if (p->ids[i] != IdTraits::ID_INIT && IdTraits::exists(p->ids[i])) {
                fn(p->ids[i]);
            }
        }
    }
}

template <typename Id, typename IdTraits>
void ListOfABAFreeId<Id, IdTraits>::free_list(IdBlock* p) {
    for (; p != nullptr;) {
        IdBlock* saved_next = p->next;
        delete p;
        p = saved_next;
    }
}

template <typename Id, typename IdTraits>
size_t ListOfABAFreeId<Id, IdTraits>::get_sizes(size_t* cnts, size_t n) {
    if (n == 0) {
        return 0;
    }
    // Current impl. only has one level.
    cnts[0] = _nblock * IdTraits::BLOCK_SIZE;
    return 1;
}

} // namespace bthread

#endif // BTHREAD_LIST_OF_ABAFREE_ID_H
