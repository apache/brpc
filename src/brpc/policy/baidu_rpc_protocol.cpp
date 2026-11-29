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


#include <google/protobuf/descriptor.h>         // MethodDescriptor
#include <google/protobuf/message.h>            // Message
#include <google/protobuf/io/zero_copy_stream_impl_lite.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/text_format.h>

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

extern "C" {
void bthread_assign_data(void* data);
}


namespace brpc {
namespace policy {

DEFINE_bool(baidu_protocol_use_fullname, true,
            "If this flag is true, baidu_std puts service.full_name in requests"
            ", otherwise puts service.name (required by jprotobuf).");

DEFINE_bool(baidu_std_protocol_deliver_timeout_ms, false,
            "If this flag is true, baidu_std puts timeout_ms in requests.");

DECLARE_bool(pb_enum_as_number);

// Notes:
// 1. 12-byte header [PRPC][body_size][meta_size]
// 2. body_size and meta_size are in network byte order
// 3. Use service->full_name() + method_name to specify the method to call
// 4. `attachment_size' is set iff request/response has attachment
// 5. Not supported: chunk_info

// Pack header into `buf'
inline void PackRpcHeader(char* rpc_header, uint32_t meta_size, int payload_size) {
    uint32_t* dummy = (uint32_t*)rpc_header;  // suppress strict-alias warning
    *dummy = *(uint32_t*)"PRPC";
    butil::RawPacker(rpc_header + 4)
        .pack32(meta_size + payload_size)
        .pack32(meta_size);
}

static void SerializeRpcHeaderAndMeta(
    butil::IOBuf* out, const RpcMeta& meta, int payload_size) {
    const uint32_t meta_size = GetProtobufByteSize(meta);
    if (meta_size <= 244) { // most common cases
        char header_and_meta[12 + meta_size];
        PackRpcHeader(header_and_meta, meta_size, payload_size);
        ::google::protobuf::io::ArrayOutputStream arr_out(header_and_meta + 12, meta_size);
        ::google::protobuf::io::CodedOutputStream coded_out(&arr_out);
        meta.SerializeWithCachedSizes(&coded_out); // not calling ByteSize again
        CHECK(!coded_out.HadError());
        CHECK_EQ(0, out->append(header_and_meta, sizeof(header_and_meta)));
    } else {
        char header[12];
        PackRpcHeader(header, meta_size, payload_size);
        CHECK_EQ(0, out->append(header, sizeof(header)));
        butil::IOBufAsZeroCopyOutputStream buf_stream(out);
        ::google::protobuf::io::CodedOutputStream coded_out(&buf_stream);
        meta.SerializeWithCachedSizes(&coded_out);
        CHECK(!coded_out.HadError());
    }
}

ParseResult ParseRpcMessage(butil::IOBuf* source, Socket* socket,
                            bool /*read_eof*/, const void*) {
    char header_buf[12];
    const size_t n = source->copy_to(header_buf, sizeof(header_buf));
    if (n >= 4) {
        void* dummy = header_buf;
        if (*(const uint32_t*)dummy != *(const uint32_t*)"PRPC") {
            return MakeParseError(PARSE_ERROR_TRY_OTHERS);
        }
    } else {
        if (memcmp(header_buf, "PRPC", n) != 0) {
            return MakeParseError(PARSE_ERROR_TRY_OTHERS);
        }
    }
    if (n < sizeof(header_buf)) {
        return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
    }
    uint32_t body_size;
    uint32_t meta_size;
    butil::RawUnpacker(header_buf + 4).unpack32(body_size).unpack32(meta_size);
    if (body_size > FLAGS_max_body_size) {
        // We need this log to report the body_size to give users some clues
        // which is not printed in InputMessenger.
        LOG(ERROR) << "body_size=" << body_size << " from "
                   << socket->remote_side() << " is too large";
        return MakeParseError(PARSE_ERROR_TOO_BIG_DATA);
    } else if (source->length() < sizeof(header_buf) + body_size) {
        return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
    }
    if (meta_size > body_size) {
        LOG(ERROR) << "meta_size=" << meta_size << " is bigger than body_size="
                   << body_size;
        // Pop the message
        source->pop_front(sizeof(header_buf) + body_size);
        return MakeParseError(PARSE_ERROR_TRY_OTHERS);
    }
    source->pop_front(sizeof(header_buf));
    MostCommonMessage* msg = MostCommonMessage::Get();
    source->cutn(&msg->meta, meta_size);
    source->cutn(&msg->payload, body_size - meta_size);
    return MakeMessage(msg);
}

bool SerializeRpcMessage(const google::protobuf::Message& message,
                         Controller& cntl, ContentType content_type,
                         CompressType compress_type, ChecksumType checksum_type,
                         butil::IOBuf* buf,
                         const butil::IOBuf* checksum_attachment) {
    auto serialize = [&](Serializer& serializer) -> bool {
        bool ok;
        if (COMPRESS_TYPE_NONE == compress_type) {
            butil::IOBufAsZeroCopyOutputStream stream(buf);
            ok = serializer.SerializeTo(&stream);
        } else {
            const CompressHandler* handler = FindCompressHandler(compress_type);
            if (nullptr == handler) {
                return false;
            }
            ok = handler->Compress(serializer, buf);
        }
        ChecksumIn checksum_in{buf, &cntl, checksum_attachment};
        ComputeDataChecksum(checksum_in, checksum_type);
        return ok;
    };

    if (CONTENT_TYPE_PB == content_type) {
        Serializer serializer([&message](google::protobuf::io::ZeroCopyOutputStream* output) -> bool {
            return message.SerializeToZeroCopyStream(output);
        });
        return serialize(serializer);
    } else if (CONTENT_TYPE_JSON == content_type) {
        Serializer serializer([&message, &cntl](google::protobuf::io::ZeroCopyOutputStream* output) -> bool {
            json2pb::Pb2JsonOptions options;
            options.bytes_to_base64 = cntl.has_pb_bytes_to_base64();
            options.jsonify_empty_array = cntl.has_pb_jsonify_empty_array();
            options.always_print_primitive_fields = cntl.has_always_print_primitive_fields();
            options.single_repeated_to_array = cntl.has_pb_single_repeated_to_array();
            options.enum_option = FLAGS_pb_enum_as_number
                                  ? json2pb::OUTPUT_ENUM_BY_NUMBER
                                  : json2pb::OUTPUT_ENUM_BY_NAME;
            std::string error;
            bool ok = json2pb::ProtoMessageToJson(message, output, options, &error);
            if (!ok) {
                LOG(INFO) << "Fail to serialize message="
                          << message.GetDescriptor()->full_name()
                          << " to json :" << error;
            }
            return ok;
        });
        return serialize(serializer);
    } else if (CONTENT_TYPE_PROTO_JSON == content_type) {
        Serializer serializer([&message, &cntl](google::protobuf::io::ZeroCopyOutputStream* output) -> bool {
            json2pb::Pb2ProtoJsonOptions options;
            options.always_print_enums_as_ints = FLAGS_pb_enum_as_number;
            AlwaysPrintPrimitiveFields(options) = cntl.has_always_print_primitive_fields();
            std::string error;
            bool ok = json2pb::ProtoMessageToProtoJson(message, output, options, &error);
            if (!ok) {
                LOG(INFO) << "Fail to serialize message="
                          << message.GetDescriptor()->full_name()
                          << " to proto-json :" << error;
            }
            return ok;
        });
        return serialize(serializer);
    } else if (CONTENT_TYPE_PROTO_TEXT == content_type) {
        Serializer serializer([&message](google::protobuf::io::ZeroCopyOutputStream* output) -> bool {
            return google::protobuf::TextFormat::Print(message, output);
        });
        return serialize(serializer);
    }
    return false;
}

static bool SerializeResponse(const google::protobuf::Message& res,
                              Controller& cntl, butil::IOBuf& buf) {
    if (res.GetDescriptor() == SerializedResponse::descriptor()) {
        buf.swap(((SerializedResponse&)res).serialized_data());
        return true;
    }

    if (!res.IsInitialized()) {
        cntl.SetFailed(ERESPONSE, "Missing required fields in response: %s",
                       res.InitializationErrorString().c_str());
        return false;
    }

    ContentType content_type = cntl.response_content_type();
    CompressType compress_type = cntl.response_compress_type();
    ChecksumType checksum_type = cntl.response_checksum_type();
    const butil::IOBuf* checksum_attachment = nullptr;
    // With checksum_with_attachment the checksum covers the body plus the
    // host attachment and then the device attachment (in this order); see the
    // same comment in SerializeRpcRequest().
    butil::IOBuf device_checksum_part;
    if (cntl.response_checksum_attachment()) {
        // See the same check in SerializeRpcRequest() for the rationale;
        // baidu_std never sets this flag itself but we defend anyway.
        if (!cntl.is_response_read_progressively()) {
            checksum_attachment = &cntl.response_attachment();
#if BRPC_WITH_GDR
            if (!cntl.response_device_attachment().empty()) {
                // Checksum order: host attachment first, device attachment
                // second (same order the receiver folds them).
                device_checksum_part.append(cntl.response_attachment());
                if (!policy::CopyGpuBufToIOBuf(
                        &cntl.response_device_attachment(),
                        &device_checksum_part)) {
                    cntl.SetFailed(
                        ERESPONSE,
                        "Fail to D2H copy the response device attachment "
                        "(size=%zu) for checksum",
                        cntl.response_device_attachment().size());
                    return false;
                }
                checksum_attachment = &device_checksum_part;
            }
#endif  // BRPC_WITH_GDR
        }
    }
    if (!SerializeRpcMessage(res, cntl, content_type, compress_type,
                             checksum_type, &buf, checksum_attachment)) {
        cntl.SetFailed(ERESPONSE,
                       "Fail to serialize response=%s, "
                       "ContentType=%s, CompressType=%s, ChecksumType=%s",
                       butil::EnsureString(res.GetDescriptor()->full_name()).c_str(),
                       ContentTypeToCStr(content_type),
                       CompressTypeToCStr(compress_type),
                       ChecksumTypeToCStr(checksum_type));
        return false;
    }
    return true;
}

namespace {
struct BaiduProxyPBMessages : public RpcPBMessages {
    static BaiduProxyPBMessages* Get() {
        return butil::get_object<BaiduProxyPBMessages>();
    }

