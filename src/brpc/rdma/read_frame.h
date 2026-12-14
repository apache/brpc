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

#ifndef BRPC_RDMA_READ_FRAME_H
#define BRPC_RDMA_READ_FRAME_H

#if BRPC_WITH_RDMA

#include <stddef.h>
#include <stdint.h>
#include <vector>
#include "brpc/policy/rpc_message.h"
#include "brpc/read_handle.h"
#include "butil/iobuf.h"

namespace brpc {
namespace rdma {

constexpr uint32_t RDMA_READ_FRAME_VERSION = 1;
constexpr uint32_t RDMA_READ_MAX_SEGMENTS = 1024;

struct RemoteReadSegment {
    uint64_t address{0};
    uint32_t length{0};
    uint32_t rkey{0};
};

struct ReadFrame {
    uint64_t transfer_id{0};
    size_t header_size{0};  // Bytes before the RPC header, zero for ordinary SEND.
    size_t inline_size{0};  // Inner frame bytes carried on SEND (RPC header + inline prefix).
    uint32_t bulk_size{0};
    policy::RpcHeader rpc_header;  // Filled on receipt for admission and dispatch.
    std::vector<RemoteReadSegment> segments;
};

// bulk_size is the complete trailing bulk length eligible for READ in this write.
// The bytes before the bulk suffix are opaque to the sender's READ selection.
// The complete bulk suffix must fit the size limits. Adjacent registered ranges
// with the same rkey count as one segment. At most max_segments are allowed,
// further limited to 1 + ceil(bulk_size / segment_cost) for nonzero segment_cost.
// Returns true for READ. On false, the entire frame is sent inline with its original header.
// The caller assigns a nonzero transfer_id before encoding a selected READ.
bool SelectReadSuffix(const butil::IOBuf& buf, size_t bulk_size,
                      uint32_t min_size, uint32_t max_size,
                      uint32_t segment_cost, uint32_t max_segments,
                      ReadFrame* out);

// Append the READ header and descriptors. Returns zero or an errno value.
int AppendReadFrameHeader(const ReadFrame& frame, butil::IOBuf* out);

// At a message boundary, peek at a native RPC header or a READ header and
// descriptors. Returns 0, EAGAIN on partial input, or an errno value on
// malformed input.
int ParseReadFrameHeader(const butil::IOBuf& wire, uint32_t max_segments,
                         uint64_t max_body_size, ReadFrame* out);

// Adjacent ordinary SEND bytes share a part. Each READ has a separate part
// containing its inline RPC prefix and either a live ReadReceiveHandle or an
// already-known allocation refusal errno.
struct ReadInputPart {
    bool IsRead() const {
        return handle.valid() || allocation_error != 0;
    }

    butil::IOBuf data;
    ReadReceiveHandle handle;
    uint32_t bulk_size{0};
    int allocation_error{0};
    policy::RpcHeader rpc_header;
};

// Output of one CQ progress pass, in wire order.
struct ReadInputBatch {
    std::vector<ReadInputPart> parts;
    // Newly arrived inline bytes plus admitted READ bulk bytes for AddInputBytes().
    size_t new_bytes{0};
    // True when decoding paused at a READ frame before emitting its ReadInputPart,
    // requiring preceding SEND data to end on a complete message boundary.
    bool requires_message_boundary_at_end{false};
};

}  // namespace rdma
}  // namespace brpc

#endif  // BRPC_WITH_RDMA
#endif  // BRPC_RDMA_READ_FRAME_H
