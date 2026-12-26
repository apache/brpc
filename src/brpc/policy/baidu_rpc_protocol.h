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


#ifndef BRPC_POLICY_BRPC_PROTOCOL_H
#define BRPC_POLICY_BRPC_PROTOCOL_H

#include <limits.h>
#include "brpc/protocol.h"

namespace brpc {
namespace policy {

// Both request and response processing represent the payload length as an int.
inline bool IsRpcBodyTooLarge(uint32_t body_size, uint32_t meta_size, uint64_t limit) {
    return body_size > limit || (body_size >= meta_size && body_size - meta_size > INT_MAX);
}

// Parse a baidu_std frame. On success, ParseResult::message() is always a
// policy::RpcMessage (even on TCP), never policy::MostCommonMessage.
ParseResult ParseRpcMessage(butil::IOBuf* source, Socket *socket, bool read_eof,
                            const void *arg);

// Actions to a (client) request in baidu_std format
void ProcessRpcRequest(InputMessageBase* msg);

// Actions to a (server) response in baidu_std format.
void ProcessRpcResponse(InputMessageBase* msg);

// Verify authentication information in baidu_std format
bool VerifyRpcRequest(const InputMessageBase* msg);

// Serialize `request' into `buf'.
void SerializeRpcRequest(butil::IOBuf* request_buf, Controller* cntl,
                         const google::protobuf::Message* request);

// Pack `request' to `method' into `buf'.
void PackRpcRequest(butil::IOBuf* buf,
                    SocketMessage**,
                    uint64_t correlation_id,
                    const google::protobuf::MethodDescriptor* method,
                    Controller* controller,
                    const butil::IOBuf& request,
                    const Authenticator* auth);

// Returns the `name' of the 'content_type'.
const char* ContentTypeToCStr(ContentType content_type);

}  // namespace policy
} // namespace brpc

#endif  // BRPC_POLICY_BRPC_PROTOCOL_H
