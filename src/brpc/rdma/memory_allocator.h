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

#ifndef BRPC_RDMA_MEMORY_ALLOCATOR_H
#define BRPC_RDMA_MEMORY_ALLOCATOR_H

#if BRPC_WITH_RDMA

#include <cerrno>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>
#include "brpc/rdma/read_memory_backend.h"
#include "butil/iobuf.h"
#include "butil/macros.h"

namespace brpc {
namespace rdma {

// A contiguous allocation registered in bRPC's RDMA protection domain.
// The local key can be zero. REMOTE_READ also grants use of the remote key.
struct MemoryBlock {
    void* data{nullptr};
    size_t size{0};
    butil::IOBuf::MemoryRegistration keys{};
    butil::IOBuf::RdmaAccess access{butil::IOBuf::RdmaAccess::LOCAL_ONLY};
};

// Supplies one contiguous, registered block per synchronous allocation.
// Remotely readable blocks can back outgoing RDMA READ regions. On receive,
// MakeSyncReadTargetAllocator wraps each block as a single-segment target.
// Allocate and Deallocate may be called concurrently.
class RegisteredBlockProvider {
public:
    virtual ~RegisteredBlockProvider() = default;
    // Return zero with at least size exclusively writable bytes. The registration must
    // cover the entire returned block. Return a positive errno on failure.
    virtual int Allocate(size_t size, MemoryBlock* out) = 0;
    // Called with the address and actual capacity returned by Allocate after
    // the last use. The final block reference may call this directly on a CQ thread.
    virtual void Deallocate(void* data, size_t size) = 0;

    // Stable upper bound on a single allocation request in bytes, independent
    // of current availability. MakeSyncReadTargetAllocator snapshots it for
    // READ negotiation. Zero disables incoming READs and UINT64_MAX leaves
    // the limit to the RPC and wire format.
    virtual uint64_t MaxBlockSize() const { return UINT64_MAX; }
};

// A move-only Host READ destination. Keep IOBuf's sharing operations private
// so an existing message or a slice of it cannot become a DMA target.
class ReadTarget final : private butil::IOBuf {
public:
    struct Segment {
        void* data{nullptr};
        uint32_t length{0};
        uint32_t lkey{0};
    };

    ReadTarget() = default;
    DISALLOW_COPY_AND_ASSIGN(ReadTarget);
    ReadTarget(ReadTarget&& other) noexcept { butil::IOBuf::swap(other); }
    ReadTarget& operator=(ReadTarget&& other) noexcept {
        if (this != &other) {
            IOBuf::clear();
            IOBuf::swap(other);
        }
        return *this;
    }

    using IOBuf::MemoryRegistration;
    using IOBuf::RdmaAccess;
    using IOBuf::clear;
    using IOBuf::empty;
    using IOBuf::size;
    size_t segment_count() const { return backing_block_num(); }
    void swap(ReadTarget& other) noexcept {
        IOBuf::swap(other);
    }

    // Append an exclusively writable extent registered in bRPC's RDMA protection
    // domain. Returns 0 on success or a positive errno on failure (leaving
    // ownership with the caller). The last reference calls deleter(data) (or
    // ::free if deleter is empty) on the releasing thread, which may be a CQ thread.
    int Append(void* data, size_t length, MemoryRegistration keys,
               butil::UserDataDeleter deleter, RdmaAccess access);
    int Append(void* data, size_t length, MemoryRegistration keys,
               butil::UserDataDeleter deleter) {
        return Append(data, length, keys, std::move(deleter), RdmaAccess::LOCAL_ONLY);
    }

    // Returns an empty segment for an invalid index.
    Segment SegmentAt(size_t i) const;

    // Transfer the registered extents to their IOBuf owner without copying.
    // Never import the previous contents of *out into a writable target.
    void MoveTo(butil::IOBuf* out) {
        out->clear();
        out->swap(*this);
    }
};

class ReadTargetPromise;

// Result of one ReadTargetAllocator::Allocate() call.
// - Fast path (synchronous Ready / Error): stored inline with zero heap
//   allocation, zero mutexes, and zero atomic operations (_state == nullptr).
// - Slow path (asynchronous): backed by a shared state created through
//   MakeReadTargetPromise(). Move-only.
class ReadTargetFuture {
public:
    ReadTargetFuture() = default;
    ReadTargetFuture(ReadTargetFuture&& other) noexcept
        : _error(std::exchange(other._error, 0))
        , _taken(std::exchange(other._taken, true))
        , _target(std::move(other._target))
        , _state(std::move(other._state)) {}
    ReadTargetFuture& operator=(ReadTargetFuture&& other) {
        if (this != &other) {
            Cancel();
            _error = std::exchange(other._error, 0);
            _taken = std::exchange(other._taken, true);
            _target = std::move(other._target);
            _state = std::move(other._state);
        }
        return *this;
    }
    DISALLOW_COPY_AND_ASSIGN(ReadTargetFuture);

