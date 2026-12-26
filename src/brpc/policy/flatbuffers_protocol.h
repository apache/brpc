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

#ifndef BRPC_POLICY_FLATBUFFERS_PROTOCOL_H
#define BRPC_POLICY_FLATBUFFERS_PROTOCOL_H

#include "butil/config.h"

#if BRPC_WITH_FLATBUFFERS
#include "brpc/protocol.h"

namespace brpc {
namespace policy {

// Parse an fb_rpc frame. On success, ParseResult::message() is always a
// policy::RpcMessage (even on TCP), never policy::MostCommonMessage.
ParseResult ParseFlatBuffersMessage(butil::IOBuf* source, Socket* socket,
                                   bool read_eof, const void* arg);
void ProcessFlatBuffersRequest(InputMessageBase* msg);
void ProcessFlatBuffersResponse(InputMessageBase* msg);
bool VerifyFlatBuffersRequest(const InputMessageBase* msg);
void SerializeFlatBuffersRequest(butil::IOBuf* buf, Controller* cntl,
                                 const google::protobuf::Message* request);
void PackFlatBuffersRequest(butil::IOBuf* buf, SocketMessage** user_message,
                            uint64_t correlation_id,
                            const google::protobuf::MethodDescriptor* method,
                            Controller* cntl, const butil::IOBuf& request,
                            const Authenticator* auth);
const std::string& GetFlatBuffersMethodName(
    const google::protobuf::MethodDescriptor* method, const Controller* cntl);

}  // namespace policy
}  // namespace brpc
#endif  // BRPC_WITH_FLATBUFFERS
#endif  // BRPC_POLICY_FLATBUFFERS_PROTOCOL_H
