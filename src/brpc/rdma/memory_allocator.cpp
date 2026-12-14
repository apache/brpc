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

#include "brpc/rdma/memory_allocator.h"

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <utility>
#include "brpc/rdma/rdma_helper.h"
#include "brpc/rdma/read_allocator.h"
#include "butil/atomicops.h"
#include "butil/iobuf_inl.h"
#include "butil/logging.h"
#include "butil/synchronization/lock.h"

namespace brpc {
namespace rdma {

int ReadTarget::Append(void* data, size_t length, MemoryRegistration keys,
                       butil::UserDataDeleter deleter, RdmaAccess access) {
    if (data == nullptr || !butil::iobuf::is_valid_user_block_size(length) ||
        length - 1 > UINTPTR_MAX - reinterpret_cast<uintptr_t>(data)) {
        return EINVAL;
    }
    int rc = append_user_data_with_rdma_keys(data, length, std::move(deleter), keys, access);
    if (rc != 0) {
        return errno != 0 ? errno : ENOMEM;
    }
    // Returning target pages or a pool block after an idle SEND needs a prompt completion.
    _back_ref().block->flags |= butil::IOBUF_BLOCK_FLAGS_RDMA_RESERVED;
    return 0;
}

ReadTarget::Segment ReadTarget::SegmentAt(size_t i) const {
    if (i >= segment_count()) {
        return {};
    }

    // Append creates one complete user block with explicit keys per extent.
    const BlockRef& ref = _ref_at(i);
    DCHECK(ref.block->is_user_data());
    DCHECK_EQ(0u, ref.offset);
    DCHECK_EQ(ref.block->cap, ref.length);
    return {ref.block->data, ref.length, ref.block->user_ext()->lkey};
}

struct ReadTargetFuture::SharedState {
    butil::Mutex mutex;
    butil::atomic<bool> ready{false};
    butil::atomic<bool> cancelled{false};
    bool taken{false};
    int error{0};
    ReadTarget target;
    std::function<void()> on_ready;
    std::function<void()> on_cancel;
};

std::pair<ReadTargetPromise, ReadTargetFuture> MakeReadTargetPromise() {
    std::shared_ptr<ReadTargetFuture::SharedState> state =
        std::make_shared<ReadTargetFuture::SharedState>();
    return std::make_pair(ReadTargetPromise(state), ReadTargetFuture(state));
}

bool ReadTargetFuture::TryTake(ReadTarget* out, int* error) {
    if (_state == nullptr) {
        int rc = TakeImmediate(out);
        if (error != nullptr) {
            *error = rc;
        }
        return true;
    }
    if (!_state->ready.load(butil::memory_order_acquire) &&
        !_state->cancelled.load(butil::memory_order_acquire)) {
        return false;
    }
    int err = 0;
    ReadTarget taken;
    {
        std::lock_guard<butil::Mutex> lock(_state->mutex);
        if (_state->taken) {
            if (error != nullptr) {
                *error = EINVAL;
            }
            return true;
        }
        if (_state->cancelled.load(butil::memory_order_relaxed)) {
            if (error != nullptr) {
                *error = ECANCELED;
            }
            return true;
        }
        if (!_state->ready.load(butil::memory_order_relaxed)) {
            return false;
        }
        _state->taken = true;
        err = _state->error;
        if (err == 0) {
            taken.swap(_state->target);
        }
    }
    if (err == 0 && out != nullptr) {
        out->swap(taken);
    }
    if (error != nullptr) {
        *error = err;
    }
    return true;
}

void ReadTargetFuture::OnReady(std::function<void()> cb) {
    if (cb == nullptr) {
        return;
    }
    if (_state == nullptr) {
        cb();
        return;
    }
    bool run_now = false;
    {
        std::lock_guard<butil::Mutex> lock(_state->mutex);
        if (_state->cancelled.load(butil::memory_order_relaxed)) {
            return;
        }
        if (_state->ready.load(butil::memory_order_relaxed)) {
            run_now = true;
        } else {
            // Swap so any overwritten callback is destroyed after unlocking.
            _state->on_ready.swap(cb);
        }
    }
    if (run_now) {
        cb();
    }
}

int ReadTargetFuture::TakeAsync(ReadTarget* out) {
    if (_state == nullptr) {
        return TakeImmediate(out);
    }
    int err = 0;
    ReadTarget taken;
    {
        std::lock_guard<butil::Mutex> lock(_state->mutex);
        if (_state->taken) {
            return EINVAL;
        }
        if (_state->cancelled.load(butil::memory_order_relaxed)) {
            return ECANCELED;
        }
        if (!_state->ready.load(butil::memory_order_relaxed)) {
            return EAGAIN;
        }
        _state->taken = true;
        err = _state->error;
        if (err == 0) {
            taken.swap(_state->target);
        }
    }
    if (err == 0 && out != nullptr) {
        out->swap(taken);
    }
    return err;
}

void ReadTargetFuture::Cancel() {
    if (_state == nullptr) {
        if (!_taken) {
            _taken = true;
            ReadTarget discard;
            discard.swap(_target);
        }
        return;
    }
    ReadTarget discard;
    // Swapped out under mutex and destroyed after unlocking so user captures
    // (which may re-enter Cancel/Promise or acquire other locks) never run
    // their destructors under _state->mutex.
    std::function<void()> discard_ready;
    std::function<void()> cancel_cb;
    {
        std::lock_guard<butil::Mutex> lock(_state->mutex);
        if (_state->cancelled.exchange(true, butil::memory_order_release)) {
            return;
        }
        discard.swap(_state->target);
        discard_ready.swap(_state->on_ready);
        // SetValue/SetError already cleared on_cancel when ready became true.
        if (!_state->ready.load(butil::memory_order_relaxed)) {
            cancel_cb.swap(_state->on_cancel);
        }
    }
    discard.clear();
    if (cancel_cb != nullptr) {
        cancel_cb();
    }
}

bool ReadTargetPromise::IsCancelled() const {
    return _state != nullptr && _state->cancelled.load(butil::memory_order_acquire);
}

void ReadTargetPromise::OnCancel(std::function<void()> cb) {
    if (_state == nullptr || cb == nullptr) {
        return;
    }
    bool run_now = false;
    {
        std::lock_guard<butil::Mutex> lock(_state->mutex);
        if (_state->ready.load(butil::memory_order_relaxed)) {
            return;
        }
        if (_state->cancelled.load(butil::memory_order_relaxed)) {
            run_now = true;
        } else {
            // Swap so any overwritten callback is destroyed after unlocking.
            _state->on_cancel.swap(cb);
        }
    }
    if (run_now) {
        cb();
    }
}

bool ReadTargetPromise::SetValue(ReadTarget target) {
    if (_state == nullptr) {
        return false;
    }
    std::shared_ptr<SharedState> state = std::move(_state);
    std::function<void()> ready_cb;
    // Once ready becomes true, on_cancel will never run; swap it out to release
    // its captured objects immediately, and destroy it after unlocking mutex.
    std::function<void()> discard_cancel;
    bool delivered = false;
    {
        std::lock_guard<butil::Mutex> lock(state->mutex);
        if (!state->ready.load(butil::memory_order_relaxed) &&
            !state->cancelled.load(butil::memory_order_relaxed)) {
            state->error = 0;
            state->target.swap(target);
            state->ready.store(true, butil::memory_order_release);
            ready_cb.swap(state->on_ready);
            discard_cancel.swap(state->on_cancel);
            delivered = true;
        }
    }
    // If cancelled, `target` was not swapped in and is released here outside mutex.
    if (delivered && ready_cb != nullptr) {
        ready_cb();
    }
    return delivered;
}

bool ReadTargetPromise::SetError(int error) {
    if (_state == nullptr) {
        return false;
    }
    if (error <= 0) {
        error = EINVAL;
    }
    std::shared_ptr<SharedState> state = std::move(_state);
    std::function<void()> ready_cb;
    // Swapped out under mutex and destroyed after unlocking (see SetValue).
    std::function<void()> discard_cancel;
    bool delivered = false;
    {
        std::lock_guard<butil::Mutex> lock(state->mutex);
        if (!state->ready.load(butil::memory_order_relaxed) &&
            !state->cancelled.load(butil::memory_order_relaxed)) {
            state->error = error;
            state->ready.store(true, butil::memory_order_release);
            ready_cb.swap(state->on_ready);
            discard_cancel.swap(state->on_cancel);
            delivered = true;
        }
    }
    if (delivered && ready_cb != nullptr) {
        ready_cb();
    }
    return delivered;
}

void ReadTargetPromise::FailIfPending(int error) {
    if (_state == nullptr) {
        return;
    }
    if (_state->ready.load(butil::memory_order_acquire) ||
        _state->cancelled.load(butil::memory_order_acquire)) {
        _state.reset();
        return;
    }
    SetError(error);
}

static void* AllocateSourceBlock(const std::shared_ptr<RegisteredBlockProvider>& provider,
                                 size_t size, butil::IOBuf* block) {
    if (!IsRdmaAvailable()) {
        return nullptr;
    }
    std::shared_ptr<RegisteredBlockProvider> pool =
        provider != nullptr ? provider : GetDefaultReadSourceBlockProvider();
    MemoryBlock mem;
    if (pool == nullptr || pool->Allocate(size, &mem) != 0) {
        return nullptr;
    }
    if (mem.data != nullptr && mem.size >= size &&
        mem.size - 1 <= UINTPTR_MAX - reinterpret_cast<uintptr_t>(mem.data)) {
        // Reuse ReadTarget::Append to wrap the source block with explicit RDMA keys
        // and IOBUF_BLOCK_FLAGS_RDMA_RESERVED so an idle QP signals SEND completion promptly.
        ReadTarget registered_block;
        if (registered_block.Append(mem.data, size, mem.keys,
                                    [pool, capacity = mem.size](void* data) {
                                        pool->Deallocate(data, capacity);
                                    }, mem.access) == 0) {
            registered_block.MoveTo(block);
            return mem.data;
        }
    }
    pool->Deallocate(mem.data, mem.size);
    return nullptr;
}

butil::IOBufAppender MakeReadSourceAppender(
        size_t block_size, std::shared_ptr<RegisteredBlockProvider> provider) {
    uint32_t limit = MaxReadBulkSize(UINT64_MAX);
    if (block_size == 0 || limit == 0) {
        return butil::IOBufAppender();
    }
    return butil::IOBufAppender({
        std::min<size_t>(block_size, limit),
        [provider = std::move(provider)](size_t size, butil::IOBuf* block) {
            return AllocateSourceBlock(provider, size, block);
        }
    });
}

}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_WITH_RDMA