    ~ReadTargetFuture() { Cancel(); }

    static ReadTargetFuture Ready(ReadTarget target) {
        ReadTargetFuture f;
        f._taken = false;
        f._target.swap(target);
        return f;
    }
    static ReadTargetFuture Error(int error) {
        ReadTargetFuture f;
        f._taken = false;
        f._error = error > 0 ? error : EINVAL;
        return f;
    }

    // True when resolved synchronously inline (no shared state allocated).
    bool IsImmediate() const { return _state == nullptr; }

    // Take an immediate result once when IsImmediate() is true.
    // Returns 0 and populates *out, EINVAL if already consumed or empty,
    // or a positive errno on error. Leaves *out untouched on failure.
    int TakeImmediate(ReadTarget* out) {
        if (_taken) {
            return EINVAL;
        }
        _taken = true;
        if (_error != 0) {
            return _error;
        }
        if (out != nullptr) {
            out->swap(_target);
        }
        _target.clear();
        return 0;
    }

    // Attempt to consume the result once without waiting.
    // Returns true if resolved (inline or asynchronously), setting *error to 0
    // (with *out populated), EINVAL if already consumed or empty, ECANCELED if
    // cancelled, or a positive errno. Returns false if still pending.
    // Leaves *out untouched on error.
    bool TryTake(ReadTarget* out, int* error);

    // Register (or replace) a one-shot readiness callback. Runs `cb` immediately
    // inline if IsImmediate() or already completed, or on the fulfilling promise
    // thread (outside internal locks) upon completion; skipped if async-cancelled.
    void OnReady(std::function<void()> cb);

    // Consume the completed result of an asynchronous future once after
    // OnReady() fires. Do not use TakeAsync() to poll a still-pending future
    // (use TryTake() instead, which distinguishes a pending future from an
    // allocator's SetError(EAGAIN)).
    // Returns 0 with *out populated, EINVAL if already consumed or empty,
    // ECANCELED if cancelled, EAGAIN if still pending, or the allocator's
    // positive errno. Leaves *out untouched on error.
    int TakeAsync(ReadTarget* out);

    // Cancel an incomplete asynchronous future (invoking any registered
    // OnCancel hook outside locks) or release any unclaimed target.
    // Idempotent. Concurrent calls with ReadTargetPromise completion or another
    // Cancel() are safe only on a published asynchronous future (!IsImmediate())
    // or an empty default-constructed future; inline immediate results
    // (IsImmediate() with an unclaimed target) must be consumed or cancelled
    // from a single owning thread.
    void Cancel();

private:
friend class ReadTargetPromise;
friend std::pair<ReadTargetPromise, ReadTargetFuture> MakeReadTargetPromise();

    struct SharedState;
    explicit ReadTargetFuture(std::shared_ptr<SharedState> state)
        : _taken(false), _state(std::move(state)) {}

    int _error{0};
    bool _taken{true};
    ReadTarget _target;
    std::shared_ptr<SharedState> _state;
};

// Producer side of an asynchronous ReadTargetFuture. Move-only.
// Destroying an unfulfilled ReadTargetPromise fails its future with ECANCELED.
class ReadTargetPromise {
public:
    ReadTargetPromise() = default;
    ReadTargetPromise(ReadTargetPromise&& other) noexcept = default;
    ReadTargetPromise& operator=(ReadTargetPromise&& other) {
        if (this != &other) {
            FailIfPending(ECANCELED);
            _state = std::move(other._state);
        }
        return *this;
    }
    DISALLOW_COPY_AND_ASSIGN(ReadTargetPromise);

    ~ReadTargetPromise() { FailIfPending(ECANCELED); }

    bool valid() const { return _state != nullptr; }
    bool IsCancelled() const;

    // Register an optional hook invoked once (outside locks) if the consumer
    // cancels before SetValue/SetError completes. Runs immediately if already
    // cancelled.
    void OnCancel(std::function<void()> cb);

    // Fulfill with `target`. If the consumer already cancelled, releases
    // `target` outside locks and returns false.
    bool SetValue(ReadTarget target);

    // Fulfill with a positive errno (non-positive becomes EINVAL).
    bool SetError(int error);

private:
friend std::pair<ReadTargetPromise, ReadTargetFuture> MakeReadTargetPromise();
    using SharedState = ReadTargetFuture::SharedState;

    explicit ReadTargetPromise(std::shared_ptr<SharedState> state)
        : _state(std::move(state)) {}

    void FailIfPending(int error);

    std::shared_ptr<SharedState> _state;
};

// Create a linked (ReadTargetPromise, ReadTargetFuture) pair for asynchronous
// target allocation.
std::pair<ReadTargetPromise, ReadTargetFuture> MakeReadTargetPromise();

// Supplies the full destination for one incoming READ.
// Implementations must be thread-safe and non-blocking on the CQ thread:
// - Return ReadTargetFuture::Ready(std::move(target)) for synchronous allocation.
// - Return ReadTargetFuture::Error(errno_code) to reject this READ immediately.
// - Return a pending ReadTargetFuture from MakeReadTargetPromise() to fulfill
//   asynchronously when memory becomes available.
class ReadTargetAllocator {
public:
    ReadTargetAllocator() = default;
    DISALLOW_COPY_AND_ASSIGN(ReadTargetAllocator);

