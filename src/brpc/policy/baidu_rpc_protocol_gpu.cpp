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

#if BRPC_WITH_GDR

#include <google/protobuf/descriptor.h>         // MethodDescriptor
#include <google/protobuf/message.h>            // Message
#include <google/protobuf/io/zero_copy_stream_impl_lite.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/text_format.h>

#include "butil/gpu/gpu_block_pool.h"
#include "butil/iobuf.h"                         // butil::IOBuf
#include "butil/logging.h"                       // LOG()
#include "butil/memory/scope_guard.h"
#include "butil/raw_pack.h"                      // RawPacker RawUnpacker
#include "butil/strings/string_util.h"

#include "json2pb/json_to_pb.h"
#include "json2pb/pb_to_json.h"
#include "brpc/controller.h"                    // Controller
#include "brpc/socket.h"                        // Socket
#include "brpc/server.h"                        // Server
#include "brpc/span.h"
#include "brpc/compress.h"                      // ParseFromCompressedData
#include "brpc/checksum.h"
#include "brpc/stream_impl.h"
#include "brpc/rpc_dump.h"                      // SampledRequest
#include "brpc/rpc_pb_message_factory.h"
#include "brpc/policy/baidu_rpc_meta.pb.h"      // RpcRequestMeta
#include "brpc/policy/baidu_rpc_protocol.h"
#include "brpc/policy/most_common_message.h"
#include "brpc/policy/streaming_rpc_protocol.h"
#include "brpc/details/usercode_backup_pool.h"
#include "brpc/details/controller_private_accessor.h"
#include "brpc/details/server_private_accessor.h"

