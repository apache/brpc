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


#include <google/protobuf/descriptor.h>             // MethodDescriptor
#include <google/protobuf/text_format.h>
#include <gflags/gflags.h>
#include <string>

#include "brpc/policy/http_rpc_protocol.h"

#include "butil/string_printf.h"
#include "butil/string_splitter.h"                  // StringMultiSplitter
#include "butil/strings/string_number_conversions.h"
#include "butil/strings/string_util.h"
#include "butil/sys_byteorder.h"
#include "butil/time.h"
#include "butil/unique_ptr.h"                       // std::unique_ptr

#include "json2pb/pb_to_json.h"                     // ProtoMessageToJson
#include "json2pb/json_to_pb.h"                     // JsonToProtoMessage
#include "brpc/compress.h"
#include "brpc/errno.pb.h"                          // ENOSERVICE, ENOMETHOD
#include "brpc/controller.h"                        // Controller
#include "brpc/server.h"                            // Server
#include "brpc/details/server_private_accessor.h"
#include "brpc/span.h"
#include "brpc/socket.h"                            // Socket
#include "brpc/rpc_dump.h"                          // SampledRequest
#include "brpc/http_status_code.h"                  // HTTP_STATUS_*
#include "brpc/details/controller_private_accessor.h"
#include "brpc/builtin/index_service.h"             // IndexService
#include "brpc/policy/gzip_compress.h"
#include "brpc/policy/http2_rpc_protocol.h"
#include "brpc/details/usercode_backup_pool.h"
#include "brpc/grpc.h"

extern "C" {
void bthread_assign_data(void* data);
}