    virtual ~ReadTargetAllocator() = default;

    // Defaults to the largest READ region allowed by --max_body_size and the
    // wire format. Override to advertise a smaller physical allocation limit.
    virtual uint64_t MaxReadSize() const;

    // Non-blocking allocation called on the connection's CQ thread.
    // On success, the delivered ReadTarget must total exactly `bytes` of
    // writable, registered segments (added via ReadTarget::Append).
    virtual ReadTargetFuture Allocate(size_t bytes, uint64_t affinity) = 0;
};

struct ReadTargetPoolOptions {
    // Must be a non-zero multiple of 4096.
    size_t page_size{64 * 1024};
    // Zero sizes the arena for --max_body_size, rounded up to a buddy order.
    // An explicit size must contain a power-of-two number of pages.
    size_t arena_size{0};
    size_t arena_count{4};

    ReadTargetMemoryBackend memory_backend;

    // Optional paired registration hooks (set both or neither). Keys must belong
    // to bRPC's RDMA protection domain (GetRdmaPd()). Return 0 on success or a
    // positive errno on failure.
    std::function<int(void*, size_t, butil::IOBuf::MemoryRegistration*)> register_memory;
    // Called once when the pool releases a registered region. Return 0 if
    // deregistered (allowing backing storage to be freed), or a positive errno
    // to keep the backing storage and its free closure permanently pinned.
    std::function<int(void*)> deregister_memory;

    // Upper bound for growable pools. Zero keeps the initial capacity.
    // NewContiguousReadTargetAllocator always uses a fixed arena_count.
    size_t max_arena_count{0};
};

// Install the process-wide Host READ target allocator before starting an RDMA
// server or dedicated-RQ channel. The handshake caps MaxReadSize() at the RPC limit.
// Returns 0 on success, EINVAL if allocator is null, or EBUSY if already initialized.
int SetReadTargetAllocator(std::shared_ptr<ReadTargetAllocator> allocator);

// Adapt a registered block provider for SetReadTargetAllocator. The CQ calls
// Allocate directly without queueing. Requests above the advertised limit
// fail with EMSGSIZE before reaching the provider. Positive errors propagate
// unchanged. A negative return code or an invalid block rejects with EINVAL.
std::shared_ptr<ReadTargetAllocator> MakeSyncReadTargetAllocator(
        std::shared_ptr<RegisteredBlockProvider> provider);

// Pre-register a growable buddy pool that supports multi-segment stitching,
// custom ReadTargetMemoryBackend (e.g. SPDK / hugepages), and asynchronous FIFO
// queueing when temporarily full. Returns nullptr with errno set on failure.
std::shared_ptr<ReadTargetAllocator>
NewBuddyReadTargetAllocator(const ReadTargetPoolOptions& options);

// Pre-register a fixed-capacity pool that supplies one contiguous block per
// incoming READ. Its advertised limit fits both --max_body_size and one arena.
// Allocate rejects with EAGAIN when no block fits and EMSGSIZE above the
// advertised limit. Returns nullptr with errno set if pool creation fails.
std::shared_ptr<ReadTargetAllocator>
NewContiguousReadTargetAllocator(const ReadTargetPoolOptions& options);

// Synchronously register the default READ source pool's initial arenas. Call after
// RDMA initialization and before serving traffic to move this cost out of the
// first allocation. Repeated calls return the same initialization result.
// Returns 0 on success or when the pool is disabled, ENODEV before RDMA
// initialization, or the pool creation error.
int WarmUpDefaultReadSourcePool();

// Return block `index`'s bytes and remote key if it can be published for
// one-sided RDMA READ. Checks per-block RDMA keys first, respects explicit
// LOCAL_ONLY / legacy lkey-only blocks, and falls back to the ordinary RDMA
// block_pool when READ is enabled.
bool GetBackingBlockRKey(const butil::IOBuf& buf, size_t index,
                         butil::StringPiece* bytes, uint32_t* rkey);

// Specify the payload size in bytes for each contiguous READ source block.
// Zero uses ordinary IOBuf blocks and skips the default pool and any custom provider.
// For a positive size the first write allocates a block from the provider or the
// default READ source pool. A full block triggers another allocation on the next write.
// A pool miss switches this appender to ordinary IOBuf blocks.
butil::IOBufAppender MakeReadSourceAppender(
    size_t block_size, std::shared_ptr<RegisteredBlockProvider> provider);
inline butil::IOBufAppender MakeReadSourceAppender(size_t block_size) {
    return MakeReadSourceAppender(block_size, nullptr);
}

}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_WITH_RDMA
#endif  // BRPC_RDMA_MEMORY_ALLOCATOR_H
