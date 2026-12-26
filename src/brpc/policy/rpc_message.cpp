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

#include "brpc/policy/rpc_message.h"

#include <algorithm>
#include <errno.h>
#include <string.h>
#include "brpc/controller.h"
#include "brpc/socket.h"
#include "butil/config.h"
#include "butil/raw_pack.h"

namespace brpc {
namespace policy {

int DecodeRpcHeader(const uint32_t* words, size_t available, ProtocolType expected,
                    RpcHeader* out) {
    size_t magic_size = std::min(available, size_t{4});
    ProtocolType protocol;
    if ((expected == PROTOCOL_UNKNOWN || expected == PROTOCOL_BAIDU_STD) &&
        memcmp(words, "PRPC", magic_size) == 0) {
        protocol = PROTOCOL_BAIDU_STD;
#if BRPC_WITH_FLATBUFFERS
    } else if ((expected == PROTOCOL_UNKNOWN || expected == PROTOCOL_FLATBUFFERS_RPC) &&
               memcmp(words, "FRPC", magic_size) == 0) {
        protocol = PROTOCOL_FLATBUFFERS_RPC;
#endif
    } else if ((expected == PROTOCOL_UNKNOWN || expected == PROTOCOL_STREAMING_RPC) &&
               memcmp(words, "STRM", magic_size) == 0) {
        protocol = PROTOCOL_STREAMING_RPC;
    } else {
        return EPROTO;
    }
    if (available < RpcHeader::SIZE) {
        return EAGAIN;
    }
    out->protocol = protocol;
    butil::RawUnpacker(words + 1).unpack32(out->body_size).unpack32(out->meta_size);
    return 0;
}

void RpcMessage::FailReadRequest(Controller* cntl) const {
    int rc = read_allocation_error;
    cntl->SetFailed(EREADALLOC, "%s: %s (%d)", berror(EREADALLOC), berror(rc), rc);
}

void RpcMessage::FailReadResponse(Controller* cntl) const {
    int rc = read_allocation_error;
    cntl->SetFailed(EREADRESPALLOC, "%s: %s (%d)", berror(EREADRESPALLOC), berror(rc), rc);
}

bool RpcMessage::WaitForPendingRead(Socket* socket) {
    if (socket->Failed()) {
        read_handle.Reset();
        return false;
    }
    if (!read_handle.WaitAndTake(&payload, &read_allocation_error)) {
        return false;
    }
    return !socket->Failed();
}

}  // namespace policy
}  // namespace brpc