namespace brpc {

int is_failed_after_queries(const http_parser* parser);
int is_failed_after_http_version(const http_parser* parser);
DECLARE_bool(http_verbose);
DECLARE_int32(http_verbose_max_body_length);
// Defined in grpc.cpp
int64_t ConvertGrpcTimeoutToUS(const std::string* grpc_timeout);

namespace policy {

DEFINE_int32(http_max_error_length, 2048, "Max printed length of a http error");

DEFINE_int32(http_body_compress_threshold, 512, "Not compress http body when "
             "it's less than so many bytes.");

DEFINE_string(http_header_of_user_ip, "", "http requests sent by proxies may "
              "set the client ip in http headers. When this flag is non-empty, "
              "brpc will read ip:port from the specified header for "
              "authorization and set Controller::remote_side(). Currently, "
              "support IPv4 address only.");

DEFINE_bool(pb_enum_as_number, false,
            "[Not recommended] Convert enums in "
            "protobuf to json as numbers, affecting both client-side and "
            "server-side");

DEFINE_string(request_id_header, "x-request-id", "The http header to mark a session");

DEFINE_bool(use_http_error_code, false, "Whether set the x-bd-error-code header "
                                        "of http response to brpc error code");

DEFINE_bool(http_allow_empty_path_segments, false,
            "Dispatch http paths containing empty segments (consecutive "
            "slashes) as if the empty segments were absent. RFC 3986 treats "
            "//foo and /foo as distinct paths, so accepting both lets a "
            "request slip past a front proxy that only matches the collapsed "
            "form. Turn this on to restore the old lenient behavior.");

// Read user address from the header specified by -http_header_of_user_ip
static bool GetUserAddressFromHeaderImpl(const HttpHeader& headers,
                                         butil::EndPoint* user_addr) {
    const std::string* user_addr_str =
        headers.GetHeader(FLAGS_http_header_of_user_ip);
    if (user_addr_str == nullptr) {
        return false;
    }
    //TODO add protocols other than IPv4 supports.
    if (user_addr_str->find(':') == std::string::npos) {
        if (butil::str2ip(user_addr_str->c_str(), &user_addr->ip) != 0) {
            LOG(WARNING) << "Fail to parse ip from " << *user_addr_str;
            return false;
        }
        user_addr->port = 0;
    } else {
        if (butil::str2endpoint(user_addr_str->c_str(), user_addr) != 0) {
            LOG(WARNING) << "Fail to parse ip:port from " << *user_addr_str;
            return false;
        }
    }
    return true;
}

inline bool GetUserAddressFromHeader(const HttpHeader& headers,
                                     butil::EndPoint* user_addr) {
    if (FLAGS_http_header_of_user_ip.empty()) {
        return false;
    }
    return GetUserAddressFromHeaderImpl(headers, user_addr);
}

CommonStrings::CommonStrings()
    : ACCEPT("accept")
    , DEFAULT_ACCEPT("*/*")
    , USER_AGENT("user-agent")
    , DEFAULT_USER_AGENT("brpc/1.0 curl/7.0")
    , CONTENT_TYPE("content-type")
    , CONTENT_TYPE_TEXT("text/plain")
    , CONTENT_TYPE_JSON("application/json")
    , CONTENT_TYPE_PROTO("application/proto")
    , CONTENT_TYPE_SPRING_PROTO("application/x-protobuf")
    , ERROR_CODE("x-bd-error-code")
    , AUTHORIZATION("authorization")
    , ACCEPT_ENCODING("accept-encoding")
    , CONTENT_ENCODING("content-encoding")
    , CONTENT_LENGTH("content_length")
    , EXPECT("expect")
    , CONTINUE_100("100-continue")
    , GZIP("gzip")
    , CONNECTION("connection")
    , KEEP_ALIVE("keep-alive")
    , CLOSE("close")
    , LOG_ID("log-id")
    , DEFAULT_METHOD("default_method")
    , NO_METHOD("no_method")
    , H2_SCHEME(":scheme")
    , H2_SCHEME_HTTP("http")
    , H2_SCHEME_HTTPS("https")
    , H2_AUTHORITY(":authority")
    , H2_PATH(":path")
    , H2_STATUS(":status")
    , STATUS_200("200")
    , H2_METHOD(":method")
    , METHOD_GET("GET")
    , METHOD_POST("POST")
    , TE("te")
    , TRAILERS("trailers")
    , GRPC_ENCODING("grpc-encoding")
    , GRPC_ACCEPT_ENCODING("grpc-accept-encoding")
    , GRPC_ACCEPT_ENCODING_VALUE("identity,gzip")
    , GRPC_STATUS("grpc-status")
    , GRPC_MESSAGE("grpc-message")
    , GRPC_TIMEOUT("grpc-timeout")
    , DEFAULT_PATH("/")
{}

static CommonStrings* common = nullptr;
static pthread_once_t g_common_strings_once = PTHREAD_ONCE_INIT;
static void CreateCommonStrings() {
    common = new CommonStrings;
}
// Called in global.cpp
int InitCommonStrings() {
    return pthread_once(&g_common_strings_once, CreateCommonStrings);
}
static const int ALLOW_UNUSED force_creation_of_common = InitCommonStrings();
const CommonStrings* get_common_strings() { return common; }

HttpContentType ParseContentType(butil::StringPiece ct, bool* is_grpc_ct) {
    // According to http://www.w3.org/Protocols/rfc2616/rfc2616-sec3.html#sec3.7
    //   media-type  = type "/" subtype *( ";" parameter )
    //   type        = token
    //   subtype     = token

    const butil::StringPiece prefix = "application/";
    if (!ct.starts_with(prefix)) {
        return HTTP_CONTENT_OTHERS;
    }
    ct.remove_prefix(prefix.size());

    if (ct.starts_with("grpc")) {
        if (ct.size() == (size_t)4 || ct[4] == ';') {
            if (is_grpc_ct) {
                *is_grpc_ct = true;
            }
            // assume that the default content type for grpc is proto.
            return HTTP_CONTENT_PROTO;
        } else if (ct[4] == '+') {
            ct.remove_prefix(5);
            if (is_grpc_ct) {
                *is_grpc_ct = true;
            }
        }
        // else don't change ct. Note that "grpcfoo" is a valid but non-grpc
        // content-type in the sense of format.
    }

    HttpContentType type = HTTP_CONTENT_OTHERS;
    if (ct.starts_with("json")) {
        type = HTTP_CONTENT_JSON;
        ct.remove_prefix(4);
    } else if (ct.starts_with("proto-json")) {
        type = HTTP_CONTENT_PROTO_JSON;
        ct.remove_prefix(10);
    } else if (ct.starts_with("proto-text")) {
        type = HTTP_CONTENT_PROTO_TEXT;
        ct.remove_prefix(10);
    } else if (ct.starts_with("proto")) {
        type = HTTP_CONTENT_PROTO;
        ct.remove_prefix(5);
    } else if (ct.starts_with("x-protobuf")) {
        type = HTTP_CONTENT_PROTO;
        ct.remove_prefix(10);
    } else {
        return HTTP_CONTENT_OTHERS;
    }
    return (ct.empty() || ct.front() == ';') ? type : HTTP_CONTENT_OTHERS;
}

static void PrintMessage(const butil::IOBuf& inbuf,
                         bool request_or_response,
                         bool has_content) {
    butil::IOBuf buf1 = inbuf;
    butil::IOBuf buf2;
    char str[48];
    if (request_or_response) {
        snprintf(str, sizeof(str), "[ HTTP REQUEST @%s ]", butil::my_ip_cstr());
    } else {
        snprintf(str, sizeof(str), "[ HTTP RESPONSE @%s ]", butil::my_ip_cstr());
    }
    buf2.append(str);
    size_t last_size;
    do {
        buf2.append("\r\n> ");
        last_size = buf2.size();
    } while (buf1.cut_until(&buf2, "\r\n") == 0);
    if (buf2.size() == last_size) {
        buf2.pop_back(2);  // remove "> "
    }
    if (!has_content) {
        LOG(INFO) << '\n' << buf2 << buf1;
    } else {
        LOG(INFO) << '\n' << buf2 << butil::ToPrintableString(buf1, FLAGS_http_verbose_max_body_length);
    }
}

static void AddGrpcPrefix(butil::IOBuf* body, bool compressed) {
    char buf[5];
    buf[0] = (compressed ? 1 : 0);
    *(uint32_t*)(buf + 1) = butil::HostToNet32(body->size());
    butil::IOBuf tmp_buf;
    tmp_buf.append(buf, sizeof(buf));
    tmp_buf.append(butil::IOBuf::Movable(*body));
    body->swap(tmp_buf);
}

static bool RemoveGrpcPrefix(butil::IOBuf* body, bool* compressed) {
    if (body->empty()) {
        *compressed = false;
        return true;
    }
    const size_t sz = body->size();
    if (sz < (size_t)5) {
        return false;
    }
    char buf[5];
    body->cutn(buf, sizeof(buf));
    *compressed = buf[0];
    const size_t message_length = butil::NetToHost32(*(uint32_t*)(buf + 1));
    return (message_length + 5 == sz);
}

static bool JsonToProtoMessage(const butil::IOBuf& body,
                               google::protobuf::Message* message,
                               Controller* cntl, int error_code) {
    butil::IOBufAsZeroCopyInputStream wrapper(body);
    json2pb::Json2PbOptions options;
    options.base64_to_bytes = cntl->has_pb_bytes_to_base64();
    options.array_to_single_repeated = cntl->has_pb_single_repeated_to_array();
    std::string error;
    bool ok = json2pb::JsonToProtoMessage(&wrapper, message, options, &error);
    if (!ok) {
        cntl->SetFailed(error_code, "Fail to parse http json body as %s: %s",
                        butil::EnsureString(message->GetDescriptor()->full_name()).c_str(),
                        error.c_str());
    }
    return ok;
}

static bool ProtoMessageToJson(const google::protobuf::Message& message,
                               butil::IOBufAsZeroCopyOutputStream* wrapper,
                               Controller* cntl, int error_code) {
    json2pb::Pb2JsonOptions options;
    options.bytes_to_base64 = cntl->has_pb_bytes_to_base64();
    options.jsonify_empty_array = cntl->has_pb_jsonify_empty_array();
    options.always_print_primitive_fields = cntl->has_always_print_primitive_fields();
    options.single_repeated_to_array = cntl->has_pb_single_repeated_to_array();
    options.enum_option = FLAGS_pb_enum_as_number
                          ? json2pb::OUTPUT_ENUM_BY_NUMBER
                          : json2pb::OUTPUT_ENUM_BY_NAME;
    std::string error;
    bool ok = json2pb::ProtoMessageToJson(message, wrapper, options, &error);
    if (!ok) {
        cntl->SetFailed(error_code, "Fail to convert %s to json: %s",
                        butil::EnsureString(message.GetDescriptor()->full_name()).c_str(),
                        error.c_str());
    }
    return ok;
}

static bool ProtoJsonToProtoMessage(const butil::IOBuf& body,
                                    google::protobuf::Message* message,
                                    Controller* cntl, int error_code) {
    json2pb::ProtoJson2PbOptions options;
    options.ignore_unknown_fields = true;
    butil::IOBufAsZeroCopyInputStream wrapper(body);
    std::string error;
    bool ok = json2pb::ProtoJsonToProtoMessage(&wrapper, message, options, &error);
    if (!ok) {
        cntl->SetFailed(error_code, "Fail to parse http proto-json body as %s: %s",
                        butil::EnsureString(message->GetDescriptor()->full_name()).c_str(),
                        error.c_str());
    }
    return ok;
}

static bool ProtoMessageToProtoJson(const google::protobuf::Message& message,
                                    butil::IOBufAsZeroCopyOutputStream* wrapper,
                                    Controller* cntl, int error_code) {
    json2pb::Pb2ProtoJsonOptions options;
    AlwaysPrintPrimitiveFields(options) = cntl->has_always_print_primitive_fields();
    options.always_print_enums_as_ints = FLAGS_pb_enum_as_number;
    std::string error;
    bool ok = json2pb::ProtoMessageToProtoJson(message, wrapper, options, &error);
    if (!ok) {
        cntl->SetFailed(error_code, "Fail to convert %s to proto-json: %s",
                        butil::EnsureString(message.GetDescriptor()->full_name()).c_str(), error.c_str());
    }
    return ok;
}

void ProcessHttpResponse(InputMessageBase* msg) {
    const int64_t start_parse_us = butil::cpuwide_time_us();
    DestroyingPtr<HttpContext> imsg_guard(static_cast<HttpContext*>(msg));
    Socket* socket = imsg_guard->socket();
    uint64_t cid_value;
    const bool is_http2 = imsg_guard->header().is_http2();
    if (is_http2) {
        H2StreamContext* h2_sctx = static_cast<H2StreamContext*>(msg);
        cid_value = h2_sctx->correlation_id();
    } else {
        cid_value = socket->correlation_id();
    }
    if (cid_value == 0) {
        LOG(WARNING) << "Fail to find correlation_id from " << *socket;
        return;
    }
    const bthread_id_t cid = { cid_value };
    Controller* cntl = nullptr;
    const int rc = bthread_id_lock(cid, (void**)&cntl);
    if (rc != 0) {
        LOG_IF(ERROR, rc != EINVAL && rc != EPERM)
            << "Fail to lock correlation_id=" << cid << ": " << berror(rc);
        return;
    }

    ControllerPrivateAccessor accessor(cntl);

    if (auto span = accessor.span()) {
        span->set_base_real_us(msg->base_real_us());
        span->set_received_us(msg->received_us());
        // TODO: changing when imsg_guard->read_body_progressively() is true
        span->set_response_size(imsg_guard->parsed_length());
        span->set_start_parse_us(start_parse_us);
    }

    HttpHeader* res_header = &cntl->http_response();
    res_header->Swap(imsg_guard->header());
    butil::IOBuf& res_body = imsg_guard->body();
    CHECK(cntl->response_attachment().empty());
    const int saved_error = cntl->ErrorCode();

    bool is_grpc_ct = false;
    const HttpContentType content_type =
        ParseContentType(res_header->content_type(), &is_grpc_ct);
    const bool is_grpc = (is_http2 && is_grpc_ct);
    bool grpc_compressed = false;  // only valid when is_grpc is true.
    
    do {
        if (!is_http2) {
            // If header has "Connection: close", close the connection.
            const std::string* conn_cmd = res_header->GetHeader(common->CONNECTION);
            if (conn_cmd != nullptr && 0 == strcasecmp(conn_cmd->c_str(), "close")) {
                // Server asked to close the connection.
                if (imsg_guard->read_body_progressively()) {
                    // Close the socket when reading completes.
                    socket->read_will_be_progressive(CONNECTION_TYPE_SHORT);
                } else {
                    socket->SetFailed();
                }
            }
        } else if (is_grpc) {
            if (!RemoveGrpcPrefix(&res_body, &grpc_compressed)) {
                cntl->SetFailed(ERESPONSE, "Invalid gRPC response");
                break;
            }
            const std::string* grpc_status = res_header->GetHeader(common->GRPC_STATUS);
            if (grpc_status) {
                int code = 0;
                bool valid = !grpc_status->empty();
                for (char c : *grpc_status) {
                    if (c < '0' || c > '9') {
                        valid = false;
                        break;
                    }
                }
                if (!valid || !butil::StringToInt(*grpc_status, &code)) {
                    cntl->SetFailed(ERESPONSE, "Invalid grpc-status header");
                    break;
                }
                const GrpcStatus status =
                    code >= GRPC_OK && code < GRPC_MAX
                        ? static_cast<GrpcStatus>(code)
                        : GRPC_UNKNOWN;
                if (status != GRPC_OK) {
                    const std::string* grpc_message =
                        res_header->GetHeader(common->GRPC_MESSAGE);
                    if (grpc_message) {
                        std::string message_decoded;
                        PercentDecode(*grpc_message, &message_decoded);
                        cntl->SetFailed(GrpcStatusToErrorCode(status), "%s",
                                        message_decoded.c_str());
                    } else {
                        cntl->SetFailed(GrpcStatusToErrorCode(status), "%s",
                                        GrpcStatusToString(status));
                    }
                    break;
                }
            }
        }

        if (imsg_guard->read_body_progressively()) {
            // Set RPA if needed
            accessor.set_readable_progressive_attachment(
                imsg_guard.get(), imsg_guard->socket_id());
            const int sc = res_header->status_code();
            if (sc < 200 || sc >= 300) {
                // Even if the body is for streaming purpose, a non-OK status
                // code indicates that the body is probably the error text
                // which is helpful for debugging.
                // content may be binary data, so the size limit is a must.
                std::string body_str;
                res_body.copy_to(
                    &body_str, std::min((int)res_body.size(),
                                        FLAGS_http_max_error_length));
                const H2StreamContext* h2_sctx =
                    is_http2 ? static_cast<const H2StreamContext*>(imsg_guard.get()) : nullptr;
                if (h2_sctx != nullptr && h2_sctx->rst_received()) {
                    cntl->SetFailed(EHTTP,
                                    "HTTP/%d.%d %d %s (stream_id=%d terminated by RST_STREAM: %s[0x%x]): %.*s",
                                    res_header->major_version(),
                                    res_header->minor_version(),
                                    static_cast<int>(res_header->status_code()),
                                    res_header->reason_phrase(),
                                    h2_sctx->stream_id(),
                                    H2ErrorToString(h2_sctx->rst_error()),
                                    static_cast<unsigned int>(h2_sctx->rst_error()),
                                    (int)body_str.size(), body_str.c_str());
                } else {
                    cntl->SetFailed(EHTTP, "HTTP/%d.%d %d %s: %.*s",
                                    res_header->major_version(),
                                    res_header->minor_version(),
                                    static_cast<int>(res_header->status_code()),
                                    res_header->reason_phrase(),
                                    (int)body_str.size(), body_str.c_str());
                }
            } else if (cntl->response() != nullptr &&
                       cntl->response()->GetDescriptor()->field_count() != 0) {
                cntl->SetFailed(ERESPONSE, "A protobuf response can't be parsed"
                                " from progressively-read HTTP body");
            }
            break;
        }
        
        // Fail RPC if status code is an error in http sense.
        // ErrorCode of RPC is unified to EHTTP.
        const int sc = res_header->status_code();
        if (sc < 200 || sc >= 300) {
            std::string err = butil::string_printf(
                    "HTTP/%d.%d %d %s",
                    res_header->major_version(),
                    res_header->minor_version(),
                    static_cast<int>(res_header->status_code()),
                    res_header->reason_phrase());
            if (is_http2) {
                const H2StreamContext* h2_sctx =
                    static_cast<const H2StreamContext*>(imsg_guard.get());
                if (h2_sctx->rst_received()) {
                    butil::string_appendf(
                        &err, " (stream_id=%d terminated by RST_STREAM: %s[0x%x])",
                        h2_sctx->stream_id(),
                        H2ErrorToString(h2_sctx->rst_error()),
                        static_cast<unsigned int>(h2_sctx->rst_error()));
                }
            }
            if (!res_body.empty()) {
                // Use content as error text if it's present. Notice that
                // content may be binary data, so the size limit is a must.
                err.append(": ");
                res_body.append_to(
                    &err, std::min((int)res_body.size(),
                                        FLAGS_http_max_error_length));
            }
            // If server return brpc error code by x-bd-error-code,
            // set the returned error code to controller. Otherwise,
            // set EHTTP to controller uniformly.
            const std::string* error_code_ptr = res_header->GetHeader(common->ERROR_CODE);
            int error_code = error_code_ptr ? strtol(error_code_ptr->data(), nullptr, 10) : 0;
            if (FLAGS_use_http_error_code && error_code != 0) {
                cntl->SetFailed(error_code, "%s", err.c_str());
            } else {
                cntl->SetFailed(EHTTP, "%s", err.c_str());
            }
            if (cntl->response() == nullptr ||
                cntl->response()->GetDescriptor()->field_count() == 0) {
                // A http call. Http users may need the body(containing a html,
                // json etc) even if the http call was failed. This is different
                // from protobuf services where responses are undefined when RPC
                // was failed.
                cntl->response_attachment().swap(res_body);
            }
            break;
        }
        if (cntl->response() == nullptr ||
            cntl->response()->GetDescriptor()->field_count() == 0) {
            // a http call, content is the "real response".
            cntl->response_attachment().swap(res_body);
            break;
        }

        const std::string* encoding = nullptr;
        if (is_grpc) {
            if (grpc_compressed) {
                encoding = res_header->GetHeader(common->GRPC_ENCODING);
                if (encoding == nullptr) {
                    cntl->SetFailed(ERESPONSE, "Fail to find header `grpc-encoding' "
                                               "in compressed gRPC response");
                    break;
                }
            }
        } else {
            encoding = res_header->GetHeader(common->CONTENT_ENCODING);
        }
        if (encoding != nullptr && *encoding == common->GZIP) {
            TRACEPRINTF("Decompressing response=%lu",
                        (unsigned long)res_body.size());
            butil::IOBuf uncompressed;
            if (!policy::GzipDecompress(res_body, &uncompressed)) {
                cntl->SetFailed(ERESPONSE, "Fail to un-gzip response body");
                break;
            }
            res_body.swap(uncompressed);
        }
        if (content_type == HTTP_CONTENT_PROTO) {
            if (!ParsePbFromIOBuf(cntl->response(), res_body)) {
                cntl->SetFailed(ERESPONSE, "Fail to parse content as %s",
                                butil::EnsureString(cntl->response()->GetDescriptor()->full_name()).c_str());
                break;
            }
        } else if (content_type == HTTP_CONTENT_PROTO_TEXT) {
            if (!ParsePbTextFromIOBuf(cntl->response(), res_body)) {
                cntl->SetFailed(ERESPONSE, "Fail to parse proto-text content as %s",
                                butil::EnsureString(cntl->response()->GetDescriptor()->full_name()).c_str());
                break;
            }
        } else if (content_type == HTTP_CONTENT_JSON) {
            // Message body is json.
            if (!JsonToProtoMessage(res_body, cntl->response(), cntl, ERESPONSE)) {
                break;
            }
        } else if (content_type == HTTP_CONTENT_PROTO_JSON) {
            // Message body is json.
            if (!ProtoJsonToProtoMessage(res_body, cntl->response(), cntl, ERESPONSE)) {
                break;
            }
        } else {
            cntl->SetFailed(ERESPONSE,
                            "Unknown content-type=%s when response is not NULL",
                            res_header->content_type().c_str());
            break;
        }
    } while (0);

    // Unlocks correlation_id inside. Revert controller's
    // error code if it version check of `cid' fails
    imsg_guard.reset();
    accessor.OnResponse(cid, saved_error);
}

void SerializeHttpRequest(butil::IOBuf* /*not used*/,
                          Controller* cntl,
                          const google::protobuf::Message* pbreq) {
    HttpHeader& hreq = cntl->http_request();
    const bool is_http2 = (cntl->request_protocol() == PROTOCOL_H2);
    bool is_grpc = false;
    ControllerPrivateAccessor accessor(cntl);
    if (!accessor.protocol_param().empty() && hreq.content_type().empty()) {
        const std::string& param = accessor.protocol_param();
        if (param.find('/') == std::string::npos) {
            std::string& s = hreq.mutable_content_type();
            s.reserve(12 + param.size());
            s.append("application/");
            s.append(param);
        } else {
            hreq.set_content_type(param);
        }
    }
    if (pbreq != nullptr) {
        // If request is not nullptr, message body will be serialized proto/json,
        if (!pbreq->IsInitialized()) {
            return cntl->SetFailed(
                EREQUEST, "Missing required fields in request: %s",
                pbreq->InitializationErrorString().c_str());
        }
        if (!cntl->request_attachment().empty()) {
            return cntl->SetFailed(EREQUEST, "request_attachment must be empty "
                                   "when request is not NULL");
        }
        HttpContentType content_type = HTTP_CONTENT_OTHERS;
        if (hreq.content_type().empty()) {
            // Set content-type if user did not.
            // Note that http1.x defaults to json and h2 defaults to pb.
            if (is_http2) {
                content_type = HTTP_CONTENT_PROTO;
                hreq.set_content_type(common->CONTENT_TYPE_PROTO);
            } else {
                content_type = HTTP_CONTENT_JSON;
                hreq.set_content_type(common->CONTENT_TYPE_JSON);
            }
        } else {
            bool is_grpc_ct = false;
            content_type = ParseContentType(hreq.content_type(), &is_grpc_ct);
            is_grpc = (is_http2 && is_grpc_ct);
        }

        butil::IOBufAsZeroCopyOutputStream wrapper(&cntl->request_attachment());
        if (content_type == HTTP_CONTENT_PROTO) {
            // Serialize content as protobuf
            if (!pbreq->SerializeToZeroCopyStream(&wrapper)) {
                cntl->request_attachment().clear();
                return cntl->SetFailed(EREQUEST, "Fail to serialize %s",
                                       butil::EnsureString(pbreq->GetTypeName()).c_str());
            }
        } else if (content_type == HTTP_CONTENT_PROTO_TEXT) {
            if (!google::protobuf::TextFormat::Print(*pbreq, &wrapper)) {
                cntl->request_attachment().clear();
                return cntl->SetFailed(EREQUEST, "Fail to print %s as proto-text",
                                       butil::EnsureString(pbreq->GetTypeName()).c_str());
            }
        } else if (content_type == HTTP_CONTENT_PROTO_JSON) {
            if (!ProtoMessageToProtoJson(*pbreq, &wrapper, cntl, EREQUEST)) {
                cntl->request_attachment().clear();
                return;
            }
        } else if (content_type == HTTP_CONTENT_JSON) {
            if (!ProtoMessageToJson(*pbreq, &wrapper, cntl, EREQUEST)) {
                cntl->request_attachment().clear();
                return;
            }
        } else {
            return cntl->SetFailed(
                EREQUEST, "Cannot serialize pb request according to content_type=%s",
                hreq.content_type().c_str());
        }
    } else {
        // Use request_attachment.
        // TODO: Checking required fields of http header.
    }
    // Make RPC fail if uri() is not OK (previous SetHttpURL/operator= failed)
    if (!hreq.uri().status().ok()) {
        return cntl->SetFailed(EREQUEST, "%s",
                        hreq.uri().status().error_cstr());
    }
    bool grpc_compressed = false;
    if (cntl->request_compress_type() != COMPRESS_TYPE_NONE) {
        if (cntl->request_compress_type() != COMPRESS_TYPE_GZIP) {
            return cntl->SetFailed(EREQUEST, "http does not support %s",
                            CompressTypeToCStr(cntl->request_compress_type()));
        }
        const size_t request_size = cntl->request_attachment().size();
        if (request_size >= (size_t)FLAGS_http_body_compress_threshold) {
            TRACEPRINTF("Compressing request=%lu", (unsigned long)request_size);
            butil::IOBuf compressed;
            if (GzipCompress(cntl->request_attachment(), &compressed, nullptr)) {
                cntl->request_attachment().swap(compressed);
                if (is_grpc) {
                    grpc_compressed = true;
                    hreq.SetHeader(common->GRPC_ENCODING, common->GZIP);
                } else {
                    hreq.SetHeader(common->CONTENT_ENCODING, common->GZIP);
                }
            } else {
                cntl->SetFailed("Fail to gzip the request body, skip compressing");
            }
        }
    }

    // Fill log-id if user set it.
    if (cntl->has_log_id()) {
        hreq.SetHeader(common->LOG_ID,
                       butil::string_printf("%llu", (unsigned long long)cntl->log_id()));
    }
    if (!cntl->request_id().empty()) {
        hreq.SetHeader(FLAGS_request_id_header, cntl->request_id());
    }

    if (!is_http2) {
        // HTTP before 1.1 needs to set keep-alive explicitly.
        if (hreq.before_http_1_1() &&
            cntl->connection_type() != CONNECTION_TYPE_SHORT &&
            hreq.GetHeader(common->CONNECTION) == nullptr) {
            hreq.SetHeader(common->CONNECTION, common->KEEP_ALIVE);
        }
    } else {
        cntl->set_stream_creator(get_h2_global_stream_creator());
        if (is_grpc) {
            /*
            hreq.SetHeader(common->GRPC_ACCEPT_ENCODING,
                              common->GRPC_ACCEPT_ENCODING_VALUE);
            */
            // TODO: do we need this?
            hreq.SetHeader(common->TE, common->TRAILERS);
            if (cntl->timeout_ms() >= 0) {
                hreq.SetHeader(common->GRPC_TIMEOUT,
                        butil::string_printf("%" PRId64 "m", cntl->timeout_ms()));
            }
            // Append compressed and length before body
            AddGrpcPrefix(&cntl->request_attachment(), grpc_compressed);
        }
    }

    // Set url to /ServiceName/MethodName when we're about to call protobuf
    // services (indicated by non-nullptr method).
    const google::protobuf::MethodDescriptor* method = cntl->method();
    if (method != nullptr) {
        hreq.set_method(HTTP_METHOD_POST);
        std::string path;
        path.reserve(2 + method->service()->full_name().size()
                     + method->name().size());
        path.push_back('/');
        path.append(method->service()->full_name());
        path.push_back('/');
        path.append(method->name());
        hreq.uri().set_path(path);
    }

    if (auto span = accessor.span()) {
        hreq.SetHeader("x-bd-trace-id", butil::string_printf(
                           "%llu", (unsigned long long)span->trace_id()));
        hreq.SetHeader("x-bd-span-id", butil::string_printf(
                           "%llu", (unsigned long long)span->span_id()));
        hreq.SetHeader("x-bd-parent-span-id", butil::string_printf(
                           "%llu", (unsigned long long)span->parent_span_id()));
    }
}

void PackHttpRequest(butil::IOBuf* buf,
                     SocketMessage**,
                     uint64_t correlation_id,
                     const google::protobuf::MethodDescriptor*,
                     Controller* cntl,
                     const butil::IOBuf& /*unused*/,
                     const Authenticator* auth) {
    if (cntl->connection_type() == CONNECTION_TYPE_SINGLE) {
        return cntl->SetFailed(EREQUEST, "http can't work with CONNECTION_TYPE_SINGLE");
    }
    ControllerPrivateAccessor accessor(cntl);
    HttpHeader* header = &cntl->http_request();
    if (auth != nullptr && header->GetHeader(common->AUTHORIZATION) == nullptr) {
        std::string auth_data;
        if (auth->GenerateCredential(&auth_data) != 0) {
            return cntl->SetFailed(EREQUEST, "Fail to GenerateCredential");
        }
        header->SetHeader(common->AUTHORIZATION, auth_data);
    }

    // Store `correlation_id' into Socket since http server
    // may not echo back this field. But we send it anyway.
    accessor.get_sending_socket()->set_correlation_id(correlation_id);

    // Store http request method into Socket since http response parser needs it,
    // and skips response body if request method is HEAD.
    accessor.get_sending_socket()->set_http_request_method(header->method());

    MakeRawHttpRequest(buf, header, cntl->remote_side(),
                       &cntl->request_attachment());
    if (FLAGS_http_verbose) {
        PrintMessage(*buf, true, true);
    }
}

inline bool SupportGzip(Controller* cntl) {
    const std::string* encodings =
        cntl->http_request().GetHeader(common->ACCEPT_ENCODING);
    return (encodings && encodings->find(common->GZIP) != std::string::npos);
}

class HttpResponseSender {
friend class HttpResponseSenderAsDone;
public:
    HttpResponseSender()
        : HttpResponseSender(nullptr) {}
    explicit HttpResponseSender(Controller* cntl/*own*/)
        : _cntl(cntl)
        , _messages(nullptr)
        , _method_status(nullptr)
        , _received_us(0)
        , _h2_stream_id(-1) {}

