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

#include "brpc/flatbuffers/message.h"

#if BRPC_WITH_FLATBUFFERS
#include <cstring>
#include <cerrno>
#include <cstdlib>
#include "butil/logging.h"
#if BRPC_WITH_RDMA
#include "butil/iobuf_inl.h"
#include "brpc/rdma/block_pool.h"
#include "brpc/rdma/rdma_helper.h"
#endif  // BRPC_WITH_RDMA

namespace brpc {
namespace flatbuffers {
namespace {

void* AllocateStorage(butil::SingleIOBuf* storage, uint32_t size) {
    if (size == 0) {
        return nullptr;
    }
#if BRPC_WITH_RDMA
    if (!rdma::IsRdmaAvailable()) {
        return storage->allocate_with_aligned_tail(size, kBufferAlignment);
    }
    // SingleIOBuf normally uses the registered IOBuf pool. Its largest block
    // class (type 2) is 2 MiB, including the IOBuf block header. Larger buffers
    // and failed pool allocations fall back to separately registered storage.
    if (static_cast<size_t>(size) + sizeof(butil::IOBuf::Block) <= rdma::GetBlockSize(2)) {
        void* data = storage->allocate_with_aligned_tail(size, kBufferAlignment);
        if (data != nullptr) {
            return data;
        }
    }

    void* data = malloc(size);
    if (data == nullptr) {
        return nullptr;
    }
    // Registration failure must not prevent TCP use in an RDMA-enabled
    // process. An RDMA send of this unregistered buffer will fail with ERDMAMEM.
    // FlatBuffers bodies travel inline, so local access suffices.
    rdma::MemoryRegistration keys;
    const bool registered = rdma::RegisterMemoryForRdma(
        data, size, rdma::RdmaAccess::LOCAL_ONLY, &keys) == 0;
    auto free_storage = [registered](void* data) {
        if (registered) {
            rdma::ReleaseRegisteredMemory(data, free);
        } else {
            free(data);
        }
    };
    butil::IOBuf buffer;
    const int append_rc = registered
        ? rdma::AppendRegisteredMemory(&buffer, data, size, free_storage, keys,
                                       rdma::RdmaAccess::LOCAL_ONLY)
        : buffer.append_user_data(data, size, free_storage);
    if (append_rc != 0) {
        free_storage(data);
        return nullptr;
    }
    // Retain the user-data block, including its lkey and deleter, through
    // builder growth, Message aliases and outstanding socket writes.
    if (!storage->assign(buffer, size)) {
        return nullptr;
    }
    return data;
#else
    return storage->allocate_with_aligned_tail(size, kBufferAlignment);
#endif  // BRPC_WITH_RDMA
}

uint8_t* AlignPayload(uint8_t* data) {
    const uintptr_t address = reinterpret_cast<uintptr_t>(data);
    const size_t padding = (kBufferAlignment - address % kBufferAlignment) %
                          kBufferAlignment;
    return data + padding;
}

}  // namespace

uint8_t* SlabAllocator::allocate(size_t size) {
    RELEASE_ASSERT_VERBOSE(size > 0 && size < FLATBUFFERS_MAX_BUFFER_SIZE,
                           "Invalid FlatBuffers allocation size");
    Slot& slot = _slots[_slots[0].data ? 1 : 0];
    RELEASE_ASSERT_VERBOSE(!slot.data, "No free FlatBuffers allocator slot");
    const uint32_t allocation_size = static_cast<uint32_t>(
        size + kDefaultMetaSize + kBufferAlignment - 1);
    uint8_t* raw = static_cast<uint8_t*>(
        AllocateStorage(&slot.storage, allocation_size));
    RELEASE_ASSERT_VERBOSE(raw != nullptr,
                           "Fail to allocate FlatBuffers storage");
    slot.data = AlignPayload(raw + kDefaultMetaSize);
    return slot.data;
}

void SlabAllocator::deallocate(uint8_t* p, size_t /*size*/) {
    if (!p) {
        return;
    }
    Slot& slot = _slots[_slots[0].data == p ? 0 : 1];
    RELEASE_ASSERT_VERBOSE(slot.data == p, "Invalid FlatBuffers deallocation pointer");
    slot.storage.reset();
    slot.data = nullptr;
}

Message::Message(const butil::IOBuf::BlockRef& ref, uint32_t meta_size,
                 uint32_t msg_size)
    : _iobuf(ref), _meta_size(meta_size), _msg_size(msg_size) {}

Message& Message::operator=(Message&& other) noexcept {
    if (this != &other) {
        Clear();
        Swap(other);
    }
    return *this;
}

void Message::Swap(Message& other) noexcept {
    _iobuf.swap(other._iobuf);
    std::swap(_meta_size, other._meta_size);
    std::swap(_msg_size, other._msg_size);
}

void Message::MergeFrom(const Message& other) {
    if (&other == this) {
        return;
    }
    _iobuf = other._iobuf;
    _meta_size = other._meta_size;
    _msg_size = other._msg_size;
}

void Message::Clear() {
    _iobuf.reset();
    _meta_size = 0;
    _msg_size = 0;
}

const uint8_t* Message::data() const {
    const uint8_t* raw = static_cast<const uint8_t*>(_iobuf.get_begin());
    return raw ? raw + _meta_size : nullptr;
}

bool Message::parse_msg_from_iobuf(const butil::IOBuf& buf, size_t msg_size,
                                   size_t meta_size) {
    return parse_msg_from_iobuf(buf, msg_size, meta_size, kBufferAlignment);
}

bool Message::parse_msg_from_iobuf(const butil::IOBuf& buf, size_t msg_size,
                                   size_t meta_size, size_t alignment) {
    const size_t total = buf.size();
    // Subtraction avoids overflow, and the limits cover SingleIOBuf's uint32_t
    // sizes, including allocation overhead, before any narrowing conversion.
    if (!IsValidBufferAlignment(alignment) ||
        msg_size == 0 || total >= FLATBUFFERS_MAX_BUFFER_SIZE ||
        meta_size > total || msg_size != total - meta_size) {
        return false;
    }
    butil::SingleIOBuf storage;
    const butil::StringPiece first = buf.backing_block(0);
    if (first.size() == total &&
        reinterpret_cast<uintptr_t>(first.data() + meta_size) % alignment == 0) {
        if (!storage.assign(buf, static_cast<uint32_t>(total))) {
            return false;
        }
    } else {
        uint8_t* raw = static_cast<uint8_t*>(AllocateStorage(
            &storage, static_cast<uint32_t>(total + kBufferAlignment - 1)));
        if (!raw) {
            return false;
        }
        uint8_t* begin = AlignPayload(raw + meta_size) - meta_size;
        if (buf.copy_to(begin, total) != total) {
            return false;
        }
        const butil::IOBuf::BlockRef& ref = storage.get_cur_ref();
        butil::IOBuf::BlockRef aligned_ref = {
            ref.offset + static_cast<uint32_t>(begin - raw),
            static_cast<uint32_t>(total), ref.block};
        butil::SingleIOBuf aligned(aligned_ref);
        storage.swap(aligned);
    }
    _iobuf.swap(storage);
    _meta_size = static_cast<uint32_t>(meta_size);
    _msg_size = static_cast<uint32_t>(msg_size);
    return true;
}

bool Message::append_msg_to_iobuf(butil::IOBuf& buf) const {
    if (!data() || !_msg_size) {
        return false;
    }
    _iobuf.append_to(&buf);
    return true;
}

void* Message::reduce_meta_size_and_get_buf(uint32_t new_size) {
    if (!data() || new_size > _meta_size) {
        errno = EINVAL;
        return nullptr;
    }
    if (new_size != _meta_size) {
        const uint32_t offset = _meta_size - new_size;
        const butil::IOBuf::BlockRef& ref = _iobuf.get_cur_ref();
        butil::IOBuf::BlockRef sub_ref = {
            ref.offset + offset, ref.length - offset, ref.block};
        butil::SingleIOBuf slice(sub_ref);
        _iobuf.swap(slice);
        _meta_size = new_size;
    }
    return mutable_buf_begin();
}

void SlabAllocator::CheckInitialSize(size_t initial_size) const {
    RELEASE_ASSERT_VERBOSE(initial_size > 0 &&
                               initial_size < FLATBUFFERS_MAX_BUFFER_SIZE,
                           "Invalid FlatBuffers initial size");
}

const butil::SingleIOBuf& SlabAllocator::active_storage() const {
    RELEASE_ASSERT_VERBOSE(
        (_slots[0].data != nullptr) != (_slots[1].data != nullptr),
        "Expected exactly one active FlatBuffers allocator slot");
    return _slots[_slots[0].data ? 0 : 1].storage;
}

Message SlabAllocator::ReleasePayload(const uint8_t* msg_data, uint32_t msg_size) {
    RELEASE_ASSERT_VERBOSE(msg_data != nullptr && msg_size > 0,
                           "Finish the FlatBuffer before releasing a message");
    const butil::SingleIOBuf& storage = active_storage();
    const void* raw = storage.get_begin();
    const uintptr_t base = reinterpret_cast<uintptr_t>(raw);
    const uintptr_t data = reinterpret_cast<uintptr_t>(msg_data);
    RELEASE_ASSERT_VERBOSE(raw != nullptr && data >= base,
                           "Invalid FlatBuffers storage");
    const uintptr_t offset = data - base;
    const uint32_t length = storage.get_length();
    RELEASE_ASSERT_VERBOSE(
        offset >= kDefaultMetaSize && offset <= length &&
            msg_size <= length - offset,
        "FlatBuffers message exceeds storage");
    const uint32_t begin = static_cast<uint32_t>(offset - kDefaultMetaSize);
    const butil::IOBuf::BlockRef& ref = storage.get_cur_ref();
    const butil::IOBuf::BlockRef sub_ref = {
        ref.offset + begin, kDefaultMetaSize + msg_size, ref.block};
    Message msg(sub_ref, kDefaultMetaSize, msg_size);
    // Never expose stale scratch or allocator bytes in the reserved prefix.
    memset(msg.mutable_buf_begin(), 0, kDefaultMetaSize);
    return msg;
}

bool ParseFbFromIOBUF(Message* msg, size_t msg_size, const butil::IOBuf& buf,
                      size_t meta_size) {
    return ParseFbFromIOBUF(msg, msg_size, buf, meta_size, kBufferAlignment);
}

bool ParseFbFromIOBUF(Message* msg, size_t msg_size, const butil::IOBuf& buf,
                      size_t meta_size, size_t alignment) {
    return msg && msg->parse_msg_from_iobuf(buf, msg_size, meta_size, alignment);
}

bool SerializeFbToIOBUF(const Message* msg, butil::IOBuf& buf) {
    return msg && msg->append_msg_to_iobuf(buf);
}

}  // namespace flatbuffers
}  // namespace brpc
#endif  // BRPC_WITH_FLATBUFFERS
