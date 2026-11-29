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

#include "brpc/policy/baidu_rpc_meta.pb.h"      // RpcRequestMeta
#include "brpc/policy/most_common_message.h"
#include "brpc/protocol.h"

namespace brpc {
namespace policy {

// Parse binary format of baidu_std
ParseResult ParseRpcMessage(butil::IOBuf* source, Socket *socket, bool read_eof,
                            const void *arg);

// Actions to a (client) request in baidu_std format
void ProcessRpcRequest(InputMessageBase* msg);

// Actions to a (server) response in baidu_std format.
void ProcessRpcResponse(InputMessageBase* msg);

// Split the payload region of a baidu_std frame into
//   [protobuf body][host attachment][device attachment]
// Returns false (and sets `*err_text') when the announced sizes do not fit in
// `payload_size', including when `payload_size' is negative (the frame length
// narrowed from size_t to int overflowed). Exposed for unit tests only.
bool SplitPayloadSizesForTest(const RpcMeta& meta, int payload_size,
                              int* body_size, size_t* host_attachment_size,
                              size_t* device_attachment_size,
                              const char** err_text);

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

#if BRPC_WITH_GDR
#include "butil/gpu/gpu_buf.h"                 // butil::GpuBuf

// Parse binary format of baidu_std from the device bytes of one input stream.
// `source' is the stream's GpuBuf (never an IOBuf): on a GDR connection the
// received bytes live in device memory, so the owner of that buffer -- the
// InputMessengerProcessor draining the stream -- passes it in directly instead
// of going through the generic IOBuf-based protocol table.
ParseResult ParseRpcMessageGpu(butil::GpuBuf* source, Socket *socket, bool read_eof,
                            const void *arg);

// Returns true on success. Returns false (nothing cut out of msg->payload)
// when the GPU -> host copy fails; the caller should fail the request.
bool FillReqBufGpu(butil::IOBuf* req_buf, MostCommonMessage* msg, int body_without_attachment_size);

// Returns true on success; on failure cntl is SetFailed and the caller must
// stop processing this response.
bool FillResBufGpu(butil::IOBuf* res_buf, MostCommonMessage* msg, const RpcMeta& meta,
                   butil::IOBuf** res_buf_ptr, Controller* cntl);

// Moves ALL remaining bytes of `msg' (after the protobuf body was consumed)
// into `device_attachment'. Note this does NOT split the host attachment out:
// the GDR receive buffers are GPU pool blocks, so the `host_size' host-
// attachment bytes and the `device_size' device-attachment bytes are still in
// device memory and are moved as one region (host part first). No D2H happens
// here and no IOBuf is produced; a receiver that needs the host part on CPU
// copies the first `host_size' bytes back itself (GpuBuf::copy_from_gpu).
// Returns 0 on success, -1 on a frame boundary mismatch.
int MoveAttachmentsToDeviceGpu(MostCommonMessage* msg, size_t host_size,
                               size_t device_size,
                               butil::GpuBuf* device_attachment);

// Shared tail of the GDR branches in ProcessRpcRequest/ProcessRpcResponse:
// moves all remaining bytes of `msg' into `device_attachment' and, when
// `checksum_with_attachment' is set, D2H-copies them into `checksum_part' so
// the caller can feed the checksum with the sender's byte range. `err_code'
// (EREQUEST/ERESPONSE) and `what' ("request"/"response") shape the SetFailed
// message. Returns 0 on success, -1 on failure (cntl is SetFailed).
int MoveAndChecksumAttachmentsGpu(MostCommonMessage* msg,
                                  size_t host_size, size_t device_size,
                                  bool checksum_with_attachment,
                                  butil::GpuBuf* device_attachment,
                                  butil::IOBuf* checksum_part,
                                  Controller* cntl, int err_code,
                                  const char* what);

// D2H-copies the whole `src' GpuBuf and appends the bytes to the host IOBuf
// `out'. Used by the checksum paths only (checksum_with_attachment covers the
// device attachment too, so its bytes must be readable on host). Returns true
// on success, false on allocation or copy failure.
bool CopyGpuBufToIOBuf(const butil::GpuBuf* src, butil::IOBuf* out);

#endif
}  // namespace policy
} // namespace brpc

#endif  // BRPC_POLICY_BRPC_PROTOCOL_H