    HttpResponseSender(HttpResponseSender&& s) noexcept
        : _cntl(std::move(s._cntl))
        , _messages(s._messages)
        , _method_status(s._method_status)
        , _received_us(s._received_us)
        , _h2_stream_id(s._h2_stream_id) {
        s._messages = nullptr;
        s._method_status = nullptr;
        s._received_us = 0;
        s._h2_stream_id = -1;
    }
    ~HttpResponseSender();

    void set_messages(RpcPBMessages* messages) { _messages = messages; }
    void set_method_status(MethodStatus* ms) { _method_status = ms; }
    void set_received_us(int64_t t) { _received_us = t; }
    void set_h2_stream_id(int id) { _h2_stream_id = id; }

private:
    std::unique_ptr<Controller, LogErrorTextAndDelete> _cntl;
    RpcPBMessages* _messages;
    MethodStatus* _method_status;
    int64_t _received_us;
    int _h2_stream_id;
};

class HttpResponseSenderAsDone : public google::protobuf::Closure {
public:
    explicit HttpResponseSenderAsDone(HttpResponseSender* s) : _sender(std::move(*s)) {}
    void Run() override {
        if (nullptr != _sender._messages) {
            _sender._cntl->CallAfterRpcResp(_sender._messages->Request(),
                                            _sender._messages->Response());
        }
        delete this;
    }

private:
    HttpResponseSender _sender;
};

HttpResponseSender::~HttpResponseSender() {
    // Return messages to factory at the end.
    BRPC_SCOPE_EXIT {
        if (nullptr != _messages) {
            _cntl->server()->options().rpc_pb_message_factory->Return(_messages);
        }
    };
    Controller* cntl = _cntl.get();
    if (cntl == nullptr) {
        return;
    }
    ControllerPrivateAccessor accessor(cntl);
    auto span = accessor.span();
    if (span) {
        span->set_start_send_us(butil::cpuwide_time_us());
    }
    ConcurrencyRemover concurrency_remover(_method_status, cntl, _received_us);
    Socket* socket = accessor.get_sending_socket();
    const google::protobuf::Message* res = nullptr != _messages ? _messages->Response() : nullptr;
    
    if (cntl->IsCloseConnection()) {
        if (cntl->http_request().is_http2()) {
            H2Context* ctx = static_cast<H2Context*>(socket->parsing_context());
            if (ctx != NULL) {
                ctx->AddAbandonedStream(_h2_stream_id);
            }
        }
        socket->SetFailed();
        return;
    }

    const HttpHeader* req_header = &cntl->http_request();
    HttpHeader* res_header = &cntl->http_response();
    res_header->set_version(req_header->major_version(),
                            req_header->minor_version());

    const std::string* content_type_str = &res_header->content_type();
    if (content_type_str->empty()) {
        // Use request's content_type if response's is not set.
        content_type_str = &req_header->content_type();
        res_header->set_content_type(*content_type_str);
    }
    // Notice that HTTP1 can have a header named `grpc-encoding' as well
    // which should be treated as an user-defined header and ignored by
    // the framework.
    bool is_grpc_ct = false;
    const HttpContentType content_type = ParseContentType(*content_type_str, &is_grpc_ct);
    const bool is_http2 = req_header->is_http2();
    const bool is_grpc = (is_http2 && is_grpc_ct);

    // Convert response to json/proto if needed.
    // Notice: Not check res->IsInitialized() which should be checked in the
    // conversion function.
    if (res != nullptr &&
        cntl->response_attachment().empty() &&
        // ^ user did not fill the body yet.
        res->GetDescriptor()->field_count() > 0 &&
        // ^ a pb service
        !cntl->Failed()) {
        // ^ pb response in failed RPC is undefined, no need to convert.
        
        butil::IOBufAsZeroCopyOutputStream wrapper(&cntl->response_attachment());
        if (content_type == HTTP_CONTENT_PROTO) {
            if (!res->SerializeToZeroCopyStream(&wrapper)) {
                cntl->SetFailed(ERESPONSE, "Fail to serialize %s",
                                butil::EnsureString(res->GetTypeName()).c_str());
            }
        } else if (content_type == HTTP_CONTENT_PROTO_TEXT) {
            if (!google::protobuf::TextFormat::Print(*res, &wrapper)) {
                cntl->SetFailed(ERESPONSE, "Fail to print %s as proto-text",
                                butil::EnsureString(res->GetTypeName()).c_str());
            }
        } else if (content_type == HTTP_CONTENT_PROTO_JSON) {
            ProtoMessageToProtoJson(*res, &wrapper, cntl, ERESPONSE);
        } else {
            ProtoMessageToJson(*res, &wrapper, cntl, ERESPONSE);
        }
    }

    // In HTTP 0.9, the server always closes the connection after sending the
    // response. The client must close its end of the connection after
    // receiving the response.
    // In HTTP 1.0, the server always closes the connection after sending the
    // response UNLESS the client sent a Connection: keep-alive request header
    // and the server sent a Connection: keep-alive response header. If no
    // such response header exists, the client must close its end of the
    // connection after receiving the response.
    // In HTTP 1.1, the server does not close the connection after sending
    // the response UNLESS the client sent a Connection: close request header,
    // or the server sent a Connection: close response header. If such a
    // response header exists, the client must close its end of the connection
    // after receiving the response.
    if (!is_http2) {
        const std::string* res_conn = res_header->GetHeader(common->CONNECTION);
        if (res_conn == nullptr || strcasecmp(res_conn->c_str(), "close") != 0) {
            const std::string* req_conn =
                req_header->GetHeader(common->CONNECTION);
            if (req_header->before_http_1_1()) {
                if (req_conn != nullptr &&
                    strcasecmp(req_conn->c_str(), "keep-alive") == 0) {
                    res_header->SetHeader(common->CONNECTION, common->KEEP_ALIVE);
                }
            } else {
                if (req_conn != nullptr &&
                    strcasecmp(req_conn->c_str(), "close") == 0) {
                    res_header->SetHeader(common->CONNECTION, common->CLOSE);
                }
            }
        } // else user explicitly set Connection:close, clients of
        // HTTP 1.1/1.0/0.9 should all close the connection.
    } else if (is_grpc) {
        // status code is always 200 according to grpc protocol
        res_header->set_status_code(HTTP_STATUS_OK);
    }
    
    bool grpc_compressed = false;
    if (cntl->Failed()) {
        if (!cntl->does_manage_http_body_on_error()) {
            cntl->response_attachment().clear();
        }
        if (!is_grpc) {
            // Set status-code with default value(converted from error code)
            // if user did not set it.
            if (res_header->status_code() == HTTP_STATUS_OK) {
                res_header->set_status_code(ErrorCodeToStatusCode(cntl->ErrorCode()));
            }
            // Fill ErrorCode into header
            res_header->SetHeader(common->ERROR_CODE,
                                  butil::string_printf("%d", cntl->ErrorCode()));

            if (!cntl->does_manage_http_body_on_error()) {
                // Fill body with ErrorText.
                // user may compress the output and change content-encoding. However
                // body is error-text right now, remove the header.
                res_header->RemoveHeader(common->CONTENT_ENCODING);
                res_header->set_content_type(common->CONTENT_TYPE_TEXT);
                cntl->response_attachment().append(cntl->ErrorText());
            }
        }
    } else if (cntl->has_progressive_writer()) {
        // Transfer-Encoding is supported since HTTP/1.1
        if (res_header->major_version() < 2 && !res_header->before_http_1_1()) {
            res_header->SetHeader("Transfer-Encoding", "chunked");
        }
        if (!cntl->response_attachment().empty()) {
            LOG(ERROR) << "response_attachment(size="
                       << cntl->response_attachment().size() << ") will be"
                " ignored when CreateProgressiveAttachment() was called";
        }
        // not set_content to enable chunked mode.
    } else if (cntl->response_compress_type() == COMPRESS_TYPE_GZIP) {
        const size_t response_size = cntl->response_attachment().size();
        if (response_size >= (size_t)FLAGS_http_body_compress_threshold
            && (is_http2 || SupportGzip(cntl))) {
            TRACEPRINTF("Compressing response=%lu", (unsigned long)response_size);
            butil::IOBuf tmpbuf;
            if (GzipCompress(cntl->response_attachment(), &tmpbuf, nullptr)) {
                cntl->response_attachment().swap(tmpbuf);
                if (is_grpc) {
                    grpc_compressed = true;
                    res_header->SetHeader(common->GRPC_ENCODING, common->GZIP);
                } else {
                    res_header->SetHeader(common->CONTENT_ENCODING, common->GZIP);
                }
            } else {
                LOG(ERROR) << "Fail to gzip the http response, skip compression.";
            }
        }
    } else {
        // TODO(gejun): Support snappy (grpc)
        LOG_IF(ERROR, cntl->response_compress_type() != COMPRESS_TYPE_NONE)
            << "Unknown compress_type=" << cntl->response_compress_type()
            << ", skip compression.";
    }

    int rc = -1;
    // Have the risk of unlimited pending responses, in which case, tell
    // users to set max_concurrency.
    ResponseWriteInfo args;
    Socket::WriteOptions wopt;
    wopt.ignore_eovercrowded = true;
    bthread_id_t response_id = INVALID_BTHREAD_ID;
    if (span) {
        CHECK_EQ(0, bthread_id_create(&response_id, &args, HandleResponseWritten));
        wopt.id_wait = response_id;
        wopt.notify_on_success = true;
    }
    if (is_http2) {
        if (is_grpc) {
            // Append compressed and length before body
            AddGrpcPrefix(&cntl->response_attachment(), grpc_compressed);
        }
        SocketMessagePtr<H2UnsentResponse> h2_response(
                H2UnsentResponse::New(cntl, _h2_stream_id, is_grpc));
        if (h2_response == nullptr) {
            LOG(ERROR) << "Fail to make http2 response";
            errno = EINVAL;
            rc = -1;
        } else {
            if (FLAGS_http_verbose) {
                LOG(INFO) << '\n' << *h2_response;
            }
            if (span) {
                span->set_response_size(h2_response->EstimatedByteSize());
            }
            rc = socket->Write(h2_response, &wopt);
        }
    } else {
        butil::IOBuf* content = nullptr;
        if (cntl->Failed() || !cntl->has_progressive_writer()) {
            content = &cntl->response_attachment();
        }
        res_header->set_method(req_header->method());
        butil::IOBuf res_buf;
        MakeRawHttpResponse(&res_buf, res_header, content);
        if (FLAGS_http_verbose) {
            PrintMessage(res_buf, false, !!content);
        }
        if (span) {
            span->set_response_size(res_buf.size());
        }
        rc = socket->Write(&res_buf, &wopt);
    }

    if (rc != 0) {
        if (is_http2) {
            H2Context* ctx = static_cast<H2Context*>(socket->parsing_context());
            if (ctx != NULL) {
                ctx->AddAbandonedStream(_h2_stream_id);
            }
        }
        // EPIPE is common in pooled connections + backup requests.
        const int errcode = errno;
        PLOG_IF(WARNING, errcode != EPIPE) << "Fail to write into " << *socket;
        cntl->SetFailed(errcode, "Fail to write into %s", socket->description().c_str());
        return;
    }

    if (span) {
        bthread_id_join(response_id);
        // Do not care about the result of background writing.
        // TODO: this is not sent
        // Note: Under HTTP/2 with notify_on_success=true, H2UnsentResponse::AppendAndDestroySelf
        // returns OK once HEADERS and the initial window of DATA frames are queued, while
        // remaining DATA / Trailer frames may be deferred until WINDOW_UPDATE arrives.
        // Thus args.sent_us records when the initial response frames are written.
        span->set_sent_us(args.sent_us);
    }
}

// Normalize the sub string of `uri_path' covered by `splitter' and
// put it into `unresolved_path'
static void FillUnresolvedPath(std::string* unresolved_path,
                               const std::string& uri_path,
                               butil::StringSplitter& splitter) {
    if (unresolved_path == nullptr) {
        return;
    }
    if (!splitter) {
        unresolved_path->clear();
        return;
    }
    // Normalize unresolve_path.
    const size_t path_len =
        uri_path.c_str() + uri_path.size() - splitter.field();
    unresolved_path->reserve(path_len);
    unresolved_path->clear();
    for (butil::StringSplitter slash_sp(
             splitter.field(), splitter.field() + path_len, '/');
         slash_sp != nullptr; ++slash_sp) {
        if (!unresolved_path->empty()) {
            unresolved_path->push_back('/');
        }
        unresolved_path->append(slash_sp.field(), slash_sp.length());
    }
}

inline const Server::MethodProperty*
FindMethodPropertyByURIImpl(const std::string& uri_path, const Server* server,
                            std::string* unresolved_path) {
    ServerPrivateAccessor wrapper(server);
    butil::StringSplitter splitter(uri_path.c_str(), '/');
    // Show index page for empty URI
    if (nullptr == splitter) {
        return wrapper.FindMethodPropertyByFullName(
            IndexService::descriptor()->full_name(), common->DEFAULT_METHOD);
    }
    butil::StringPiece service_name(splitter.field(), splitter.length());
    const bool full_service_name =
        (service_name.find('.') != butil::StringPiece::npos);
    const Server::ServiceProperty* const sp = 
        (full_service_name ?
         wrapper.FindServicePropertyByFullName(service_name) :
         wrapper.FindServicePropertyByName(service_name));
    if (nullptr == sp) {
        // normal for urls matching _global_restful_map
        return nullptr;
    }
    // Find restful methods by uri.
    if (sp->restful_map) {
        ++splitter;
        butil::StringPiece left_path;
        if (splitter) {
            // The -1 is for including /, always safe because of ++splitter
            left_path.set(splitter.field() - 1, uri_path.c_str() +
                          uri_path.size() - splitter.field() + 1);
        }
        return sp->restful_map->FindMethodProperty(left_path, unresolved_path);
    }
    if (!full_service_name) {
        // Change to service's fullname.
        service_name = sp->service->GetDescriptor()->full_name();
    }

    // Regard URI as [service_name]/[method_name]
    const Server::MethodProperty* mp = nullptr;
    butil::StringPiece method_name;
    if (++splitter != nullptr) {
        method_name.set(splitter.field(), splitter.length());
        // Copy splitter rather than modifying it directly since it's used
        // in later branches.
        mp = wrapper.FindMethodPropertyByFullName(service_name, method_name);
        if (mp) {
            ++splitter; // skip method name
            FillUnresolvedPath(unresolved_path, uri_path, splitter);
            return mp;
        }
    }
    
    // Try [service_name]/default_method
    mp = wrapper.FindMethodPropertyByFullName(service_name, common->DEFAULT_METHOD);
    if (mp) {
        FillUnresolvedPath(unresolved_path, uri_path, splitter);
        return mp;
    }

    // Call BadMethodService::no_method for service_name-only URL.
    if (method_name.empty()) {
        return wrapper.FindMethodPropertyByFullName(
            BadMethodService::descriptor()->full_name(), common->NO_METHOD);
    }

    // Called an existing service w/o default_method with an unknown method.
    return nullptr;
}

// Used in UT, don't be static
const Server::MethodProperty*
FindMethodPropertyByURI(const std::string& uri_path, const Server* server,
                        std::string* unresolved_path) {
    // FindMethodPropertyByURIImpl() splits `uri_path` with a StringSplitter
    // that skips empty fields, so //foo, /foo// and /foo//bar all resolve like
    // their collapsed forms. A front proxy enforcing an ACL on the collapsed
    // form does not match the padded ones and lets them through, which is how
    // //flags?setvalue= reaches a builtin service that /flags cannot.
    // Collapsing the path here would not help: the proxy has already passed
    // the padded literal. Only rejecting it removes the differential.
    if (!FLAGS_http_allow_empty_path_segments &&
        uri_path.find("//") != std::string::npos) {
        return nullptr;
    }
    const Server::MethodProperty* mp =
        FindMethodPropertyByURIImpl(uri_path, server, unresolved_path);
    if (mp != nullptr) {
        if (mp->http_url != nullptr && !mp->params.allow_default_url) {
            // the restful method is accessed from its
            // default url (SERVICE/METHOD) which should be rejected.
            return nullptr;
        }
        return mp;
    }
    // uri_path cannot match any methods with exact service_name. Match
    // the fuzzy patterns in global restful map which often matches
    // extension names. Say "*.txt => get_text_file, *.mp4 => download_mp4".
    ServerPrivateAccessor accessor(server);
    if (accessor.global_restful_map()) {
        return accessor.global_restful_map()->FindMethodProperty(
            uri_path, unresolved_path);
    }
    return nullptr;
}

// True if ProcessHttpRequest() converts the HTTP body into the request
// protobuf. Such methods need the full body before dispatch, so they must
// not use progressive read; shared with CheckProgressiveRead().
static bool MethodConvertsBodyToPb(const Server::MethodProperty* mp) {
    return mp != nullptr &&
           mp->method != nullptr &&
           mp->params.allow_http_body_to_pb &&
           mp->method->input_type()->field_count() > 0;
}

ParseResult ParseHttpMessage(butil::IOBuf *source, Socket *socket,
                             bool read_eof, const void* arg) {
    while (true) {
        HttpContext* http_imsg = 
            static_cast<HttpContext*>(socket->parsing_context());
        if (http_imsg == nullptr) {
            if (read_eof || source->empty()) {
                // 1. read_eof: Read EOF after intact HTTP messages, a common case.
                //    Notice that errors except NOT_ENOUGH_DATA can't be returned
                //    otherwise the Socket will be SetFailed() and messages just
                //    in ProcessHttpXXX() may be dropped.
                // 2. source->empty(): also common, InputMessage tries parse
                //    handlers until error is met. If a message was consumed,
                //    source is likely to be empty.
                return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
            }
            http_imsg = new HttpContext(socket->is_read_progressive(),
                                        socket->http_request_method());
            http_imsg->SetSocketId(socket->id());
            // Parsing http is costly, parsing an incomplete http message from the
            // beginning repeatedly should be avoided, otherwise the cost may reach
            // O(n^2) in the worst case. Save incomplete http messages in sockets
            // to prevent re-parsing. The message will be released when it is
            // completed or destroyed along with the socket.
            socket->reset_parsing_context(http_imsg);
        }
        ssize_t rc = 0;
        if (read_eof) {
            // Send EOF to HttpContext, check comments in http_message.h
            rc = http_imsg->ParseFromArray(nullptr, 0);
        } else {
            // Empty `source' is sliently ignored and 0 is returned, check
            // comments in http_message.h
            rc = http_imsg->ParseFromIOBuf(*source);
        }
        if (rc < 0 && http_imsg->body_too_large()) {
            if (socket->CreatedByConnect()) {
                return MakeParseError(PARSE_ERROR_TOO_BIG_DATA);
            }
            const int release_rc = socket->ReleaseAdditionalReference();
            if (release_rc == 0) {
                butil::IOBuf resp;
                HttpHeader header;
                header.set_status_code(HTTP_STATUS_REQUEST_ENTITY_TOO_LARGE);
                header.SetHeader("Connection", "close");
                MakeRawHttpResponse(&resp, &header, nullptr);
                Socket::WriteOptions wopt;
                wopt.ignore_eovercrowded = true;
                socket->Write(&resp, &wopt);
            } else if (release_rc > 0) {
                LOG(ERROR) << "Impossible: Recycled!";
            }
            return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
        }
        if (http_imsg->is_stage2()) {
            // The header part is already parsed as an intact HTTP message
            // to the ProcessHttpXXX. Here parses the body part.
            if (rc >= 0) {
                source->pop_front(rc);
                if (http_imsg->Completed()) {
                    // Already returned the message before, don't return again.
                    CHECK_EQ(http_imsg, socket->release_parsing_context());
                    // NOTE: calling http_imsg->Destroy() is wrong which can only
                    // be called from ProcessHttpXXX
                    http_imsg->RemoveOneRefForStage2();
                    if (arg != nullptr) {
                        // Server-side: reset before next request.
                        socket->clear_read_progressive();
                    } else {
                        socket->OnProgressiveReadCompleted();
                    }
                    return MakeMessage(nullptr);
                } else {
                    return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
                }
            } else {
                // Fail to parse the body. Since headers were parsed successfully,
                // the message is assumed to be HTTP, stop trying other protocols.
                const char* err = http_errno_description(
                    HTTP_PARSER_ERRNO(&http_imsg->parser()));
                return MakeParseError(PARSE_ERROR_ABSOLUTELY_WRONG, err);
            }
        } else if (rc >= 0) {
            // Normal or stage1 of progressive-read http message.
            source->pop_front(rc);
            if (http_imsg->Completed()) {
                CHECK_EQ(http_imsg, socket->release_parsing_context());
                const int sc = http_imsg->header().status_code();
                if (socket->CreatedByConnect() &&
                    http_imsg->parser().type == HTTP_RESPONSE &&
                    sc >= 100 && sc < 200) {
                    if (sc == HTTP_STATUS_SWITCHING_PROTOCOLS) {
                        // 101 is not an interim response: the peer switches
                        // protocols after the blank line and never sends an
                        // HTTP response again. bRPC does not support protocol
                        // upgrades, so treat it as fatal and close the socket
                        // instead of misinterpreting upgraded bytes as HTTP.
                        http_imsg->Destroy();
                        return MakeParseError(PARSE_ERROR_ABSOLUTELY_WRONG,
                                              "HTTP 101 Switching Protocols is not supported");
                    }
                    // https://www.rfc-editor.org/rfc/rfc9110#section-15.2
                    // A 1xx interim response precedes the final response. Discard
                    // it and keep parsing the final response instead of ending
                    // the RPC here, otherwise the final response is left in the
                    // connection and poisons the next request borrowing this
                    // pooled socket.
                    http_imsg->Destroy();
                    continue;
                }
                const ParseResult result = MakeMessage(http_imsg);
                http_imsg->CheckProgressiveRead(arg, socket);
                if (socket->is_read_progressive()) {
                    if (arg != nullptr) {
                        // Server-side: reset before next request.
                        socket->clear_read_progressive();
                    } else {
                        socket->OnProgressiveReadCompleted();
                    }
                }
                return result;
            } else if (http_imsg->stage() >= HTTP_ON_HEADERS_COMPLETE) {
                // https://datatracker.ietf.org/doc/html/rfc7231#section-5.1.1
                // A server that receives a 100-continue expectation in an HTTP/1.0
                // request MUST ignore that expectation.
                //
                // A server MAY omit sending a 100 (Continue) response if it has
                // already received some or all of the message body for the
                // corresponding request, or if the framing indicates that there is
                // no message body.
                //
                // This branch is reached again for every read that leaves the
                // body incomplete, so answer the expectation on the first one only.
                if (http_imsg->parser().type == HTTP_REQUEST &&
                    !http_imsg->header().before_http_1_1() &&
                    !http_imsg->expect_handled()) {
                    http_imsg->set_expect_handled();
                    const std::string* expect = http_imsg->header().GetHeader(common->EXPECT);
                    if (expect && *expect ==  common->CONTINUE_100) {
                        // Send 100-continue response back.
                        butil::IOBuf resp;
                        HttpHeader header;
                        header.set_status_code(HTTP_STATUS_CONTINUE);
                        MakeRawHttpResponse(&resp, &header, nullptr);
                        Socket::WriteOptions wopt;
                        wopt.ignore_eovercrowded = true;
                        socket->Write(&resp, &wopt);
                    }
                }

                http_imsg->CheckProgressiveRead(arg, socket);
                if (socket->is_read_progressive()) {
                    // header part of a progressively-read http message is complete,
                    // go on to ProcessHttpXXX w/o waiting for full body.
                    http_imsg->AddOneRefForStage2(); // released when body is fully read
                    return MakeMessage(http_imsg);
                }
                return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
            } else {
                return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
            }
        } else if (!socket->CreatedByConnect()) {
            // Note: If the parser fails at query-string/fragment/the-following
            // -"HTTP/x.y", the message is very likely to be in http format (not
            // other protocols registered after http). We send 400 back to client
            // which is more informational than just closing the connection (may
            // cause OP's alarms if the remote side is baidu's nginx). To do this,
            // We make InputMessenger do nothing by cheating it with
            // PARSE_ERROR_NOT_ENOUGH_DATA and remove the addtitional ref of the
            // socket so that it will be recycled when the response is written.
            // We can't use SetFailed which interrupts the writing.
            // Tricky: Socket::ReleaseAdditionalReference() does not remove the
            // internal fd from epoll thus we can still get EPOLLIN and read
            // in more data. If the second read happens, parsing_context()
            // should return the same InputMessage that we see now because we
            // don't reset_parsing_context(nullptr) in this branch, and following
            // ParseFromXXX should return -1 immediately because of the non-zero
            // parser.http_errno, and ReleaseAdditionalReference() here should
            // return -1 to prevent us from sending another 400.
            if (is_failed_after_queries(&http_imsg->parser())) {
                int rc = socket->ReleaseAdditionalReference();
                if (rc < 0) {
                    // Already released, leave the socket to be recycled
                    // by itself.
                    return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
                } else if (rc > 0) {
                    LOG(ERROR) << "Impossible: Recycled!";
                    return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
                }
                // Send 400 back.
                butil::IOBuf resp;
                HttpHeader header;
                header.set_status_code(HTTP_STATUS_BAD_REQUEST);
                MakeRawHttpResponse(&resp, &header, nullptr);
                Socket::WriteOptions wopt;
                wopt.ignore_eovercrowded = true;
                socket->Write(&resp, &wopt);
                return MakeParseError(PARSE_ERROR_NOT_ENOUGH_DATA);
            } else {
                return MakeParseError(PARSE_ERROR_TRY_OTHERS);
            }
        } else {
            if (is_failed_after_http_version(&http_imsg->parser())) {
                return MakeParseError(PARSE_ERROR_ABSOLUTELY_WRONG,
                                      "invalid http response");
            }
            return MakeParseError(PARSE_ERROR_TRY_OTHERS);
        }
    }
}

static void SendUnauthorizedResponse(const std::string& user_error_text, Socket* socket, const InputMessageBase* msg) {
    HttpContext* http_request = (HttpContext*)msg;
    const bool is_http2 = http_request->header().is_http2();
    if (is_http2) {
        // for grpc client
        const H2StreamContext* h2_sctx = static_cast<const H2StreamContext*>(msg);
        brpc::Controller cntl;
        cntl.http_response().set_status_code(200);
        cntl.http_response().set_content_type("application/grpc");
        cntl.SetFailed(ERPCAUTH, "%s", user_error_text.empty() ? "Fail to authenticate" : user_error_text.c_str());

        SocketMessagePtr<H2UnsentResponse> h2_response(
            H2UnsentResponse::New(&cntl, h2_sctx->stream_id(), true));
        brpc::Socket::WriteOptions opt;
        opt.ignore_eovercrowded = true;
        socket->Write(h2_response, &opt);
        return;
    }

    // Send 403(forbidden) to client.
    HttpHeader header;
    header.set_status_code(HTTP_STATUS_FORBIDDEN);
    butil::IOBuf content;
    content.append(butil::string_printf("[%d]", ERPCAUTH));
    content.append("Fail to authenticate");
    if (!user_error_text.empty()) {
        content.append(": ");
        content.append(user_error_text);
    }
    butil::IOBuf res_buf;
    MakeRawHttpResponse(&res_buf, &header, &content);
    Socket::WriteOptions opt;
    opt.ignore_eovercrowded = true;
    if (socket->Write(&res_buf, &opt) != 0) {
        PLOG_IF(WARNING, errno != EPIPE) << "Fail to write into " << *socket;
    }
}

bool VerifyHttpRequest(const InputMessageBase* msg) {
    Server* server = (Server*)msg->arg();
    Socket* socket = msg->socket();
    
    HttpContext* http_request = (HttpContext*)msg;
    const Authenticator* auth = server->options().auth;
    if (nullptr == auth) {
        // Fast pass
        return true;
    }
    const Server::MethodProperty* mp = FindMethodPropertyByURI(
        http_request->header().uri().path(), server, nullptr);
    // Builtin services are exempt from authentication only on the internal port.
    if (mp != nullptr && mp->is_builtin_service &&
        mp->service->GetDescriptor() != BadMethodService::descriptor() &&
        IsInternalPort(*server, socket->local_side())) {
        return true;
    }

    const std::string *authorization 
        = http_request->header().GetHeader(common->AUTHORIZATION);
    if (authorization == nullptr) {
        SendUnauthorizedResponse(auth->GetUnauthorizedErrorText(), socket, msg);
        return false;
    }
    butil::EndPoint user_addr;
    if (!GetUserAddressFromHeader(http_request->header(), &user_addr)) {
        user_addr = socket->remote_side();
    }
    if (auth->VerifyCredential(*authorization, user_addr,
                               socket->mutable_auth_context()) != 0) {
        SendUnauthorizedResponse(auth->GetUnauthorizedErrorText(), socket, msg);
        return false;
    }

    return true;
}


// Defined in baidu_rpc_protocol.cpp
void EndRunningCallMethodInPool(
    ::google::protobuf::Service* service,
    const ::google::protobuf::MethodDescriptor* method,
    ::google::protobuf::RpcController* controller,
    const ::google::protobuf::Message* request,
    ::google::protobuf::Message* response,
    ::google::protobuf::Closure* done);

void ProcessHttpRequest(InputMessageBase *msg) {
    const int64_t start_parse_us = butil::cpuwide_time_us();
    DestroyingPtr<HttpContext> imsg_guard(static_cast<HttpContext*>(msg));
    SocketUniquePtr socket_guard(imsg_guard->ReleaseSocket());
    Socket* socket = socket_guard.get();
    const Server* server = static_cast<const Server*>(msg->arg());
    ScopedNonServiceError non_service_error(server);

    Controller* cntl = new Controller;
    HttpResponseSender resp_sender(cntl);
    resp_sender.set_received_us(msg->received_us());

    const bool is_http2 = imsg_guard->header().is_http2();
    if (is_http2) {
        H2StreamContext* h2_sctx = static_cast<H2StreamContext*>(msg);
        resp_sender.set_h2_stream_id(h2_sctx->stream_id());
    }

    ControllerPrivateAccessor accessor(cntl);
    HttpHeader& req_header = cntl->http_request();
    imsg_guard->header().Swap(req_header);
    butil::IOBuf& req_body = imsg_guard->body();
    butil::EndPoint user_addr;
    if (!GetUserAddressFromHeader(req_header, &user_addr)) {
        user_addr = socket->remote_side();
    }
    ServerPrivateAccessor server_accessor(server);
    const bool security_mode = server->options().security_mode() &&
                               socket->user() == server_accessor.acceptor();
    accessor.set_server(server)
        .set_security_mode(security_mode)
        .set_peer_id(socket->id())
        .set_remote_side(user_addr)
        .set_local_side(socket->local_side())
        .set_auth_context(socket->auth_context())
        .set_request_protocol(is_http2 ? PROTOCOL_H2 : PROTOCOL_HTTP)
        .set_begin_time_us(msg->received_us())
        .move_in_server_receiving_sock(socket_guard);

    // Install the readable progressive attachment on the Controller early so
    // that any early return before dispatch (e.g. interceptor rejection) still
    // lets ~Controller() attach the discard reader to consume the remaining
    // body. Otherwise OnBody() keeps buffering and eventually spins waiting
    // for a reader once the body exceeds -socket_max_unwritten_bytes.
    if (imsg_guard->read_body_progressively()) {
        accessor.set_readable_progressive_attachment(imsg_guard.get());
    }
    
    // Read log-id. errno may be set when input to strtoull overflows.
    // atoi/atol/atoll don't support 64-bit integer and can't be used.
    const std::string* log_id_str = req_header.GetHeader(common->LOG_ID);
    if (log_id_str) {
        char* logid_end = nullptr;
        errno = 0;
        uint64_t logid = strtoull(log_id_str->c_str(), &logid_end, 10);
        if (*logid_end || errno) {
            LOG(ERROR) << "Invalid " << common->LOG_ID << '=' 
                       << *log_id_str << " in http request";
        } else {
            cntl->set_log_id(logid);
        }
    }

    const std::string* request_id = req_header.GetHeader(FLAGS_request_id_header);
    if (request_id) {
        cntl->set_request_id(*request_id);
    }

    // Tag the bthread with this server's key for
    // thread_local_data().
    if (server->thread_local_options().thread_local_data_factory) {
        bthread_assign_data((void*)&server->thread_local_options());
    }

    std::shared_ptr<Span> span;
    const std::string& path = req_header.uri().path();
    const std::string* trace_id_str = req_header.GetHeader("x-bd-trace-id");
    if (IsTraceable(trace_id_str)) {
        uint64_t trace_id = 0;
        if (trace_id_str) {
            trace_id = strtoull(trace_id_str->c_str(), nullptr, 10);
        }
        uint64_t span_id = 0;
        const std::string* span_id_str = req_header.GetHeader("x-bd-span-id");
        if (span_id_str) {
            span_id = strtoull(span_id_str->c_str(), nullptr, 10);
        }
        uint64_t parent_span_id = 0;
        const std::string* parent_span_id_str =
            req_header.GetHeader("x-bd-parent-span-id");
        if (parent_span_id_str) {
            parent_span_id = strtoull(parent_span_id_str->c_str(), nullptr, 10);
        }
        span = Span::CreateServerSpan(
            path, trace_id, span_id, parent_span_id, msg->base_real_us());
        accessor.set_span(span);
        span->set_log_id(cntl->log_id());
        span->set_remote_side(user_addr);
        span->set_received_us(msg->received_us());
        span->set_start_parse_us(start_parse_us);
        span->set_protocol(is_http2 ? PROTOCOL_H2 : PROTOCOL_HTTP);
        span->set_request_size(imsg_guard->parsed_length());
    }
    
    if (!server->IsRunning()) {
        cntl->SetFailed(ELOGOFF, "Server is stopping");
        return;
    }

    if (server->options().http_master_service &&
        !IsInternalPort(*server, cntl->local_side())) {
        // If http_master_service is on, just call it.
        google::protobuf::Service* svc = server->options().http_master_service;
        const google::protobuf::MethodDescriptor* md =
            svc->GetDescriptor()->FindMethodByName(common->DEFAULT_METHOD);
        if (md == nullptr) {
            cntl->SetFailed(ENOMETHOD, "No default_method in http_master_service");
            return;
        }
        accessor.set_method(md);
        cntl->request_attachment().swap(req_body);
        google::protobuf::Closure* done = new HttpResponseSenderAsDone(&resp_sender);
        if (span) {
            span->ResetServerSpanName(butil::EnsureString(md->full_name()));
            span->set_start_callback_us(butil::cpuwide_time_us());
            span->AsParent();
        }
        // `cntl', `req' and `res' will be deleted inside `done'
        return svc->CallMethod(md, cntl, nullptr, nullptr, done);
    }
    
    const Server::MethodProperty* const mp =
        FindMethodPropertyByURI(path, server, &req_header._unresolved_path);
    if (nullptr == mp) {
        if (security_mode) {
            std::string escape_path;
            WebEscape(path, &escape_path);
            cntl->SetFailed(ENOMETHOD, "Fail to find method on `%s'", escape_path.c_str());
        } else {
            cntl->SetFailed(ENOMETHOD, "Fail to find method on `%s'", path.c_str());
        }
        return;
    } else if (mp->service->GetDescriptor() == BadMethodService::descriptor()) {
        // NOTE: Unlike pb protocols, a http request falls back to
        // BadMethodService whenever the URL only carries a service name,
        // no matter whether the service is builtin or not. Rejecting it here
        // would turn a helpful "missing method name" hint into a confusing
        // "not allowed to access builtin services" for normal services, so the
        // request is dispatched instead and BadMethodService itself hides the
        // list of available methods in security mode.
        BadMethodRequest breq;
        BadMethodResponse bres;
        butil::StringSplitter split(path.c_str(), '/');
        breq.set_service_name(std::string(split.field(), split.length()));
        mp->service->CallMethod(mp->method, cntl, &breq, &bres, nullptr);
        return;
    }
    if (RejectBuiltinAccess(cntl, *server, mp) ||
        RejectNonBuiltinAccessFromInternalPort(cntl, *server, mp)) {
        return;
    }
    // Switch to service-specific error.
    non_service_error.release();
    MethodStatus* method_status = mp->status;
    const std::string method_full_name = butil::EnsureString(mp->method->full_name());
    resp_sender.set_method_status(method_status);
    if (method_status) {
        int rejected_cc = 0;
        if (!method_status->OnRequested(&rejected_cc)) {
            cntl->SetFailed(ELIMIT, "Rejected by %s's ConcurrencyLimiter, concurrency=%d",
                            method_full_name.c_str(), rejected_cc);
            return;
        }
    }
    
    if (span) {
        span->ResetServerSpanName(method_full_name);
    }
    // NOTE: accesses to builtin services are not counted as part of
    // concurrency, therefore are not limited by ServerOptions.max_concurrency.
    if (!mp->is_builtin_service && !mp->params.is_tabbed) {
        if (socket->is_overcrowded() &&
            !server->options().ignore_eovercrowded &&
            !mp->ignore_eovercrowded) {
            cntl->SetFailed(EOVERCROWDED, "Connection to %s is overcrowded",
                            butil::endpoint2str(socket->remote_side()).c_str());
            return;
        }
        if (!server_accessor.AddConcurrency(cntl)) {
            cntl->SetFailed(ELIMIT, "Reached server's max_concurrency=%d",
                            server->options().max_concurrency);
            return;
        }
        if (FLAGS_usercode_in_pthread && TooManyUserCode()) {
            cntl->SetFailed(ELIMIT, "Too many user code to run when"
                            " -usercode_in_pthread is on");
            return;
        }
        if (!server->AcceptRequest(cntl)) {
            return;
        }
    }

    google::protobuf::Service* svc = mp->service;
    const google::protobuf::MethodDescriptor* method = mp->method;
    accessor.set_method(method);
    RpcPBMessages* messages = server->options().rpc_pb_message_factory->Get(*svc, *method);;
    resp_sender.set_messages(messages);
    google::protobuf::Message* req = messages->Request();
    google::protobuf::Message* res = messages->Response();

    const std::string request_full_name = butil::EnsureString(req->GetDescriptor()->full_name());

    if (__builtin_expect(!req || !res, 0)) {
        PLOG(FATAL) << "Fail to new req or res";
        cntl->SetFailed("Fail to new req or res");
        return;
    }
    if (MethodConvertsBodyToPb(mp)) {
        // A protobuf service. No matter if Content-type is set to
        // applcation/json or body is empty, we have to treat body as a json
        // and try to convert it to pb, which guarantees that a protobuf
        // service is always accessed with valid requests.
        if (req_body.empty()) {
            // Treat empty body specially since parsing it results in error
            if (!req->IsInitialized()) {
                cntl->SetFailed(EREQUEST, "%s needs to be created from a"
                                " non-empty json, it has required fields.",
                                request_full_name.c_str());
                return;
            } // else all fields of the request are optional.
        } else {
            bool is_grpc_ct = false;
            const HttpContentType content_type =
                ParseContentType(req_header.content_type(), &is_grpc_ct);
            const std::string* encoding = nullptr;
            if (is_http2 && is_grpc_ct) {
                bool grpc_compressed = false;
                if (!RemoveGrpcPrefix(&req_body, &grpc_compressed)) {
                    cntl->SetFailed(EREQUEST, "Invalid gRPC request");
                    return;
                }
                if (grpc_compressed) {
                    encoding = req_header.GetHeader(common->GRPC_ENCODING);
                    if (encoding == nullptr) {
                        cntl->SetFailed(
                            EREQUEST, "Fail to find header `grpc-encoding'"
                            " in compressed gRPC request");
                        return;
                    }
                }
                int64_t timeout_value_us =
                    ConvertGrpcTimeoutToUS(req_header.GetHeader(common->GRPC_TIMEOUT));
                if (timeout_value_us >= 0) {
                    accessor.set_deadline_us(
                            butil::gettimeofday_us() + timeout_value_us);
                }
            } else { // http or h2 but not grpc
                encoding = req_header.GetHeader(common->CONTENT_ENCODING);
            }
            if (encoding != nullptr && *encoding == common->GZIP) {
                TRACEPRINTF("Decompressing request=%lu",
                            (unsigned long)req_body.size());
                butil::IOBuf uncompressed;
                if (!policy::GzipDecompress(req_body, &uncompressed)) {
                    cntl->SetFailed(EREQUEST, "Fail to un-gzip request body");
                    return;
                }
                req_body.swap(uncompressed);
            }
            if (content_type == HTTP_CONTENT_PROTO) {
                if (!ParsePbFromIOBuf(req, req_body)) {
                    cntl->SetFailed(EREQUEST, "Fail to parse http body as %s",
                                    request_full_name.c_str());
                    return;
                }
            } else if (content_type == HTTP_CONTENT_PROTO_TEXT) {
                if (!ParsePbTextFromIOBuf(req, req_body)) {
                    cntl->SetFailed(EREQUEST, "Fail to parse http proto-text body as %s",
                                    request_full_name.c_str());
                    return;
                }
            } else if (content_type == HTTP_CONTENT_PROTO_JSON) {
                if (!ProtoJsonToProtoMessage(req_body, req, cntl, EREQUEST)) {
                    return;
                }
            } else {
                cntl->set_pb_bytes_to_base64(mp->params.pb_bytes_to_base64);
                cntl->set_pb_single_repeated_to_array(mp->params.pb_single_repeated_to_array);
                if (!JsonToProtoMessage(req_body, req, cntl, EREQUEST)) {
                    return;
                }
            }
        }
        if (!is_http2) {
            SampledRequest* sample = AskToBeSampled();
            if (sample) {
                sample->meta.set_compress_type(COMPRESS_TYPE_NONE);
                sample->meta.set_protocol_type(PROTOCOL_HTTP);
                sample->meta.set_attachment_size(req_body.size());

                butil::EndPoint ep;
                MakeRawHttpRequest(&sample->request, &req_header, ep, &req_body);
                sample->submit(start_parse_us);
            }
        } else {
            req_body.clear();
        }
    } else if (!imsg_guard->read_body_progressively()) {
        // A http server, just keep content as it is. Progressive requests
        // already installed the readable progressive attachment up front.
        cntl->request_attachment().swap(req_body);
    }

    google::protobuf::Closure* done = new HttpResponseSenderAsDone(&resp_sender);
    imsg_guard.reset();  // optional, just release resource ASAP

    if (span) {
        span->set_start_callback_us(butil::cpuwide_time_us());
        span->AsParent();
    }
    if (!FLAGS_usercode_in_pthread) {
        return svc->CallMethod(method, cntl, req, res, done);
    }
    if (BeginRunningUserCode()) {
        svc->CallMethod(method, cntl, req, res, done);
        return EndRunningUserCodeInPlace();
    } else {
        return EndRunningCallMethodInPool(svc, method, cntl, req, res, done);
    }
}

bool ParseHttpServerAddress(butil::EndPoint* point, const char* server_addr_and_port) {
    std::string scheme;
    std::string host;
    int port = -1;
    if (ParseURL(server_addr_and_port, &scheme, &host, &port) != 0) {
        LOG(ERROR) << "Invalid address=`" << server_addr_and_port << '\'';
        return false;
    }
    if (scheme.empty() || scheme == "http") {
        if (port < 0) {
            port = 80;
        }
    } else if (scheme == "https") {
        if (port < 0) {
            port = 443;
        }
    } else {
        LOG(ERROR) << "Invalid scheme=`" << scheme << '\'';
        return false;
    }
    if (str2endpoint(host.c_str(), port, point) != 0 &&
        hostname2endpoint(host.c_str(), port, point) != 0) {
        LOG(ERROR) << "Invalid host=" << host << " port=" << port;
        return false;
    }
    return true;
}

const std::string& GetHttpMethodName(
    const google::protobuf::MethodDescriptor*,
    const Controller* cntl) {
    const std::string& path = cntl->http_request().uri().path();
    return !path.empty() ? path : common->DEFAULT_PATH;
}

void HttpContext::CheckProgressiveRead(const void* arg, Socket *socket) {
    if (arg == nullptr || !((Server *)arg)->has_progressive_read_method()) {
        // arg == nullptr indicates not in server-end
        return;
    }
    Server* const server = (Server *)arg;
    // http_master_service handles non-internal-port requests directly from
    // request_attachment() in ProcessHttpRequest() without a progressive
    // reader; wait for the full body before dispatch in that case.
    if (server->options().http_master_service &&
        !IsInternalPort(*server, socket->local_side())) {
        return;
    }
    const Server::MethodProperty *const sp = FindMethodPropertyByURI(
        header().uri().path(), server,
        const_cast<std::string *>(&header().unresolved_path()));
    if (sp != nullptr && sp->params.enable_progressive_read &&
        !MethodConvertsBodyToPb(sp)) {
        set_read_body_progressively(true);
        socket->read_will_be_progressive(CONNECTION_TYPE_SHORT);
    }
}

}  // namespace policy
} // namespace brpc