namespace brpc {
namespace policy {

// Notes:
// 1. 12-byte header [PRPC][body_size][meta_size]
// 2. body_size and meta_size are in network byte order
// 3. Use service->full_name() + method_name to specify the method to call
// 4. `attachment_size' is set iff request/response has attachment
// 5. Not supported: chunk_info

// Pack header into `buf'

const int header_size = 12;
// if we recv data into gpu, the header/meta/body will be copied to cpu and processed.
// in to to limit the count of d2h, we will prefetch some bytes from gpu to cpu.
// if header_size + meta_size + body_size(without attachment) is less than the
// prefetch size, then one d2h is enough for one rpc.
// The prefetch size is derived from the CPU block pool's block size so that the
// allocation never exceeds the allocator's single-block limit and stays effective
// if the block size changes.

static const int kDefaultPrefetchD2HSize = 512;

static int GetPrefetchD2HSize(butil::gdr::BlockPoolAllocator* host_allocator) {
    const int64_t block_size = host_allocator->get_block_size();
    return block_size > 0 ? static_cast<int>(block_size)
                          : kDefaultPrefetchD2HSize;
}

ParseResult ParseRpcMessageGpu(butil::GpuBuf* source, Socket* socket,
                            bool /*read_eof*/, const void*) {

    char header_buf[12];
    size_t n = 0;
    uint32_t body_size;
    uint32_t meta_size;
    ParseError pe = PARSE_OK;

    if (source == nullptr || source->empty()) {
        // The caller only dispatches here with pending device bytes.
        LOG(ERROR) << "ParseRpcMessageGpu: GDR receive buffer is empty";
        return MakeParseError(PARSE_ERROR_ABSOLUTELY_WRONG);
    }
    butil::GpuBuf& gbuf = *source;

    void* prefetch_d2h_data = nullptr;
    butil::gdr::BlockPoolAllocator* host_allocator = butil::gdr::BlockPoolAllocators::GetInstance()->get_cpu_allocator();
    const int prefetch_d2h_size = GetPrefetchD2HSize(host_allocator);
    prefetch_d2h_data = host_allocator->AllocateRaw(prefetch_d2h_size);
    if (prefetch_d2h_data == nullptr) {
        // Pool exhausted or single-block limit hit. This is a resource
        // failure on an already-arrived frame, NOT an incomplete frame:
        // PARSE_ERROR_NOT_ENOUGH_DATA would exit the parsing loop and only
        // re-enter on the next receive completion, so the frame could stay
        // stuck in the receive buffer until the RPC times out even after
        // memory becomes available (nothing in DeallocateRaw wakes the
        // parser). Treat it as a terminal error and close the connection
        // instead; the client will reconnect and retry.
        LOG(ERROR) << "alloc host data for prefetch d2h failed, size="
                   << prefetch_d2h_size;
        return MakeParseError(PARSE_ERROR_ABSOLUTELY_WRONG);
    }

    // n is the bytes we real prefetch, n maybe less than prefetch_d2h_size;
    n = gbuf.copy_from_gpu(prefetch_d2h_data, prefetch_d2h_size);
    size_t copy_size = n > 12 ? 12 : n;
    memcpy(header_buf, prefetch_d2h_data, copy_size);

    do {
        // NOTE: unlike the CPU ParseRpcMessage, malformed GPU frames must NOT
        // return PARSE_ERROR_TRY_OTHERS: InputMessengerProcessor would then
        // dispatch the same GPU-resident IOBuf to non-GDR parsers whose
        // copy_to cannot dereference device memory and would crash. A GDR
        // connection only speaks baidu_std, so treat this as terminal.
        if (n >= 4) {
            void* dummy = header_buf;
            if (*(const uint32_t*)dummy != *(const uint32_t*)"PRPC") {
                pe = PARSE_ERROR_ABSOLUTELY_WRONG;
                break;
            }
        } else {
            if (memcmp(header_buf, "PRPC", n) != 0) {
                pe = PARSE_ERROR_ABSOLUTELY_WRONG;
                break;
            }
        }
        if (n < sizeof(header_buf)) {
            pe = PARSE_ERROR_NOT_ENOUGH_DATA;
            break;
        }
        butil::RawUnpacker(header_buf + 4).unpack32(body_size).unpack32(meta_size);
        if (body_size > FLAGS_max_body_size) {
            // We need this log to report the body_size to give users some clues
            // which is not printed in InputMessenger.
            LOG(ERROR) << "body_size=" << body_size << " from "
                       << socket->remote_side() << " is too large";
            pe = PARSE_ERROR_TOO_BIG_DATA;
            break;
        } else if (gbuf.size() < sizeof(header_buf) + body_size) {
            pe = PARSE_ERROR_NOT_ENOUGH_DATA;
            break;
        }
        if (meta_size > body_size) {
            LOG(ERROR) << "meta_size=" << meta_size << " is bigger than body_size="
                       << body_size;
            // Pop the message
            gbuf.pop_front(sizeof(header_buf) + body_size);
            pe = PARSE_ERROR_ABSOLUTELY_WRONG;
            break;
        }
    } while (0);

    if (pe != PARSE_OK) {
        host_allocator->DeallocateRaw(prefetch_d2h_data);
        return MakeParseError(pe);
    }

    gbuf.pop_front(sizeof(header_buf));
    MostCommonMessage* msg = MostCommonMessage::Get();

    if (header_size + meta_size <= n) {
        auto deleter = [host_allocator, prefetch_d2h_data](void* data) { host_allocator->DeallocateRaw(prefetch_d2h_data); };
        // `n` is the number of bytes actually prefetched from GPU. It is stored
        // in the meta's `data_meta' so that FillReqBufGpu/FillResBufGpu can
        // decide whether the prefetched host buffer also covers the body (and
        // thus avoid a second D2H copy). This block is host memory (prefetched),
        // NOT GPU memory, so we deliberately use append_user_data_with_meta
        // (not append_user_gpu_data_with_meta) to keep is_gpu_memory() returning false.
        if (msg->meta.append_user_data_with_meta(
                (char*)prefetch_d2h_data + header_size, meta_size, deleter, n) != 0) {
            // append failed (internal malloc): the prefetch buffer is NOT
            // owned by anyone; release it back to the pool instead of leaking.
            // The 12-byte header has already been popped from `gbuf', so
            // the stream can no longer be re-parsed from the frame header.
            // Returning NOT_ENOUGH_DATA would make the caller wait for more
            // input and re-parse starting at the meta bytes, permanently
            // desynchronizing the stream; fail absolutely instead so the
            // connection is closed. Return `msg' to its pool as well.
            LOG(ERROR) << "Fail to append prefetched meta to IOBuf";
            host_allocator->DeallocateRaw(prefetch_d2h_data);
            msg->Destroy();
            return MakeParseError(PARSE_ERROR_ABSOLUTELY_WRONG);
        }
        gbuf.pop_front(meta_size);
    } else {
        host_allocator->DeallocateRaw(prefetch_d2h_data);
        // meta not covered by the prefetch: one more D2H copy into a host
        // buffer. Pool block when it fits, heap otherwise (pool blocks are
        // small and fixed-size). The buffer is released with the meta IOBuf.
        const int64_t meta_block_size = host_allocator->get_block_size();
        bool meta_from_pool = meta_block_size > 0
                && meta_size <= (size_t)meta_block_size;
        void* meta_host = meta_from_pool
                ? host_allocator->AllocateRaw(meta_size) : malloc(meta_size);
        if (meta_host == nullptr
                || gbuf.copy_from_gpu(meta_host, meta_size) != meta_size) {
            if (meta_host != nullptr) {
                if (meta_from_pool) {
                    host_allocator->DeallocateRaw(meta_host);
                } else {
                    free(meta_host);
                }
            }
            // Host buffer unavailable or the GPU copy failed: meta is NOT cut
            // out of `gbuf'. The 12-byte header has already been popped, so
            // the frame boundary is lost and re-parsing would start at the
            // meta bytes; fail absolutely (close the connection) like the
            // small meta branch above, and return `msg' to its pool instead
            // of leaking it.
            LOG(ERROR) << "Fail to copy meta_size=" << meta_size << " from gpu";
            msg->Destroy();
            return MakeParseError(PARSE_ERROR_ABSOLUTELY_WRONG);
        }
        auto meta_deleter = [host_allocator, meta_host, meta_from_pool](void* data) {
            if (meta_from_pool) {
                host_allocator->DeallocateRaw(meta_host);
            } else {
                free(meta_host);
            }
        };
        if (msg->meta.append_user_data_with_meta(
                meta_host, meta_size, meta_deleter, 0) != 0) {
            if (meta_from_pool) {
                host_allocator->DeallocateRaw(meta_host);
            } else {
                free(meta_host);
            }
            msg->Destroy();
            return MakeParseError(PARSE_ERROR_ABSOLUTELY_WRONG);
        }
        gbuf.pop_front(meta_size);
    }
    // The payload region (protobuf body + attachments) stays in device
    // memory: cut it out of the endpoint's GpuBuf into msg->device_payload
    // (zero copy, block references moved). FillReqBufGpu/FillResBufGpu D2H
    // only the pure protobuf body at Process time, when the
    // attachment_size/device_attachment_size split is known; the device
    // attachment bytes are handed to the Controller unchanged.
    gbuf.cutn(&msg->device_payload, body_size - meta_size);
    return MakeMessage(msg);
}


// D2H helper: copies the first `n' bytes of `buf' (GpuBuf) into a host
// buffer. Small sizes use the CPU allocator pool (registered memory, fixed
// small blocks); larger sizes fall back to malloc since the pool blocks
// cannot satisfy them. Returns null on failure. `from_pool' reports which
// allocator the caller must release the returned buffer with (false: free()).
static void* D2HFromGpuBuf(butil::GpuBuf* buf, size_t n, bool* from_pool) {
    if (n == 0) {
        return nullptr;
    }
    butil::gdr::BlockPoolAllocator* host_allocator =
            butil::gdr::BlockPoolAllocators::GetInstance()->get_cpu_allocator();
    void* host = nullptr;
    const int64_t block_size = host_allocator->get_block_size();
    if (block_size > 0 && n <= (size_t)block_size) {
        host = host_allocator->AllocateRaw(n);
        if (host != nullptr && from_pool != nullptr) {
            *from_pool = true;
        }
    } else {
        // The CPU pool blocks are small (fixed BLOCK_SIZE); a larger D2H
        // destination must come from the heap. Do NOT pass heap pointers to
        // DeallocateRaw: it would corrupt the pool's free list.
        host = malloc(n);
        if (host != nullptr && from_pool != nullptr) {
            *from_pool = false;
        }
    }
    if (host == nullptr) {
        return nullptr;
    }
    if (buf->copy_from_gpu(host, n) != n) {
        if (from_pool != nullptr && *from_pool) {
            host_allocator->DeallocateRaw(host);
        } else {
            free(host);
        }
        return nullptr;
    }
    return host;
}
// Returns true on success. Returns false when the D2H copy of the request
// body fails; the caller should fail the request.
//
// Data source is msg->device_payload (GpuBuf). Layout of the payload region:
// [protobuf body][host attachment (attachment_size bytes)][device attachment
// (device_attachment_size bytes)]. The protobuf body is D2H-copied into
// `req_buf' (reusing the prefetched host buffer when it covers it); the
// attachments are moved afterwards by MoveAttachmentsToDeviceGpu.
bool FillReqBufGpu(butil::IOBuf* req_buf, MostCommonMessage* msg, int body_without_attachment_size) {
    int meta_size = msg->meta.size();
    int64_t real_prefetch_d2h_size = msg->meta.get_first_data_meta();
    if (header_size + meta_size + body_without_attachment_size <= real_prefetch_d2h_size) {
        void* data = msg->meta.get_first_data_ptr();
        if (data == nullptr) {
            LOG(ERROR) << "illegal prefetched data";
            return false;
        }
        // Consume the payload only after the append succeeds: `req_buf' is
        // the only host copy of the body, so a failed append must not pop
        // the source bytes out of the prefetch buffer.
        if (req_buf->append((char*)data + meta_size,
                            body_without_attachment_size) != 0) {
            LOG(ERROR) << "Fail to append prefetched request body";
            return false;
        }
        msg->device_payload.pop_front(body_without_attachment_size);
    } else {
        bool host_from_pool = true;
        void* host = D2HFromGpuBuf(&msg->device_payload, body_without_attachment_size, &host_from_pool);
        if (host == nullptr || req_buf->append_user_data(
                host, body_without_attachment_size,
                [host, host_from_pool](void*) {
            if (host_from_pool) {
                butil::gdr::BlockPoolAllocators::GetInstance()
                        ->get_cpu_allocator()->DeallocateRaw(host);
            } else {
                free(host);
            } }) != 0) {
            if (host != nullptr) {
                if (host_from_pool) {
                    butil::gdr::BlockPoolAllocators::GetInstance()
                            ->get_cpu_allocator()->DeallocateRaw(host);
                } else {
                    free(host);
                }
            }
            LOG(ERROR) << "Fail to D2H " << body_without_attachment_size
                       << " bytes of request body";
            return false;
        }
        msg->device_payload.pop_front(body_without_attachment_size);
    }
    return true;
}

// Returns true on success; on failure cntl is SetFailed and the caller must
// stop processing this response (res_buf_ptr is left untouched).
//
// Data source is msg->device_payload (GpuBuf); see FillReqBufGpu for the
// payload layout. On success the body is in `res_buf' while BOTH attachments
// (host part first, then device part) are left in msg->device_payload for
// MoveAttachmentsToDeviceGpu, which moves them into
// cntl->response_device_attachment(). cntl->response_attachment() stays empty
// on the GDR path.
bool FillResBufGpu(butil::IOBuf* res_buf, MostCommonMessage* msg, const RpcMeta& meta,
                   butil::IOBuf** res_buf_ptr, Controller* cntl) {
    const int res_size = msg->device_payload.size();
    int meta_size = msg->meta.size();
    // The payload region is [body][host attachment][device attachment]; the
    // body ends before BOTH attachments. attachment_size() must be validated
    // before it is used as an offset (a negative value would otherwise make
    // body_without_attachment_size larger than res_size).
    if (meta.has_attachment_size() &&
        (meta.attachment_size() < 0 || meta.attachment_size() > res_size)) {
        cntl->SetFailed(
                ERESPONSE, "Invalid attachment_size=%d (response_size=%d)",
                meta.attachment_size(), res_size);
        return false;
    }
    const int device_attachment_size = meta.has_device_attachment_size()
            ? meta.device_attachment_size() : 0;
    if (device_attachment_size < 0 ||
        device_attachment_size > res_size - meta.attachment_size()) {
        cntl->SetFailed(
                ERESPONSE, "Invalid device_attachment_size=%d (response_size=%d)",
                device_attachment_size, res_size);
        return false;
    }
    const int body_without_attachment_size = res_size - meta.attachment_size()
            - device_attachment_size;
    int64_t real_prefetch_d2h_size = msg->meta.get_first_data_meta();
    if (body_without_attachment_size > 0) {
        if (header_size + meta_size + body_without_attachment_size <= real_prefetch_d2h_size) {
            void* data = msg->meta.get_first_data_ptr();
            if (data == nullptr) {
                cntl->SetFailed(ERESPONSE, "illegal prefetched data in response");
                return false;
            }
            // Consume the payload only after the append succeeds: `res_buf'
            // is the only host copy of the body, so a failed append must not
            // pop the source bytes out of the prefetch buffer.
            if (res_buf->append((char*)data + meta_size,
                                body_without_attachment_size) != 0) {
                cntl->SetFailed(
                        ERESPONSE, "Fail to append prefetched response body");
                return false;
            }
            msg->device_payload.pop_front(body_without_attachment_size);
        } else {
            bool host_from_pool = true;
            void* host = D2HFromGpuBuf(&msg->device_payload, body_without_attachment_size, &host_from_pool);
            if (host == nullptr || res_buf->append_user_data(
                    host, body_without_attachment_size,
                    [host, host_from_pool](void*) {
            if (host_from_pool) {
                butil::gdr::BlockPoolAllocators::GetInstance()
                        ->get_cpu_allocator()->DeallocateRaw(host);
            } else {
                free(host);
            } }) != 0) {
                if (host != nullptr) {
                    if (host_from_pool) {
                        butil::gdr::BlockPoolAllocators::GetInstance()
                                ->get_cpu_allocator()->DeallocateRaw(host);
                    } else {
                        free(host);
                    }
                }
                cntl->SetFailed(ERESPONSE,
                                "Fail to D2H %d bytes of response body",
                                body_without_attachment_size);
                return false;
            }
            msg->device_payload.pop_front(body_without_attachment_size);
        }
        *res_buf_ptr = res_buf;
    }
    // body_without_attachment_size == 0: the payload consists of attachments
    // only; MoveAttachmentsToDeviceGpu (called by the caller) consumes all of it.
    return true;
}

// Moves ALL remaining bytes of `msg' (after the protobuf body was consumed)
// into `device_attachment'. `host_size' is meta.attachment_size() (may be
// 0/absent), `device_size' is meta.device_attachment_size(). This does NOT
// split the host attachment out: on the GDR receive path the receive buffers
// are GPU pool blocks, so BOTH parts are already in device memory. Returns 0
// on success, -1 on a mismatch (frame boundary violation), in which case the
// caller must fail the RPC. See the declaration in baidu_rpc_protocol.h.
int MoveAttachmentsToDeviceGpu(MostCommonMessage* msg, size_t host_size,
                               size_t device_size,
                               butil::GpuBuf* device_attachment) {
    butil::GpuBuf& src = msg->device_payload;
    if (src.size() != host_size + device_size) {
        LOG(ERROR) << "Attachment size mismatch: payload left=" << src.size()
                   << " host_attachment_size=" << host_size
                   << " device_attachment_size=" << device_size;
        return -1;
    }
    // Move the whole region (host part first, then the device part) into the
    // device attachment without any D2H. `cntl->request_attachment()' /
    // `response_attachment()' therefore stays empty on the GDR path; a
    // receiver that needs the host part on CPU copies the first `host_size'
    // bytes back itself (GpuBuf::copy_from_gpu).
    const size_t total = host_size + device_size;
    if (total > 0) {
        src.cutn(device_attachment, total);
    }
    return 0;
}


// D2H-copies the whole `src' GpuBuf and appends the bytes to the host IOBuf
// `out' (one contiguous buffer released with the IOBuf). Used by the checksum
// paths only: with checksum_with_attachment the checksum covers the body plus
// BOTH attachments (host part first, device part second), and the device
// bytes must be readable on host for that. Returns true on success, false on
// allocation or copy failure (nothing is appended in that case).
bool CopyGpuBufToIOBuf(const butil::GpuBuf* src, butil::IOBuf* out) {
    if (src == nullptr || src->empty()) {
        return true;
    }
    const size_t n = src->size();
    // The CPU pool blocks are small and fixed-size; the device attachment is
    // typically much larger, so allocate from the heap.
    void* host = malloc(n);
    if (host == nullptr) {
        LOG(ERROR) << "CopyGpuBufToIOBuf: fail to malloc " << n << " bytes";
        return false;
    }
    if (src->copy_from_gpu(host, n) != n) {
        LOG(ERROR) << "CopyGpuBufToIOBuf: fail to D2H " << n << " bytes";
        free(host);
        return false;
    }
    if (out->append_user_data(host, n, [](void* p) { free(p); }) != 0) {
        free(host);
        return false;
    }
    return true;
}

// Moves ALL remaining bytes of `msg' (after the protobuf body was consumed,
// either by FillReqBufGpu or FillResBufGpu) into `device_attachment' and,
// when `checksum_with_attachment' is set, D2H-copies the attachments into
// `checksum_part' so the caller can feed the checksum with the same byte
// range the sender covered ([host attachment][device attachment]). This is
// the shared tail of the GDR branches in ProcessRpcRequest and
// ProcessRpcResponse; `err_code'/`what' tell SetFailed apart.
// Returns 0 on success, -1 on failure (cntl is SetFailed).
int MoveAndChecksumAttachmentsGpu(MostCommonMessage* msg,
                                  size_t host_size, size_t device_size,
                                  bool checksum_with_attachment,
                                  butil::GpuBuf* device_attachment,
                                  butil::IOBuf* checksum_part,
                                  Controller* cntl, int err_code,
                                  const char* what) {
    if (MoveAttachmentsToDeviceGpu(
            msg, host_size, device_size, device_attachment) != 0) {
        cntl->SetFailed(err_code, "Fail to move %s attachments from gpu", what);
        return -1;
    }
    if (checksum_with_attachment && !device_attachment->empty()) {
        // With checksum_with_attachment the sender computed the checksum over
        // the body plus the host attachment plus the device attachment (in
        // this order). On the GDR path BOTH attachment parts are in device
        // memory, so D2H-copy them into a temporary IOBuf and fold it into
        // the checksum input in the caller. The user-facing attachment
        // (request_attachment()/response_attachment()) stays empty on the
        // GDR path (zero copy).
        if (!CopyGpuBufToIOBuf(device_attachment, checksum_part)) {
            cntl->SetFailed(err_code,
                            "Fail to D2H copy %s attachments (size=%zu)"
                            " for checksum",
                            what, device_attachment->size());
            return -1;
        }
    }
    return 0;
}

}  // namespace policy
}  // namespace brpc

#endif
