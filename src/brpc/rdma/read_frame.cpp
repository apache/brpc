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

#include "brpc/rdma/read_frame.h"

#include <algorithm>
#include <errno.h>

#include "brpc/policy/baidu_rpc_protocol.h"
#include "brpc/rdma/block_pool.h"
#include "brpc/rdma/memory_allocator.h"
#include "brpc/rdma/rdma_helper.h"
#include "butil/iobuf.h"
#include "butil/iobuf_inl.h"
#include "butil/raw_pack.h"

namespace brpc {
namespace rdma {
namespace {

// Wire layout on the SEND byte stream (integers in network byte order)
//   SEND: [PRPC, FRPC or STRM header][meta][message][bulk]
//   READ: [base][transfer_id:u64][bulk_size:u32][nseg:u32]
//         [nseg descriptors][PRPC or FRPC header][meta][message]
//
// The 12-byte READ base is ["RD"][version:u8][type=1:u8][inline_size:u64].
// inline_size counts the inner frame bytes following the descriptors.
// Each 16-byte descriptor is [remote_address:u64][length:u32][rkey:u32].
// The READ header is 28 + 16 * nseg bytes. The receiver reads the complete
// trailing bulk region from the listed ranges in message order.
constexpr uint32_t READ = 0x52440001 | (RDMA_READ_FRAME_VERSION << 8);
constexpr size_t BASE_SIZE = 12;
constexpr size_t READ_FIELDS_SIZE = 16;
constexpr size_t SEGMENT_SIZE = 16;

int ParseNativeHeader(const uint32_t* words, size_t available,
                      uint64_t max_body_size, policy::RpcHeader* header) {
    int rc = policy::DecodeRpcHeader(words, available, PROTOCOL_UNKNOWN, header);
    if (rc != 0) {
        return rc;
    }
    if (header->meta_size > header->body_size) {
        return EPROTO;
    }
    if (header->protocol == PROTOCOL_STREAMING_RPC) {
        // Stream payloads are passed through as IOBuf without conversion to int.
        return header->body_size > max_body_size ? EMSGSIZE : 0;
    }
    if (policy::IsRpcBodyTooLarge(header->body_size, header->meta_size, max_body_size) ||
        (header->protocol == PROTOCOL_FLATBUFFERS_RPC && header->body_size > INT32_MAX)) {
        return EMSGSIZE;
    }
    return 0;
}

}  // namespace

bool GetBackingBlockRKey(const butil::IOBuf& buf, size_t index,
                         butil::StringPiece* bytes, uint32_t* rkey) {
    if (bytes == nullptr || rkey == nullptr) {
        return false;
    }
    const butil::IOBuf::BlockRef* ref = butil::IOBufPrivateAccessor::block_ref(buf, index);
    if (ref == nullptr || ref->length == 0) {
        return false;
    }
    const butil::IOBuf::Block& block = *ref->block;
    const char* data = block.data + ref->offset;
    if ((block.flags & butil::IOBUF_BLOCK_FLAGS_USER_DATA) != 0) {
        const uint16_t kind = BlockMetaKind(block);
        if (kind == RDMA_REMOTE_READ) {
            *bytes = butil::StringPiece(data, ref->length);
            *rkey = BlockKeys(block).rkey;
            return true;
        }
        if (kind == RDMA_LOCAL_ONLY || block.u.data_meta != 0) {
            // Caller explicitly wrapped this range with RdmaAccess::LOCAL_ONLY or a
            // legacy SEND-only lkey; never upgrade it via the underlying RDMA block pool.
            return false;
        }
    }
    if (GetPoolRKey(data, ref->length, rkey)) {
        *bytes = butil::StringPiece(data, ref->length);
        return true;
    }
    return false;
}

bool SelectReadSuffix(const butil::IOBuf& buf, size_t bulk_size,
                      uint32_t min_size, uint32_t max_size, uint32_t segment_cost,
                      uint32_t max_segments, ReadFrame* out) {
    *out = ReadFrame();
    out->inline_size = buf.size();
    if (bulk_size == 0 || bulk_size < min_size || bulk_size > max_size ||
        bulk_size > INT32_MAX || bulk_size >= buf.size() || max_segments == 0) {
        return false;
    }
    // Allow 1 + ceil(bulk_size / segment_cost) segments so a slice can
    // begin and end partway through two different registered pages.
    size_t segment_limit = max_segments;
    if (segment_cost != 0) {
        segment_limit = std::min<size_t>(max_segments, 2 + (bulk_size - 1) / segment_cost);
    }

    // The packer supplies the exact suffix length. Only inspect blocks
    // covering that suffix, including any partial block at its start.
    uint32_t remaining = static_cast<uint32_t>(bulk_size);
    size_t i = buf.backing_block_num();
    std::vector<RemoteReadSegment> segments;
    while (remaining != 0) {
        butil::StringPiece bytes;
        uint32_t rkey;
        if (i == 0 || !GetBackingBlockRKey(buf, --i, &bytes, &rkey)) {
            return false;
        }
        uint32_t n = std::min<size_t>(remaining, bytes.size());
        uint64_t address = reinterpret_cast<uintptr_t>(bytes.data() + (bytes.size() - n));
        if (!segments.empty() && segments.back().rkey == rkey &&
            segments.back().address >= address && segments.back().address - address == n) {
            segments.back().address = address;
            segments.back().length += n;
        } else {
            // Earlier ranges can extend a segment but cannot reduce the count.
            if (segments.size() == segment_limit) {
                return false;
            }
            segments.push_back({address, n, rkey});
        }
        remaining -= n;
    }
    std::reverse(segments.begin(), segments.end());
    out->header_size = BASE_SIZE + READ_FIELDS_SIZE + SEGMENT_SIZE * segments.size();
    out->inline_size -= bulk_size;
    out->bulk_size = static_cast<uint32_t>(bulk_size);
    out->segments.swap(segments);
    return true;
}

int AppendReadFrameHeader(const ReadFrame& frame, butil::IOBuf* out) {
    if (frame.bulk_size == 0 || frame.transfer_id == 0 || frame.segments.empty() ||
        frame.segments.size() > UINT32_MAX) {
        return EINVAL;
    }
    uint32_t base[3];
    butil::RawPacker(base).pack32(READ).pack64(frame.inline_size);

    butil::IOBuf header;
    uint32_t fields[4];
    butil::RawPacker(fields).pack64(frame.transfer_id).pack32(frame.bulk_size)
            .pack32(frame.segments.size());
    if (header.append(base, sizeof(base)) != 0 ||
        header.append(fields, sizeof(fields)) != 0) {
        return ENOMEM;
    }
    for (const RemoteReadSegment& segment : frame.segments) {
        uint32_t descriptor[4];
        butil::RawPacker(descriptor).pack64(segment.address)
                                    .pack32(segment.length)
                                    .pack32(segment.rkey);
        if (header.append(descriptor, sizeof(descriptor)) != 0) {
            return ENOMEM;
        }
    }
    out->append(header.movable());
    return 0;
}

int ParseReadFrameHeader(const butil::IOBuf& wire, uint32_t max_segments,
                         uint64_t max_body_size, ReadFrame* out) {
    butil::IOBufBytesIterator input(wire);
    uint32_t base[policy::RpcHeader::SIZE / sizeof(uint32_t)];
    size_t n = input.copy_and_forward(base, sizeof(base));
    if (n < sizeof(uint32_t)) {
        return EAGAIN;
    }
    uint32_t kind;
    butil::RawUnpacker unpack(base);
    unpack.unpack32(kind);
    ReadFrame frame;
    if (kind != READ) {
        int rc = ParseNativeHeader(base, n, max_body_size, &frame.rpc_header);
        if (rc != 0) {
            return rc;
        }
        uint64_t size = policy::RpcHeader::SIZE + uint64_t{frame.rpc_header.body_size};
        if (size > SIZE_MAX) {
            return EMSGSIZE;
        }
        frame.inline_size = size;
        *out = std::move(frame);
        return 0;
    }
    if (n < BASE_SIZE) {
        return EAGAIN;
    }
    uint64_t inline_size;
    unpack.unpack64(inline_size);
    if (inline_size < policy::RpcHeader::SIZE) {
        return EPROTO;
    }
    uint64_t inline_body_size = inline_size - policy::RpcHeader::SIZE;
    if (inline_size > SIZE_MAX || inline_body_size > max_body_size) {
        return EMSGSIZE;
    }
    frame.inline_size = inline_size;

    uint32_t fields[4];
    if (input.copy_and_forward(fields, sizeof(fields)) != sizeof(fields)) {
        return EAGAIN;
    }
    uint32_t count;
    butil::RawUnpacker(fields).unpack64(frame.transfer_id).unpack32(frame.bulk_size)
            .unpack32(count);
    if (frame.transfer_id == 0 || count == 0 || count > max_segments ||
        count > frame.bulk_size) {
        return EPROTO;
    }
    if (frame.bulk_size > max_body_size - inline_body_size ||
        frame.bulk_size > INT_MAX) {
        return EMSGSIZE;
    }
    uint64_t descriptors_size = static_cast<uint64_t>(count) * SEGMENT_SIZE;
    if (descriptors_size + policy::RpcHeader::SIZE > input.bytes_left()) {
        return EAGAIN;
    }

    frame.header_size = BASE_SIZE + READ_FIELDS_SIZE + descriptors_size;
    frame.segments.reserve(count);
    uint32_t remaining = frame.bulk_size;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t descriptor[4];
        input.copy_and_forward(descriptor, sizeof(descriptor));
        RemoteReadSegment segment;
        butil::RawUnpacker(descriptor).unpack64(segment.address).unpack32(segment.length)
                .unpack32(segment.rkey);
        if (segment.length == 0 || segment.length > remaining ||
            segment.length - 1 > UINT64_MAX - segment.address) {
            return EPROTO;
        }
        remaining -= segment.length;
        frame.segments.push_back(segment);
    }
    uint32_t words[policy::RpcHeader::SIZE / sizeof(uint32_t)];
    input.copy_and_forward(words, sizeof(words));
    policy::RpcHeader& header = frame.rpc_header;
    int rc = ParseNativeHeader(words, sizeof(words), max_body_size, &header);
    if (rc != 0) {
        return rc;
    }
    // STRM may share the SEND stream, but only RPCs can carry a READ suffix.
    if (header.protocol != PROTOCOL_BAIDU_STD && header.protocol != PROTOCOL_FLATBUFFERS_RPC) {
        return EPROTO;
    }
    // The inline prefix and the READ bulk suffix must cover exactly one inner RPC.
    if (remaining != 0 || header.meta_size > inline_body_size ||
        inline_body_size + frame.bulk_size != header.body_size) {
        return EPROTO;
    }
    *out = std::move(frame);
    return 0;
}

}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_WITH_RDMA