    static void Return(BaiduProxyPBMessages* messages) {
        messages->Clear();
        butil::return_object(messages);
    }

    void Clear() {
        request.Clear();
        response.Clear();
    }

    ::google::protobuf::Message* Request() override { return &request; }
    ::google::protobuf::Message* Response() override { return &response; }

    SerializedRequest request;
    SerializedResponse response;
};
}

static bool IsBaiduMasterService(const Server* server,
                                 const butil::EndPoint& local_side) {
    return nullptr != server->options().baidu_master_service &&
           !IsInternalPort(*server, local_side);
}

namespace {

// Split the payload region of a baidu_std frame into its three parts:
//   [protobuf body][host attachment][device attachment]
// `device_attachment_size' is set by any peer that has a device attachment to
// send, and the receiver may or may not be GDR-capable, so the field has to be
// validated against the frame on both receive paths. Returns false (and sets
// `*err_text') when the announced sizes do not fit in `payload_size'.
//
// `payload_size' is the size_t frame length narrowed to int by the caller, so
// it is checked here as well: a frame larger than INT_MAX wraps to a negative
// value, and every comparison below would then fail with a misleading
// "Invalid attachment_size" even for a well-formed frame (max_body_size can be
// configured above 2GB).
bool SplitPayloadSizes(const RpcMeta& meta, int payload_size,
                       int* body_size, size_t* host_attachment_size,
                       size_t* device_attachment_size, const char** err_text) {
    if (payload_size < 0) {
        *err_text = "Payload size exceeds INT_MAX";
        return false;
    }
    if (meta.has_attachment_size() &&
        (meta.attachment_size() < 0 || meta.attachment_size() > payload_size)) {
        *err_text = "Invalid attachment_size";
        return false;
    }
    if (meta.has_device_attachment_size() &&
        (meta.device_attachment_size() < 0 ||
         meta.device_attachment_size() >
             payload_size - meta.attachment_size())) {
        *err_text = "Invalid device_attachment_size";
        return false;
    }
    *host_attachment_size = meta.has_attachment_size()
            ? static_cast<size_t>(meta.attachment_size()) : 0;
    *device_attachment_size = meta.has_device_attachment_size()
            ? static_cast<size_t>(meta.device_attachment_size()) : 0;
    *body_size = payload_size - static_cast<int>(*host_attachment_size)
            - static_cast<int>(*device_attachment_size);
    return true;
}

}  // namespace

// Thin wrapper over the file-local SplitPayloadSizes() so unit tests can
// exercise the size validation directly. Used by UT, can't be static.
bool SplitPayloadSizesForTest(const RpcMeta& meta, int payload_size,
                              int* body_size, size_t* host_attachment_size,
                              size_t* device_attachment_size,
                              const char** err_text) {
    return SplitPayloadSizes(meta, payload_size, body_size,
                             host_attachment_size, device_attachment_size,
                             err_text);
}

// Used by UT, can't be static.
void SendRpcResponse(int64_t correlation_id, Controller* cntl,
                     RpcPBMessages* messages, const Server* server,
                     MethodStatus* method_status, int64_t received_us,
                     std::shared_ptr<Span> span) {
    ControllerPrivateAccessor accessor(cntl);
    if (span) {
        span->set_start_send_us(butil::cpuwide_time_us());
    }
    Socket* sock = accessor.get_sending_socket();

    const google::protobuf::Message* req = nullptr == messages ? nullptr : messages->Request();
    const google::protobuf::Message* res = nullptr == messages ? nullptr : messages->Response();

    // Recycle resources at the end of this function.
    BRPC_SCOPE_EXIT {
        {
            // Remove concurrency and record latency at first.
            ConcurrencyRemover concurrency_remover(method_status, cntl, received_us);
        }

        std::unique_ptr<Controller, LogErrorTextAndDelete> recycle_cntl(cntl);

        if (nullptr == messages) {
            return;
        }

        cntl->CallAfterRpcResp(req, res);
        if (IsBaiduMasterService(server, cntl->local_side())) {
            BaiduProxyPBMessages::Return(static_cast<BaiduProxyPBMessages*>(messages));
        } else {
            server->options().rpc_pb_message_factory->Return(messages);
        }
    };
    
    StreamIds response_stream_ids = accessor.response_streams();

    if (cntl->IsCloseConnection()) {
        for(size_t i = 0; i < response_stream_ids.size(); ++i) {
            StreamClose(response_stream_ids[i]);
        }
        sock->SetFailed();
        return;
    }
    bool append_body = false;
    butil::IOBuf res_body;
    // `res' can be nullptr here, in which case we don't serialize it
    // If user calls `SetFailed' on Controller, we don't serialize
    // response either
    if (res != nullptr && !cntl->Failed()) {
        append_body = SerializeResponse(*res, *cntl, res_body);
    }

    // Don't use res->ByteSize() since it may be compressed
    size_t res_size = 0;
    size_t attached_size = 0;
    if (append_body) {
        res_size = res_body.length();
        attached_size = cntl->response_attachment().length();
    }

    int error_code = cntl->ErrorCode();
    if (error_code == -1) {
        // replace general error (-1) with INTERNAL_SERVER_ERROR to make a
        // distinction between server error and client error
        error_code = EINTERNAL;
    }
    RpcMeta meta;
    RpcResponseMeta* response_meta = meta.mutable_response();
    response_meta->set_error_code(error_code);
    if (!cntl->ErrorText().empty()) {
        // Only set error_text when it's not empty since protobuf Message
        // always new the string no matter if it's empty or not.
        response_meta->set_error_text(cntl->ErrorText());
    }
    meta.set_correlation_id(correlation_id);
    meta.set_compress_type(cntl->response_compress_type());
    meta.set_content_type(cntl->response_content_type());
    meta.set_checksum_type(cntl->response_checksum_type());
    meta.set_checksum_value(accessor.checksum_value());
    if (cntl->response_checksum_attachment()) {
        meta.set_checksum_with_attachment(true);
    }
    if (attached_size > 0) {
        meta.set_attachment_size(attached_size);
    }
#if BRPC_WITH_GDR
    // The device attachment is sent after the host attachment, so it is part
    // of the same body_size accounting (device_attachment_size counts bytes
    // inside body_size, after attachment_size host bytes).
    //
    // The field is announced unconditionally: the peer is told how many bytes
    // the frame carries, and Socket::Write() below rejects the whole write
    // (ENOSYS) when the connection cannot carry device bytes, so a peer never
    // observes a frame whose meta promises bytes that were not sent. A
    // non-GDR receiver therefore only ever sees this field on a frame it
    // actually receives in full, and treats the device part as host
    // attachment bytes (see ProcessRpcRequest/ProcessRpcResponse).
    const size_t device_attached_size = cntl->response_device_attachment().size();
    if (device_attached_size) {
        meta.set_device_attachment_size(device_attached_size);
    }
#endif  // BRPC_WITH_GDR
    StreamId response_stream_id = INVALID_STREAM_ID;
    StreamUniquePtr stream_ptr;
    if (!response_stream_ids.empty()) {
        response_stream_id = response_stream_ids[0];
        if (Stream::Address(response_stream_id, &stream_ptr) == 0) {
            Stream* s = stream_ptr.get();
            StreamSettings *stream_settings = meta.mutable_stream_settings();
            s->FillSettings(stream_settings);
            if (s->SetHostSocket(sock) != 0) {
                cntl->SetFailed(EINVAL, "Fail to bind stream=%" PRIu64
                                " to %s", response_stream_id,
                                sock->description().c_str());
                Stream::SetFailed(response_stream_ids, EINVAL,
                                  "%s", cntl->ErrorText().c_str());
                return;
            }
            for (size_t i = 1; i < response_stream_ids.size(); ++i) {
                stream_settings->mutable_extra_stream_ids()->Add(response_stream_ids[i]);
            }
        } else {
            LOG(WARNING) << "Stream=" << response_stream_id 
                         << " was closed before sending response";
        }
    }

    if (cntl->has_response_user_fields() &&
        !cntl->response_user_fields()->empty()) {
        ::google::protobuf::Map<std::string, std::string>& user_fields
            = *meta.mutable_user_fields();
        user_fields.insert(cntl->response_user_fields()->begin(),
                           cntl->response_user_fields()->end());

    }

    butil::IOBuf res_buf;
#if BRPC_WITH_GDR
    SerializeRpcHeaderAndMeta(&res_buf, meta,
                              res_size + attached_size + device_attached_size);
#else
    SerializeRpcHeaderAndMeta(&res_buf, meta, res_size + attached_size);
#endif  // BRPC_WITH_GDR
    if (append_body) {
        res_buf.append(res_body.movable());
        if (attached_size > 0) {
            res_buf.append(cntl->response_attachment().movable());
        }
    }

    ResponseWriteInfo args;
    bthread_id_t response_id = INVALID_BTHREAD_ID;
    if (span) {
        span->set_response_size(res_buf.size());
        CHECK_EQ(0, bthread_id_create(&response_id, &args, HandleResponseWritten));
    }

    // Send rpc response over stream even if server side failed to create
    // stream for some reason.
    if (cntl->has_remote_stream()) {
        // Send the response over stream to notify that this stream connection
        // is successfully built.
        // Response_stream can be INVALID_STREAM_ID when error occurs.
        if (SendStreamData(sock, &res_buf,
                           accessor.remote_stream_settings()->stream_id(),
                           response_stream_id, response_id) != 0) {
            error_code = errno;
            PLOG_IF(WARNING, error_code != EPIPE)
                << "Fail to write into " << sock->description();
            cntl->SetFailed(error_code,  "Fail to write into %s",
                            sock->description().c_str());
            Stream::SetFailed(response_stream_ids, error_code,
                              "Fail to write into %s",
                              sock->description().c_str());
            return;
        }

        // Now it's ok the mark these server-side streams as connected as all the
        // written user data would follower the RPC response.
        // Reuse stream_ptr to avoid address first stream id again
        if (stream_ptr) {
            stream_ptr->SetConnected();
        }
        for (size_t i = 1; i < response_stream_ids.size(); ++i) {
            StreamId extra_stream_id = response_stream_ids[i];
            StreamUniquePtr extra_stream_ptr;
            if (Stream::Address(extra_stream_id, &extra_stream_ptr) == 0) {
                Stream* extra_stream = extra_stream_ptr.get();
                if (extra_stream->SetHostSocket(sock) == 0) {
                    extra_stream->SetConnected();
                } else {
                    Stream::SetFailed(extra_stream_id, EINVAL,
                                      "Fail to bind stream to %s",
                                      sock->description().c_str());
                }
            } else {
                LOG(WARNING) << "Stream=" << extra_stream_id
                             << " was closed before sending response";
            }
        }
    } else{
        // Have the risk of unlimited pending responses, in which case, tell
        // users to set max_concurrency.
        Socket::WriteOptions wopt;
        wopt.ignore_eovercrowded = true;
        if (INVALID_BTHREAD_ID != response_id) {
            wopt.id_wait = response_id;
            wopt.notify_on_success = true;
        }
#if BRPC_WITH_GDR
        // The device attachment travels outside `res_buf'; the socket layer
        // takes a shallow copy of its GpuBuf on success and fails the
        // response with ENOSYS when the connection cannot send device bytes.
        if (!cntl->response_device_attachment().empty()) {
            if (sock->Write(&res_buf,
                            &cntl->response_device_attachment(),
                            &wopt) != 0) {
                const int errcode = errno;
                PLOG_IF(WARNING, errcode != EPIPE) << "Fail to write into " << *sock;
                cntl->SetFailed(errcode, "Fail to write into %s",
                                sock->description().c_str());
                return;
            }
        } else
#endif  // BRPC_WITH_GDR
        if (sock->Write(&res_buf, &wopt) != 0) {
            const int errcode = errno;
            PLOG_IF(WARNING, errcode != EPIPE) << "Fail to write into " << *sock;
            cntl->SetFailed(errcode, "Fail to write into %s",
                            sock->description().c_str());
            return;
        }
    }

    if (span) {
        bthread_id_join(response_id);
        // Do not care about the result of background writing.
        // TODO: this is not sent
        span->set_sent_us(args.sent_us);
    }
}

namespace {
struct CallMethodInBackupThreadArgs {
    ::google::protobuf::Service* service;
    const ::google::protobuf::MethodDescriptor* method;
    ::google::protobuf::RpcController* controller;
    const ::google::protobuf::Message* request;
    ::google::protobuf::Message* response;
    ::google::protobuf::Closure* done;
};
}

static void CallMethodInBackupThread(void* void_args) {
    CallMethodInBackupThreadArgs* args = (CallMethodInBackupThreadArgs*)void_args;
    args->service->CallMethod(args->method, args->controller, args->request,
                              args->response, args->done);
    delete args;
}

// Used by other protocols as well.
void EndRunningCallMethodInPool(
    ::google::protobuf::Service* service,
    const ::google::protobuf::MethodDescriptor* method,
    ::google::protobuf::RpcController* controller,
    const ::google::protobuf::Message* request,
    ::google::protobuf::Message* response,
    ::google::protobuf::Closure* done) {
    CallMethodInBackupThreadArgs* args = new CallMethodInBackupThreadArgs;
    args->service = service;
    args->method = method;
    args->controller = controller;
    args->request = request;
    args->response = response;
    args->done = done;
    return EndRunningUserCodeInPool(CallMethodInBackupThread, args);
};

bool DeserializeRpcMessage(const butil::IOBuf& data, Controller& cntl,
                           ContentType content_type, CompressType compress_type,
                           ChecksumType checksum_type,
                           google::protobuf::Message* message,
                           const butil::IOBuf* checksum_attachment) {
    auto deserialize = [&](Deserializer& deserializer) -> bool {
        ChecksumIn checksum_in{&data, &cntl, checksum_attachment};
        bool ok = VerifyDataChecksum(checksum_in, checksum_type);
        if (!ok) {
            return ok;
        }
        if (COMPRESS_TYPE_NONE == compress_type) {
            butil::IOBufAsZeroCopyInputStream stream(data);
            ok = deserializer.DeserializeFrom(&stream);
        } else {
            const CompressHandler* handler = FindCompressHandler(compress_type);
            if (nullptr == handler) {
                return false;
            }
            ok = handler->Decompress(data, &deserializer);
        }
        return ok;
    };

    if (CONTENT_TYPE_PB == content_type) {
        Deserializer deserializer([message](
            google::protobuf::io::ZeroCopyInputStream* input) -> bool {
            return message->ParseFromZeroCopyStream(input);
        });
        return deserialize(deserializer);
    } else if (CONTENT_TYPE_JSON == content_type) {
        Deserializer deserializer([message, &cntl](
            google::protobuf::io::ZeroCopyInputStream* input) -> bool {
            json2pb::Json2PbOptions options;
            options.base64_to_bytes = cntl.has_pb_bytes_to_base64();
            options.array_to_single_repeated = cntl.has_pb_single_repeated_to_array();
            std::string error;
            bool ok = json2pb::JsonToProtoMessage(input, message, options, &error);
            if (!ok) {
                LOG(INFO) << "Fail to parse json to "
                          << message->GetDescriptor()->full_name()
                          << ": "<< error;
            }
            return ok;
        });
        return deserialize(deserializer);
    } else if (CONTENT_TYPE_PROTO_JSON == content_type) {
        Deserializer deserializer([message](
            google::protobuf::io::ZeroCopyInputStream* input) -> bool {
            json2pb::ProtoJson2PbOptions options;
            options.ignore_unknown_fields = true;
            std::string error;
            bool ok = json2pb::ProtoJsonToProtoMessage(input, message, options, &error);
            if (!ok) {
                LOG(INFO) << "Fail to parse proto-json to "
                          << message->GetDescriptor()->full_name()
                          << ": "<< error;
            }
            return ok;
        });
        return deserialize(deserializer);
    } else if (CONTENT_TYPE_PROTO_TEXT == content_type) {
        Deserializer deserializer([message](
            google::protobuf::io::ZeroCopyInputStream* input) -> bool {
            return google::protobuf::TextFormat::Parse(input, message);
        });
        return deserialize(deserializer);
    }
    return false;
}

void ProcessRpcRequest(InputMessageBase* msg_base) {
    const int64_t start_parse_us = butil::cpuwide_time_us();
    DestroyingPtr<MostCommonMessage> msg(static_cast<MostCommonMessage*>(msg_base));
    SocketUniquePtr socket_guard(msg->ReleaseSocket());
    Socket* socket = socket_guard.get();
    const Server* server = static_cast<const Server*>(msg_base->arg());
    ScopedNonServiceError non_service_error(server);

    RpcMeta meta;
    if (!ParsePbFromIOBuf(&meta, msg->meta)) {
        LOG(WARNING) << "Fail to parse RpcMeta from " << *socket;
        socket->SetFailed(EREQUEST, "Fail to parse RpcMeta from %s",
                          socket->description().c_str());
        return;
    }
    const RpcRequestMeta &request_meta = meta.request();

    SampledRequest* sample = AskToBeSampled();
#if BRPC_WITH_GDR
    // TODO: GDR is not supported by rpc_dump yet. `msg->payload' holds GPU
    // blocks that RpcDumpContext would later serialize with regular writev,
    // which cannot dereference device memory. Until GDR + rpc_dump is
    // implemented and tested, skip sampling GPU-resident requests instead
    // of submitting a sample that fails to dump.
    if (sample && !msg->device_payload.empty()) {
        LOG(WARNING) << "rpc_dump is not supported on GDR connections; "
                        "skip sampling this gpu-resident request";
        delete sample;
        sample = nullptr;
    }
#endif  // BRPC_WITH_GDR
    if (sample) {
        sample->meta.set_service_name(request_meta.service_name());
        sample->meta.set_method_name(request_meta.method_name());
        sample->meta.set_compress_type((CompressType)meta.compress_type());
        sample->meta.set_protocol_type(PROTOCOL_BAIDU_STD);
        sample->meta.set_attachment_size(meta.attachment_size());
        sample->meta.set_authentication_data(meta.authentication_data());
        sample->request = msg->payload;
        sample->submit(start_parse_us);
    }

    std::unique_ptr<Controller> cntl(new Controller);

    RpcPBMessages* messages = nullptr;

    ServerPrivateAccessor server_accessor(server);
    ControllerPrivateAccessor accessor(cntl.get());
    const bool security_mode = server->options().security_mode() &&
                               socket->user() == server_accessor.acceptor();
    if (request_meta.has_log_id()) {
        cntl->set_log_id(request_meta.log_id());
    }
    if (request_meta.has_request_id()) {
        cntl->set_request_id(request_meta.request_id());
    }
    if (request_meta.has_timeout_ms()) {
        cntl->set_timeout_ms(request_meta.timeout_ms());
    }
    cntl->set_request_content_type(meta.content_type());
    cntl->set_request_compress_type((CompressType)meta.compress_type());
    cntl->set_request_checksum_type((ChecksumType)meta.checksum_type());
    cntl->set_request_checksum_attachment(meta.checksum_with_attachment());
    cntl->set_rpc_received_us(msg->received_us());
    accessor.set_checksum_value(meta.checksum_value());
    accessor.set_server(server)
        .set_security_mode(security_mode)
        .set_peer_id(socket->id())
        .set_remote_side(socket->remote_side())
        .set_local_side(socket->local_side())
        .set_auth_context(socket->auth_context())
        .set_request_protocol(PROTOCOL_BAIDU_STD)
        .set_begin_time_us(msg->received_us())
        .move_in_server_receiving_sock(socket_guard);

    if (meta.has_stream_settings()) {
        accessor.set_remote_stream_settings(meta.release_stream_settings());
    }

    if (!meta.user_fields().empty()) {
        for (const auto& it : meta.user_fields()) {
            (*cntl->request_user_fields())[it.first] = it.second;
        }
    }

    // Tag the bthread with this server's key for thread_local_data().
    if (server->thread_local_options().thread_local_data_factory) {
        bthread_assign_data((void*)&server->thread_local_options());
    }

    std::shared_ptr<Span> span;
    if (IsTraceable(request_meta.has_trace_id())) {
        span = Span::CreateServerSpan(
            request_meta.trace_id(), request_meta.span_id(),
            request_meta.parent_span_id(), msg->base_real_us());
        accessor.set_span(span);
        span->set_log_id(request_meta.log_id());
        span->set_remote_side(cntl->remote_side());
        span->set_protocol(PROTOCOL_BAIDU_STD);
        span->set_received_us(msg->received_us());
        span->set_start_parse_us(start_parse_us);
        span->set_request_size(msg->payload.size() + msg->meta.size() + 12);
    }

    MethodStatus* method_status = nullptr;
    do {
        if (!server->IsRunning()) {
            cntl->SetFailed(ELOGOFF, "Server is stopping");
            break;
        }

        if (!server_accessor.AddConcurrency(cntl.get())) {
            cntl->SetFailed(
                ELIMIT, "Reached server's max_concurrency=%d",
                server->options().max_concurrency);
            break;
        }

        if (FLAGS_usercode_in_pthread && TooManyUserCode()) {
            cntl->SetFailed(ELIMIT, "Too many user code to run when"
                            " -usercode_in_pthread is on");
            break;
        }

        // GDR: the payload region (body + attachments) lives in
        // msg->device_payload (GpuBuf), not in msg->payload (IOBuf).
#if BRPC_WITH_GDR
        const int req_size = static_cast<int>(
                msg->device_payload.empty() ? msg->payload.size()
                                            : msg->device_payload.size());
#else
        const int req_size = static_cast<int>(msg->payload.size());
#endif  // BRPC_WITH_GDR
        // A peer that has a device attachment always announces it in
        // device_attachment_size, even when this end is not GDR-capable (the
        // field is negotiated by the frame, not by the connection). Validate
        // both attachment sizes here so that neither path can compute a
        // negative body size.
        int body_without_attachment_size = 0;
        size_t host_attachment_size = 0;
        size_t device_attachment_size = 0;
        const char* split_err = nullptr;
        if (!SplitPayloadSizes(meta, req_size, &body_without_attachment_size,
                               &host_attachment_size, &device_attachment_size,
                               &split_err)) {
            cntl->SetFailed(EREQUEST, "%s (request_size=%d attachment_size=%d"
                            " device_attachment_size=%d)",
                            split_err, req_size, meta.attachment_size(),
                            meta.device_attachment_size());
            break;
        }
#if !BRPC_WITH_GDR
        // Without GDR the device attachment is indistinguishable from the host
        // attachment on the wire, so both parts are already accounted for in
        // the split above; only the sizes are needed to cut the body.
        (void)host_attachment_size;
        (void)device_attachment_size;
#endif  // !BRPC_WITH_GDR

        google::protobuf::Service* svc = nullptr;
        google::protobuf::MethodDescriptor* method = nullptr;
        if (IsBaiduMasterService(server, cntl->local_side())) {
            if (socket->is_overcrowded() &&
              !server->options().ignore_eovercrowded &&
              !server->options().baidu_master_service->ignore_eovercrowded()) {
                  cntl->SetFailed(EOVERCROWDED, "Connection to %s is overcrowded",
                                  butil::endpoint2str(socket->remote_side()).c_str());
                  break;
            }
            svc = server->options().baidu_master_service;
            auto sampled_request = new SampledRequest;
            sampled_request->meta.set_service_name(request_meta.service_name());
            sampled_request->meta.set_method_name(request_meta.method_name());
            cntl->reset_sampled_request(sampled_request);
            // Switch to service-specific error.
            non_service_error.release();
            method_status = server->options().baidu_master_service->_status;
            if (method_status) {
                int rejected_cc = 0;
                if (!method_status->OnRequested(&rejected_cc, cntl.get())) {
                    cntl->SetFailed(ELIMIT, "Rejected by %s's ConcurrencyLimiter, concurrency=%d",
                                    butil::class_name<BaiduMasterService>(), rejected_cc);
                    break;
                }
            }
            if (span) {
                span->ResetServerSpanName(sampled_request->meta.method_name());
            }

            messages = BaiduProxyPBMessages::Get();
#if BRPC_WITH_GDR
            // GDR is not supported on servers with a baidu_master_service:
            // the master service forwards the raw SerializedRequest to a
            // backend chosen by GetChannel() without running any user code,
            // and that backend is usually not GDR-capable, so forwarding
            // GPU-resident blocks would make writev() send from device
            // addresses (EFAULT). Reject the request explicitly instead of
            // copying everything down to host memory (which would silently
            // negate the zero-copy purpose of GDR). See docs/cn/gdr.md.
            if (!msg->device_payload.empty()) {
                cntl->SetFailed(
                    EREQUEST,
                    "baidu_master_service is not supported with GDR "
                    "(GPU Direct RDMA); do not enable GDR on a proxy "
                    "server with baidu_master_service");
                break;
            }
#endif  // BRPC_WITH_GDR
            msg->payload.cutn(&((SerializedRequest*)messages->Request())->serialized_data(),
                              body_without_attachment_size);
            if (!msg->payload.empty()) {
                // Both the host and the device attachment bytes are handed to
                // the backend as one host attachment: a non-GDR receiver has
                // them in host memory already (plain RDMA / TCP), so no copy
                // is needed, only the right split above.
                cntl->request_attachment().swap(msg->payload);
            }
        } else {
            // NOTE(gejun): jprotobuf sends service names without packages. So the
            // name should be changed to full when it's not.
            butil::StringPiece svc_name(request_meta.service_name());
            if (svc_name.find('.') == butil::StringPiece::npos) {
                const Server::ServiceProperty* sp =
                    server_accessor.FindServicePropertyByName(svc_name);
                if (nullptr == sp) {
                    cntl->SetFailed(ENOSERVICE, "Fail to find service=%s",
                                    request_meta.service_name().c_str());
                    break;
                }
                svc_name = sp->service->GetDescriptor()->full_name();
            }
            const Server::MethodProperty* mp =
                server_accessor.FindMethodPropertyByFullName(
                    svc_name, request_meta.method_name());
            if (nullptr == mp) {
                cntl->SetFailed(ENOMETHOD, "Fail to find method=%s/%s",
                                request_meta.service_name().c_str(),
                                request_meta.method_name().c_str());
                break;
            }
            if (RejectBuiltinAccess(cntl.get(), *server, mp) ||
                RejectNonBuiltinAccessFromInternalPort(cntl.get(), *server, mp)) {
                break;
            }
            if (mp->service->GetDescriptor() == BadMethodService::descriptor()) {
                BadMethodRequest breq;
                BadMethodResponse bres;
                breq.set_service_name(request_meta.service_name());
                mp->service->CallMethod(mp->method, cntl.get(), &breq, &bres, nullptr);
                break;
            }
            if (socket->is_overcrowded() &&
                !server->options().ignore_eovercrowded &&
                !mp->ignore_eovercrowded) {
              cntl->SetFailed(
                  EOVERCROWDED, "Connection to %s is overcrowded",
                  butil::endpoint2str(socket->remote_side()).c_str());
              break;
            }
            // Switch to service-specific error.
            non_service_error.release();
            method_status = mp->status;
            if (method_status) {
                int rejected_cc = 0;
                if (!method_status->OnRequested(&rejected_cc, cntl.get())) {
                    cntl->SetFailed(
                        ELIMIT,
                        "Rejected by %s's ConcurrencyLimiter, concurrency=%d",
                        butil::EnsureString(mp->method->full_name()).c_str(), rejected_cc);
                    break;
                }
            }
            svc = mp->service;
            method = const_cast<google::protobuf::MethodDescriptor*>(mp->method);
            accessor.set_method(method);

            if (span) {
                span->ResetServerSpanName(butil::EnsureString(method->full_name()));
            }

            if (!server->AcceptRequest(cntl.get())) {
                break;
            }

            butil::IOBuf req_buf;
            // With checksum_with_attachment the checksum covers the body plus
            // BOTH attachments (host part first, device part second). On the
            // GDR receive path the attachments are in device memory, so they
            // are D2H-copied into this IOBuf and used as the checksum input;
            // on the non-GDR path all attachment bytes are already in host
            // memory inside msg->payload and feed the checksum directly.
            butil::IOBuf device_checksum_part;
#if BRPC_WITH_GDR
            if (!msg->device_payload.empty()) {
                // GDR receive path: the whole payload region is in device
                // memory, so the protobuf body is D2H-copied and BOTH
                // attachments (host part first, then device part) are moved
                // into request_device_attachment() as one region.
                if (!FillReqBufGpu(&req_buf, msg.get(), body_without_attachment_size)) {
                    // GPU -> host copy failed; fail this request instead of
                    // feeding a corrupt/empty buffer to the service.
                    cntl->SetFailed(EREQUEST,
                                    "Fail to copy request from gpu memory");
                    break;
                }
                if (MoveAttachmentsToDeviceGpu(
                        msg.get(), host_attachment_size, device_attachment_size,
                        &cntl->request_device_attachment()) != 0) {
                    cntl->SetFailed(EREQUEST,
                                    "Fail to move request attachments from gpu");
                    break;
                }
                if (meta.checksum_with_attachment() &&
                    !cntl->request_device_attachment().empty()) {
                    // With checksum_with_attachment the sender computed the
                    // checksum over the body plus the host attachment plus
                    // the device attachment (in this order). On the GDR path
                    // BOTH attachment parts are in device memory, so D2H-copy
                    // them into a temporary IOBuf and fold it into the
                    // checksum input below. request_attachment() itself stays
                    // empty on the GDR path (zero copy).
                    if (!policy::CopyGpuBufToIOBuf(
                            &cntl->request_device_attachment(),
                            &device_checksum_part)) {
                        cntl->SetFailed(
                            EREQUEST,
                            "Fail to D2H copy request attachments (size=%zu)"
                            " for checksum",
                            cntl->request_device_attachment().size());
                        break;
                    }
                }
            } else
#endif  // BRPC_WITH_GDR
            {
                // Non-GDR receive path (plain RDMA or TCP): every byte of the
                // payload is already in host memory, including the device
                // attachment a GDR peer may have sent. Cut the protobuf body
                // out and hand BOTH attachments to the user as one host
                // attachment -- never expose device addresses as host bytes.
                // With checksum_with_attachment the checksum covers them all:
                // request_attachment() below therefore feeds the checksum
                // with exactly the same byte range the sender covered.
                msg->payload.cutn(&req_buf, body_without_attachment_size);
                if (!msg->payload.empty()) {
                    cntl->request_attachment().swap(msg->payload);
                }
            }

            ContentType content_type = meta.content_type();
            auto compress_type =
                static_cast<CompressType>(meta.compress_type());
            auto checksum_type =
                static_cast<ChecksumType>(meta.checksum_type());
            messages =
                server->options().rpc_pb_message_factory->Get(*svc, *method);
            // request_attachment() (non-GDR path) or device_checksum_part
            // (GDR path) has already been filled in above, so it's safe to
            // fold it into the checksum now when the client asked us to.
            // Both cover exactly [host attachment][device attachment] in
            // this order, matching the sender's checksum input.
            const butil::IOBuf* checksum_attachment =
                cntl->request_checksum_attachment() ?
                (device_checksum_part.empty() ?
                 &cntl->request_attachment() : &device_checksum_part)
                : nullptr;
            if (!DeserializeRpcMessage(req_buf, *cntl, content_type,
                                       compress_type, checksum_type,
                                       messages->Request(),
                                       checksum_attachment)) {
                cntl->SetFailed(
                    EREQUEST,
                    "Fail to parse request=%s, ContentType=%s, "
                    "CompressType=%s, ChecksumType=%s, request_size=%d",
                    butil::EnsureString(messages->Request()->GetDescriptor()->full_name()).c_str(),
                    ContentTypeToCStr(content_type),
                    CompressTypeToCStr(compress_type),
                    ChecksumTypeToCStr(checksum_type), req_size);
                break;
            }
            req_buf.clear();
        }

        // `socket' will be held until response has been sent
        google::protobuf::Closure* done = ::brpc::NewCallback<
            int64_t, Controller*, RpcPBMessages*,
            const Server*, MethodStatus*, int64_t, std::shared_ptr<Span>>(
                &SendRpcResponse, meta.correlation_id(),cntl.get(),
                messages, server, method_status, msg->received_us(), span);

        // optional, just release resource ASAP
        msg.reset();

        if (span) {
            span->set_start_callback_us(butil::cpuwide_time_us());
            span->AsParent();
        }
        if (!FLAGS_usercode_in_pthread) {
            return svc->CallMethod(method, cntl.release(), 
                                   messages->Request(),
                                   messages->Response(), done);
        }
        if (BeginRunningUserCode()) {
            svc->CallMethod(method, cntl.release(), 
                            messages->Request(),
                            messages->Response(), done);
            return EndRunningUserCodeInPlace();
        } else {
            return EndRunningCallMethodInPool(
                svc, method, cntl.release(),
                messages->Request(),
                messages->Response(), done);
        }
    } while (false);
    
    // `cntl', `req' and `res' will be deleted inside `SendRpcResponse'
    // `socket' will be held until response has been sent

    SendRpcResponse(meta.correlation_id(),
                    cntl.release(), messages,
                    server, method_status,
                    msg->received_us(), span);
}

bool VerifyRpcRequest(const InputMessageBase* msg_base) {
    const MostCommonMessage* msg =
        static_cast<const MostCommonMessage*>(msg_base);
    const Server* server = static_cast<const Server*>(msg->arg());
    Socket* socket = msg->socket();
    
    RpcMeta request_meta;
    if (!ParsePbFromIOBuf(&request_meta, msg->meta)) {
        LOG(WARNING) << "Fail to parse RpcRequestMeta";
        return false;
    }
    const Authenticator* auth = server->options().auth;
    if (nullptr == auth) {
        // Fast pass (no authentication)
        return true;
    }
    if (auth->VerifyCredential(request_meta.authentication_data(),
                               socket->remote_side(),
                               socket->mutable_auth_context()) == 0) {
        return true;
    }

    // Send `ERPCAUTH' to client.
    RpcMeta response_meta;
    response_meta.set_correlation_id(request_meta.correlation_id());
    response_meta.mutable_response()->set_error_code(ERPCAUTH);
    response_meta.mutable_response()->set_error_text("Fail to authenticate");
    std::string user_error_text = auth->GetUnauthorizedErrorText();
    if (!user_error_text.empty()) {
        response_meta.mutable_response()->mutable_error_text()->append(": ");
        response_meta.mutable_response()->mutable_error_text()->append(user_error_text);
    }
    butil::IOBuf res_buf;
    SerializeRpcHeaderAndMeta(&res_buf, response_meta, 0);
    Socket::WriteOptions opt;
    opt.ignore_eovercrowded = true;
    if (socket->Write(&res_buf, &opt) != 0) {
        PLOG_IF(WARNING, errno != EPIPE) << "Fail to write into " << *socket;
    }

    return false;
}

void ProcessRpcResponse(InputMessageBase* msg_base) {
    const int64_t start_parse_us = butil::cpuwide_time_us();
    DestroyingPtr<MostCommonMessage> msg(static_cast<MostCommonMessage*>(msg_base));
    RpcMeta meta;
    if (!ParsePbFromIOBuf(&meta, msg->meta)) {
        LOG(WARNING) << "Fail to parse from response meta";
        return;
    }

    const bthread_id_t cid = { static_cast<uint64_t>(meta.correlation_id()) };
    Controller* cntl = nullptr;

    StreamId remote_stream_id = meta.has_stream_settings() ? meta.stream_settings().stream_id(): INVALID_STREAM_ID;

    const int rc = bthread_id_lock(cid, (void**)&cntl);
    if (rc != 0) {
        LOG_IF(ERROR, rc != EINVAL && rc != EPERM)
            << "Fail to lock correlation_id=" << cid << ": " << berror(rc);
        if (remote_stream_id != INVALID_STREAM_ID) {
            SendStreamRst(msg->socket(), remote_stream_id);
            const auto & extra_stream_ids = meta.stream_settings().extra_stream_ids();
            for (int i = 0; i < extra_stream_ids.size(); ++i) {
                policy::SendStreamRst(msg->socket(), extra_stream_ids[i]);
            }
        }
        return;
    }

    if (cntl == nullptr || !ControllerPrivateAccessor(cntl)
            .does_response_match_request_socket(cid, msg->socket()->id())) {
        LOG(WARNING) << "correlation_id=" << cid.value
                     << " of the response from " << *msg->socket()
                     << " does not match a request sent over it, drop it";
        CHECK_EQ(0, bthread_id_unlock(cid));
        if (remote_stream_id != INVALID_STREAM_ID) {
            SendStreamRst(msg->socket(), remote_stream_id);
            const auto& extra_stream_ids = meta.stream_settings().extra_stream_ids();
            for (int i = 0; i < extra_stream_ids.size(); ++i) {
                SendStreamRst(msg->socket(), extra_stream_ids[i]);
            }
        }
        return;
    }

    ControllerPrivateAccessor accessor(cntl);
    if (remote_stream_id != INVALID_STREAM_ID) {
        accessor.set_remote_stream_settings(
                new StreamSettings(meta.stream_settings()));
    }

    if (!meta.user_fields().empty()) {
        for (const auto& it : meta.user_fields()) {
            (*cntl->response_user_fields())[it.first] = it.second;
        }
    }

    cntl->set_rpc_received_us(msg->received_us());
    if (auto span = accessor.span()) {
        span->set_base_real_us(msg->base_real_us());
        span->set_received_us(msg->received_us());
        span->set_response_size(msg->meta.size() + msg->payload.size() + 12);
        span->set_start_parse_us(start_parse_us);
    }
    const RpcResponseMeta &response_meta = meta.response();
    const int saved_error = cntl->ErrorCode();
    do {
        if (response_meta.error_code() != 0) {
            // If error_code is unset, default is 0 = success.
            cntl->SetFailed(response_meta.error_code(), 
                                  "%s", response_meta.error_text().c_str());
            break;
        } 
        // Parse response message iff error code from meta is 0
        butil::IOBuf res_buf;
        // GDR: the payload region (body + attachments) lives in
        // msg->device_payload (GpuBuf), not in msg->payload (IOBuf).
        const int res_size = static_cast<int>(
#if BRPC_WITH_GDR
                msg->device_payload.empty() ? msg->payload.length()
                                            : msg->device_payload.size());
#else
                msg->payload.length());
#endif  // BRPC_WITH_GDR
        butil::IOBuf* res_buf_ptr = &msg->payload;
        // With checksum_with_attachment the checksum covers the body plus
        // BOTH attachments (host part first, device part second). On the GDR
        // receive path the attachments are in device memory, so they are
        // D2H-copied into this IOBuf and used as the checksum input; on the
        // non-GDR path all attachment bytes are already in host memory inside
        // msg->payload and feed the checksum directly.
        butil::IOBuf device_checksum_part;
#if BRPC_WITH_GDR
        if (!msg->device_payload.empty()) {
            if (!FillResBufGpu(&res_buf, msg.get(), meta, &res_buf_ptr, cntl)) {
                break;
            }
            // Move ALL remaining bytes (host attachment first, then the
            // device attachment) into response_device_attachment(): on the
            // GDR receive path both parts are still in device memory, so
            // nothing is split out and response_attachment() stays empty.
            // A mismatch is a frame boundary violation.
            const size_t host_att = meta.has_attachment_size()
                    ? (size_t)meta.attachment_size() : 0;
            const size_t dev_att = meta.has_device_attachment_size()
                    ? (size_t)meta.device_attachment_size() : 0;
            if (MoveAttachmentsToDeviceGpu(
                    msg.get(), host_att, dev_att,
                    &cntl->response_device_attachment()) != 0) {
                cntl->SetFailed(ERESPONSE,
                                "Fail to move response attachments from gpu");
                break;
            }
            if (meta.checksum_with_attachment() &&
                !cntl->response_device_attachment().empty()) {
                // With checksum_with_attachment the sender computed the
                // checksum over the body plus the host attachment plus the
                // device attachment (in this order). On the GDR path BOTH
                // attachment parts are in device memory, so D2H-copy them
                // into a temporary IOBuf and fold it into the checksum input
                // below. response_attachment() itself stays empty on the GDR
                // path (zero copy).
                if (!policy::CopyGpuBufToIOBuf(
                        &cntl->response_device_attachment(),
                        &device_checksum_part)) {
                    cntl->SetFailed(
                        ERESPONSE,
                        "Fail to D2H copy response attachments (size=%zu)"
                        " for checksum",
                        cntl->response_device_attachment().size());
                    break;
                }
            }
        } else
#endif  // BRPC_WITH_GDR
        {
            // A peer that has a device attachment always announces it in
            // device_attachment_size, even when this end is not GDR-capable.
            // Validate both sizes and hand BOTH attachments to the user as
            // one host attachment: on a non-GDR connection (plain RDMA or
            // TCP) the device bytes are already in host memory, so no copy is
            // needed -- but they must never be exposed as a device address.
            int body_without_attachment_size = 0;
            size_t host_attachment_size = 0;
            size_t device_attachment_size = 0;
            const char* split_err = nullptr;
            if (!SplitPayloadSizes(meta, res_size, &body_without_attachment_size,
                                   &host_attachment_size,
                                   &device_attachment_size, &split_err)) {
                cntl->SetFailed(ERESPONSE,
                                "%s (response_size=%d attachment_size=%d"
                                " device_attachment_size=%d)",
                                split_err, res_size, meta.attachment_size(),
                                meta.device_attachment_size());
                break;
            }
            if (host_attachment_size + device_attachment_size > 0) {
                msg->payload.cutn(&res_buf, body_without_attachment_size);
                res_buf_ptr = &res_buf;
                // With checksum_with_attachment the checksum covers the host
                // part and the device part (in this order); both are already
                // in host memory here, so response_attachment() below feeds
                // the checksum with exactly the sender's byte range.
                cntl->response_attachment().swap(msg->payload);
            }
        }

        ContentType content_type = meta.content_type();
        auto compress_type = (CompressType)meta.compress_type();
        auto checksum_type = (ChecksumType)meta.checksum_type();
        cntl->set_response_content_type(content_type);
        cntl->set_response_compress_type(compress_type);
        cntl->set_response_checksum_type(checksum_type);
        cntl->set_response_checksum_attachment(meta.checksum_with_attachment());
        accessor.set_checksum_value(meta.checksum_value());
        if (cntl->response()) {
            // response_attachment() (non-GDR path) or device_checksum_part
            // (GDR path) has already been filled in above, so it's safe to
            // fold it into the checksum now when the server told us to.
            // Both cover exactly [host attachment][device attachment] in
            // this order, matching the sender's checksum input.
            const butil::IOBuf* checksum_attachment =
                cntl->response_checksum_attachment() ?
                (device_checksum_part.empty() ?
                 &cntl->response_attachment() : &device_checksum_part)
                : nullptr;
            if (cntl->response()->GetDescriptor() == SerializedResponse::descriptor()) {
                // res_buf_ptr is not used afterwards; transfer its BlockRefs directly.
                ((SerializedResponse*)cntl->response())->
                    serialized_data().append(res_buf_ptr->movable());
            } else if (!DeserializeRpcMessage(*res_buf_ptr, *cntl, content_type,
                                              compress_type, checksum_type,
                                              cntl->response(),
                                              checksum_attachment)) {
                cntl->SetFailed(
                    EREQUEST,
                    "Fail to parse response=%s, ContentType=%s, "
                    "CompressType=%s, ChecksumType=%s, request_size=%d",
                    butil::EnsureString(cntl->response()->GetDescriptor()->full_name()).c_str(),
                    ContentTypeToCStr(content_type),
                    CompressTypeToCStr(compress_type),
                    ChecksumTypeToCStr(checksum_type), res_size);
            }
        } // else silently ignore the response.
    } while (0);
    // Unlocks correlation_id inside. Revert controller's
    // error code if it version check of `cid' fails
    msg.reset();  // optional, just release resource ASAP
    accessor.OnResponse(cid, saved_error);
}

void SerializeRpcRequest(butil::IOBuf* request_buf, Controller* cntl,
                         const google::protobuf::Message* request) {
    // Check sanity of request.
    if (nullptr == request) {
        return cntl->SetFailed(EREQUEST, "`request' is NULL");
    }
    if (request->GetDescriptor() == SerializedRequest::descriptor()) {
        request_buf->append(((SerializedRequest*)request)->serialized_data());
        return;
    }
    if (!request->IsInitialized()) {
        return cntl->SetFailed(EREQUEST, "Missing required fields in request: %s",
                               request->InitializationErrorString().c_str());
    }

    ContentType content_type = cntl->request_content_type();
    CompressType compress_type = cntl->request_compress_type();
    ChecksumType checksum_type = cntl->request_checksum_type();
    const butil::IOBuf* checksum_attachment = nullptr;
    // With checksum_with_attachment the checksum covers the body plus the
    // host attachment and then the device attachment (in this order), so the
    // device bytes must be D2H-copied here and folded into the checksum
    // input. The copy exists only for the checksum; the frame still sends the
    // device attachment zero-copy from device memory.
    butil::IOBuf device_checksum_part;
    if (cntl->request_checksum_attachment()) {
        // Progressive reading (HTTP-only feature) hands the attachment to
        // the user piece by piece as it arrives, so there's no single,
        // complete IOBuf to fold into the checksum here. baidu_std (this
        // protocol) never sets FLAGS_READ_PROGRESSIVELY itself, but guard
        // against a Controller that's reused/misconfigured across protocols.
        if (!cntl->is_response_read_progressively()) {
            checksum_attachment = &cntl->request_attachment();
#if BRPC_WITH_GDR
            if (!cntl->request_device_attachment().empty()) {
                // Checksum order: host attachment first, device attachment
                // second (same order the receiver folds them).
                device_checksum_part.append(cntl->request_attachment());
                if (!policy::CopyGpuBufToIOBuf(
                        &cntl->request_device_attachment(),
                        &device_checksum_part)) {
                    return cntl->SetFailed(
                        EREQUEST,
                        "Fail to D2H copy the request device attachment "
                        "(size=%zu) for checksum",
                        cntl->request_device_attachment().size());
                }
                checksum_attachment = &device_checksum_part;
            }
#endif  // BRPC_WITH_GDR
        }
    }
    if (!SerializeRpcMessage(*request, *cntl, content_type, compress_type,
                             checksum_type, request_buf, checksum_attachment)) {
        return cntl->SetFailed(
            EREQUEST,
            "Fail to compress request=%s, "
            "ContentType=%s, CompressType=%s, ChecksumType=%s",
            butil::EnsureString(request->GetDescriptor()->full_name()).c_str(),
            ContentTypeToCStr(content_type), CompressTypeToCStr(compress_type),
            ChecksumTypeToCStr(checksum_type));
    }
}

void PackRpcRequest(butil::IOBuf* req_buf,
                    SocketMessage**,
                    uint64_t correlation_id,
                    const google::protobuf::MethodDescriptor* method,
                    Controller* cntl,
                    const butil::IOBuf& request_body,
                    const Authenticator* auth) {
    RpcMeta meta;
    if (auth && auth->GenerateCredential(
            meta.mutable_authentication_data()) != 0) {
        return cntl->SetFailed(EREQUEST, "Fail to generate credential");
    }

    ControllerPrivateAccessor accessor(cntl);
    RpcRequestMeta* request_meta = meta.mutable_request();
    if (method) {
        request_meta->set_service_name(FLAGS_baidu_protocol_use_fullname ?
                                       method->service()->full_name() :
                                       method->service()->name());
        request_meta->set_method_name(method->name());
        meta.set_compress_type(cntl->request_compress_type());
        meta.set_checksum_type(cntl->request_checksum_type());
        meta.set_checksum_value(accessor.checksum_value());
        if (cntl->request_checksum_attachment()) {
            meta.set_checksum_with_attachment(true);
        }
    } else if (nullptr != cntl->sampled_request()) {
        // Replaying. Keep service-name as the one seen by server.
        request_meta->set_service_name(cntl->sampled_request()->meta.service_name());
        request_meta->set_method_name(cntl->sampled_request()->meta.method_name());
        meta.set_compress_type(cntl->sampled_request()->meta.has_compress_type() ?
                               cntl->sampled_request()->meta.compress_type() :
                               cntl->request_compress_type());
    } else {
        return cntl->SetFailed(ENOMETHOD, "%s.method is NULL", __func__ );
    }
    if (cntl->has_log_id()) {
        request_meta->set_log_id(cntl->log_id());
    }
    if (!cntl->request_id().empty()) {
        request_meta->set_request_id(cntl->request_id());
    }
    meta.set_correlation_id(correlation_id);
    StreamIds request_stream_ids = accessor.request_streams();
    if (!request_stream_ids.empty()) {
        StreamSettings* stream_settings = meta.mutable_stream_settings();
        StreamId request_stream_id = request_stream_ids[0];
        StreamUniquePtr ptr;
        if (Stream::Address(request_stream_id, &ptr) != 0) {
            return cntl->SetFailed(EREQUEST, "Stream=%" PRIu64 " was closed",
                                   request_stream_id);
        }
        Stream* s = ptr.get();
        s->FillSettings(stream_settings);
        for (size_t i = 1; i < request_stream_ids.size(); ++i) {
            stream_settings->mutable_extra_stream_ids()->Add(request_stream_ids[i]);
        }
    }

    if (cntl->has_request_user_fields() && !cntl->request_user_fields()->empty()) {
        ::google::protobuf::Map<std::string, std::string>& user_fields
            = *meta.mutable_user_fields();
        user_fields.insert(cntl->request_user_fields()->begin(),
                           cntl->request_user_fields()->end());
    }

    // Don't use res->ByteSize() since it may be compressed
    const size_t req_size = request_body.length();
    size_t attached_size = cntl->request_attachment().length();
    if (attached_size) {
        meta.set_attachment_size(attached_size);
    }
#if BRPC_WITH_GDR
    // The device attachment is sent after the host attachment, so it is part
    // of the same body_size accounting (device_attachment_size counts bytes
    // inside body_size, after attachment_size host bytes).
    const size_t device_attached_size =
            cntl->request_device_attachment().size();
    if (device_attached_size) {
        meta.set_device_attachment_size(device_attached_size);
    }
#endif  // BRPC_WITH_GDR

    if (FLAGS_baidu_std_protocol_deliver_timeout_ms) {
        if (accessor.real_timeout_ms() > 0) {
            request_meta->set_timeout_ms(accessor.real_timeout_ms());
        }
    }
    meta.set_content_type(cntl->request_content_type());

    if (auto span = accessor.span()) {
        request_meta->set_trace_id(span->trace_id());
        request_meta->set_span_id(span->span_id());
        request_meta->set_parent_span_id(span->parent_span_id());
    }

#if BRPC_WITH_GDR
    SerializeRpcHeaderAndMeta(req_buf, meta,
                              req_size + attached_size + device_attached_size);
#else
    SerializeRpcHeaderAndMeta(req_buf, meta, req_size + attached_size);
#endif  // BRPC_WITH_GDR
    req_buf->append(request_body);
    if (attached_size) {
        req_buf->append(cntl->request_attachment());
    }
}

const char* ContentTypeToCStr(ContentType content_type) {
    switch (content_type) {
    case CONTENT_TYPE_PB:
        return "pb";
    case CONTENT_TYPE_JSON:
        return "json";
    case CONTENT_TYPE_PROTO_JSON:
        return "proto-json";
    case CONTENT_TYPE_PROTO_TEXT:
        return "proto-text";
    default:
        return "unknown";
    }
}

}  // namespace policy
} // namespace brpc
