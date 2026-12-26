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

#ifndef BRPC_POLICY_RPC_MESSAGE_H
#define BRPC_POLICY_RPC_MESSAGE_H

#include "brpc/input_message_base.h"
#include "brpc/options.pb.h"
#include "brpc/read_handle.h"
#include "butil/iobuf.h"
#include "butil/macros.h"
#include "butil/object_pool.h"

namespace brpc {
class Controller;

namespace policy {

// The fixed 12-byte header shared by baidu_std, fb_rpc and streaming RPC.
struct RpcHeader {
    static constexpr size_t SIZE{12};
    ProtocolType protocol{PROTOCOL_UNKNOWN};
    uint32_t body_size{0};
    uint32_t meta_size{0};
};

// Decode network-order header words without consuming input. PROTOCOL_UNKNOWN
// accepts baidu_std ("PRPC"), fb_rpc ("FRPC", when built with FlatBuffers) or
// streaming RPC ("STRM"). Returns 0 on a complete header, EAGAIN on a matching
// partial header (including empty input), or EPROTO on an unrecognized magic.
int DecodeRpcHeader(const uint32_t* words, size_t available, ProtocolType expected,
                    RpcHeader* out);

// Parsed baidu_std or fb_rpc message. A one-sided READ may supply the
// trailing bytes asynchronously.
struct BAIDU_CACHELINE_ALIGNMENT RpcMessage final : public InputMessageBase {
    butil::IOBuf meta;
    butil::IOBuf payload;
    // Bulk length advertised by a READ frame. Zero for ordinary messages.
    uint32_t read_bulk_size{0};
    // A refused READ carries only inline bytes and the allocator's errno.
    int read_allocation_error{0};
    ReadReceiveHandle read_handle;

    // Fail with EREADALLOC before service dispatch (retryable by RpcRetryPolicy).
    void FailReadRequest(Controller* cntl) const;
    // Fail with EREADRESPALLOC after the service already ran (not retried by
    // RpcRetryPolicy, and ignored by CircuitBreaker).
    void FailReadResponse(Controller* cntl) const;

    // Wait once for any deferred READ and consume `read_handle' (idempotent).
    // Returns true when payload is ready or target allocation was refused
    // (`read_allocation_error != 0'); returns false only on socket/transport failure.
    bool WaitForRead(Socket* socket) {
        return !read_handle.valid() || WaitForPendingRead(socket);
    }

    static RpcMessage* Get() { return butil::get_object<RpcMessage>(); }

private:
    bool WaitForPendingRead(Socket* socket);

    void DestroyImpl() override {
        meta.clear();
        payload.clear();
        read_bulk_size = 0;
        read_allocation_error = 0;
        read_handle.Reset();
        butil::return_object(this);
    }
};

}  // namespace policy
}  // namespace brpc

#endif  // BRPC_POLICY_RPC_MESSAGE_H
