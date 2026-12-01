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


#ifndef BRPC_CONTROLLER_H
#define BRPC_CONTROLLER_H

// To brpc developers: This is a header included by user, don't depend
// on internal structures, use opaque pointers instead.

#include <functional>                          // std::function
#include <gflags/gflags.h>                     // Users often need gflags
#include <string>
#include <memory>
#include "butil/config.h"
#include "butil/intrusive_ptr.hpp"             // butil::intrusive_ptr
#include "bthread/errno.h"                     // Redefine errno
#include "butil/endpoint.h"                    // butil::EndPoint
#include "butil/iobuf.h"                       // butil::IOBuf
#if BRPC_WITH_GDR
#include "butil/gpu/gpu_buf.h"                 // butil::GpuBuf
#endif  // BRPC_WITH_GDR
#include "bthread/types.h"                     // bthread_id_t
#include "brpc/options.pb.h"                   // CompressType
#include "brpc/errno.pb.h"                     // error code
#include "brpc/http_header.h"                  // HttpHeader
#include "brpc/authenticator.h"                // AuthContext
#include "brpc/socket_id.h"                    // SocketId
#include "brpc/stream.h"                       // StreamId
#include "brpc/stream_creator.h"               // StreamCreator
#include "brpc/protocol.h"                     // Protocol
#include "brpc/traceprintf.h"
#include "brpc/reloadable_flags.h"
#include "brpc/closure_guard.h"                // User often needs this
#include "brpc/callback.h"
#include "brpc/progressive_attachment.h"       // ProgressiveAttachment
#include "brpc/progressive_reader.h"           // ProgressiveReader
#include "brpc/grpc.h"
#include "brpc/kvmap.h"
#include "brpc/rpc_dump.h"

// EAUTH is defined in MAC
#ifndef EAUTH
#define EAUTH ERPCAUTH
#endif

extern "C" {
#ifndef USE_MESALINK
struct x509_st;
#else
#include <mesalink/openssl/x509.h>
#define x509_st X509
#endif
}

namespace brpc {
namespace flatbuffers {
class MethodDescriptor;
}
class Span;
class Server;
class SharedLoadBalancer;
class ExcludedServers;
class RPCSender;
class StreamSettings;
class MongoContext;
class RetryPolicy;
class BackupRequestPolicy;
class InputMessageBase;
class ThriftStub;
namespace policy {
class OnServerStreamCreated;
void ProcessMongoRequest(InputMessageBase*);
void ProcessThriftRequest(InputMessageBase*);
}
namespace schan {
class Sender;
class SubDone;
}

// For serializing/parsing from idl services.
struct IdlNames {
    const char* request_name;  // must be string-constant
    const char* response_name; // must be string-constant
};

extern const IdlNames idl_single_req_single_res;
extern const IdlNames idl_single_req_multi_res;
extern const IdlNames idl_multi_req_single_res;
extern const IdlNames idl_multi_req_multi_res;

// The identifier to be associated with a RPC call.
typedef bthread_id_t CallId;

// Styles for stopping progressive attachment.
enum StopStyle {
    FORCE_STOP,
    WAIT_FOR_STOP,
};

const int32_t UNSET_MAGIC_NUM = -123456789;

// If a controller wants to reserve the sending socket after the RPC (used by
// mysql transactions for connection affinity), set BIND_SOCK_RESERVE; later RPCs
// reuse it via BIND_SOCK_USE.
enum BindSockAction {
    BIND_SOCK_RESERVE,
    BIND_SOCK_USE,
    BIND_SOCK_NONE,
};

typedef butil::FlatMap<std::string, std::string> UserFieldsMap;

// A Controller mediates a single method call. The primary purpose of
// the controller is to provide a way to manipulate settings per RPC-call 
// and to find out about RPC-level errors.
class Controller : public google::protobuf::RpcController/*non-copyable*/ {
friend class Channel;
friend class ParallelChannel;
friend class ParallelChannelDone;
friend class ControllerPrivateAccessor;
friend class ServerPrivateAccessor;
friend class SelectiveChannel;
friend class ThriftStub;
friend class schan::Sender;
friend class schan::SubDone;
friend class policy::OnServerStreamCreated;
friend int StreamCreate(StreamId*, Controller&, const StreamOptions*);
friend int StreamCreate(StreamIds&, int, Controller&, const StreamOptions*);
friend int StreamAccept(StreamId*, Controller&, const StreamOptions*);
friend int StreamAccept(StreamIds&, Controller&, const StreamOptions*);
friend void policy::ProcessMongoRequest(InputMessageBase*);
friend void policy::ProcessThriftRequest(InputMessageBase*);
    // << Flags >>
    static const uint32_t FLAGS_IGNORE_EOVERCROWDED = 1;
    static const uint32_t FLAGS_SECURITY_MODE = (1 << 1);
    static const uint32_t FLAGS_ADDED_CONCURRENCY = (1 << 2);
    static const uint32_t FLAGS_READ_PROGRESSIVELY = (1 << 3);
    static const uint32_t FLAGS_PROGRESSIVE_READER = (1 << 4);
    static const uint32_t FLAGS_BACKUP_REQUEST = (1 << 5);
    // Whether set_request_checksum_type()'s checksum also covers the
    // attachment. See set_request_checksum_attachment().
    static const uint32_t FLAGS_REQUEST_CHECKSUM_WITH_ATTACHMENT = (1 << 6);
    // Let _done delete the correlation_id, used by combo channels to
    // make lifetime of the correlation_id more flexible.
    static const uint32_t FLAGS_DESTROY_CID_IN_DONE = (1 << 7);
    static const uint32_t FLAGS_CLOSE_CONNECTION = (1 << 8);
    static const uint32_t FLAGS_LOG_ID = (1 << 9); // log_id is set
    static const uint32_t FLAGS_REQUEST_CODE = (1 << 10);
    static const uint32_t FLAGS_PB_BYTES_TO_BASE64 = (1 << 11);
    static const uint32_t FLAGS_ALLOW_DONE_TO_RUN_IN_PLACE = (1 << 12);
    static const uint32_t FLAGS_USED_BY_RPC = (1 << 13);
    // Reserve/reuse the sending socket after the RPC (mysql transactions).
    // The two bits encode BindSockAction: neither=BIND_SOCK_NONE,
    // RESERVE bit=BIND_SOCK_RESERVE, USE bit=BIND_SOCK_USE.
    static const uint32_t FLAGS_BIND_SOCK_RESERVE = (1 << 14);
    static const uint32_t FLAGS_BIND_SOCK_USE = (1 << 15);
    static const uint32_t FLAGS_PB_JSONIFY_EMPTY_ARRAY = (1 << 16);
    static const uint32_t FLAGS_ENABLED_CIRCUIT_BREAKER = (1 << 17);
    static const uint32_t FLAGS_ALWAYS_PRINT_PRIMITIVE_FIELDS = (1 << 18);
    static const uint32_t FLAGS_HEALTH_CHECK_CALL = (1 << 19);
    static const uint32_t FLAGS_PB_SINGLE_REPEATED_TO_ARRAY = (1 << 20);
    static const uint32_t FLAGS_MANAGE_HTTP_BODY_ON_ERROR = (1 << 21);
    static const uint32_t FLAGS_WRITE_TO_SOCKET_IN_BACKGROUND = (1 << 22);
    static const uint32_t FLAGS_ENDING_RPC = (1 << 23);
    // Whether set_response_checksum_type()'s checksum also covers the
    // attachment. See set_response_checksum_attachment().
    static const uint32_t FLAGS_RESPONSE_CHECKSUM_WITH_ATTACHMENT = (1 << 24);

public:
    struct Inheritable {
        Inheritable() : log_id(0) {}
        void Reset() {
            log_id = 0;
            request_id.clear();
        }

        uint64_t log_id;
        std::string request_id;
    };

public:
    Controller();
    Controller(const Inheritable& parent_ctx);
    ~Controller();
    
    // ------------------------------------------------------------------
    //                      Client-side methods
    // These calls shall be made from the client side only.  Their results
    // are undefined on the server side (may crash).
    // ------------------------------------------------------------------

    // Set/get the maximum idle interval in milliseconds between body parts of
    // an HTTP/1.x response read progressively. A non-positive value disables
    // the timeout. The timer starts when ReadProgressiveAttachmentBy() is
    // called.
    void set_progressive_read_timeout_ms(int32_t progressive_read_timeout_ms);
    int32_t progressive_read_timeout_ms() const { return _progressive_read_timeout_ms; }

    // Set/get timeout in milliseconds for the RPC call. Use
    // ChannelOptions.timeout_ms on unset.
    void set_timeout_ms(int64_t timeout_ms);
    int64_t timeout_ms() const { return _timeout_ms; }

    // Set/get the delay to send backup request in milliseconds. Use
    // ChannelOptions.backup_request_ms on unset.
    void set_backup_request_ms(int64_t timeout_ms);
    void set_backup_request_policy(BackupRequestPolicy* policy) {
        _backup_request_policy = policy;
    }
    int64_t backup_request_ms() const;

    // Set/get maximum times of retrying. Use ChannelOptions.max_retry on unset.
    // <=0 means no retry.
    // Conditions of retrying:
    //   * The connection is broken. No retry if the connection is still on.
    //     Use backup_request if you want to issue another request after some
    //     time.
    //   * Not timed out.
    //   * retried_count() < max_retry().
    //   * Retry may work for the error. E.g. No retry when the request is
    //     incorrect (EREQUEST), retrying is pointless.
    void set_max_retry(int max_retry);
    int max_retry() const { return _max_retry; }

    // Get number of retries.
    int retried_count() const { return _current_call.nretry; }

    // True if a backup request was sent during the RPC.
    bool has_backup_request() const { return has_flag(FLAGS_BACKUP_REQUEST); }

    // This function has different meanings in client and server side.
    // In client side it gets latency of the RPC call. While in server side,
    // it gets queue time before server processes the RPC call.
    int64_t latency_us() const {
        if (_end_time_us == UNSET_MAGIC_NUM) {
            return butil::cpuwide_time_us() - _begin_time_us;
        }
        return _end_time_us - _begin_time_us;
    }

    // Response of the RPC call (passed to CallMethod)
    google::protobuf::Message* response() const { return _response; }

    // An identifier to send to server along with request. This is widely used
    // throughout baidu's servers to tag a searching session (a series of
    // queries following the topology of servers) with a same log_id.
    void set_log_id(uint64_t log_id);

    void set_request_id(std::string request_id) { _inheritable.request_id = request_id; }

    // Set type of service: http://en.wikipedia.org/wiki/Type_of_service
    // Current implementation has limits: If the connection is already
    // established, this setting has no effect until the connection is broken
    // and re-connected. And because of connection sharing, setting different
    // tos to a single connection is undefined.
    void set_type_of_service(short tos) { _tos = tos; }

    // Set type of connections for sending RPC.
    // Use ChannelOptions.connection_type on unset.
    void set_connection_type(ConnectionType type) { _connection_type = type; }

    // Set compression method for request.
    void set_request_compress_type(CompressType t) { _request_compress_type = t; }

    // Set checksum type for request.
    void set_request_checksum_type(ChecksumType t) { _request_checksum_type = t; }

    // Whether the request's checksum (see set_request_checksum_type) also
    // covers the attachment, in addition to the serialized body. Defaults
    // to false (checksum covers body only), preserving the pre-existing
    // behavior. This setting is sent to the peer along with the request so
    // that it recomputes the checksum over the same range; it is meaningless
    // (and rejected, see baidu_rpc_protocol.cpp) together with
    // request_will_be_read_progressively() since the attachment is not
    // fully buffered before the checksum must be verified.
    // NOTE: Only enable this if the peer is known to understand the
    // checksum_with_attachment field (baidu_std protocol). An older peer
    // silently ignores the field and verifies against the body only, which
    // will then mismatch the body+attachment checksum computed here.
    void set_request_checksum_attachment(bool with_attachment) {
        set_flag(FLAGS_REQUEST_CHECKSUM_WITH_ATTACHMENT, with_attachment);
    }

    // Required by some load balancers.
    void set_request_code(uint64_t request_code) {
        add_flag(FLAGS_REQUEST_CODE);
        _request_code = request_code;
    }
    bool has_request_code() const { return has_flag(FLAGS_REQUEST_CODE); }
    uint64_t request_code() const { return _request_code; }
    
    // Mutable header of http request.
    HttpHeader& http_request() {
        if (_http_request == nullptr) {
            _http_request = new HttpHeader;
        }
        return *_http_request;
    }
    bool has_http_request() const { return _http_request; }
    HttpHeader* release_http_request() {
        HttpHeader* const tmp = _http_request;
        _http_request = nullptr;
        return tmp;
    }

    UserFieldsMap* request_user_fields() {
        if (!_request_user_fields) {
            _request_user_fields = new UserFieldsMap;
        }
        return _request_user_fields;
    }

    bool has_request_user_fields() const { return _request_user_fields; }

    UserFieldsMap* response_user_fields() {
        if (!_response_user_fields) {
            _response_user_fields = new UserFieldsMap;
        }
        return _response_user_fields;
    }

    bool has_response_user_fields() const { return _response_user_fields; }

    // User attached data or body of http request, which is wired to network
    // directly instead of being serialized into protobuf messages.
    butil::IOBuf& request_attachment() { return _request_attachment; }

#if BRPC_WITH_GDR
    // Device-memory attachment of the request (GDR only). On the client side
    // the caller appends caller-registered device ranges before CallMethod;
    // brpc holds a reference to each range until the NIC finishes reading it.
    // Ranges appended with append_user_gpu_data_with_meta() carry an optional
    // deleter that brpc invokes once the last GpuBuf referencing the range is
    // gone (after the send completion for the WQE covering it, or without
    // sending anything if the RPC fails earlier); a null deleter marks a
    // borrowed range that brpc never releases, so the caller must keep it
    // alive on its own until Done().
    // On the server side (GDR receive path) this holds ALL attachment bytes
    // (the host attachment first, its length is the wire's attachment_size,
    // then the device attachment), as a borrowed view over brpc's GDR
    // pool blocks, valid only until Done() is called; the service copies the
    // host part back itself when needed (GpuBuf::copy_from_gpu over the
    // first attachment_size bytes). The attachment bytes bypass parsing,
    // compression and serialization; with checksum_with_attachment the device
    // bytes are D2H-copied by brpc and covered by the checksum.
    // NOTE on lifetime (same contract as the IOBuf attachments): the returned
    // reference is valid only until the Controller is Reset/destroyed, so do
    // not store the reference beyond Done(). A COPY of this GpuBuf is safe to
    // keep (same as IOBuf): it shares the underlying blocks via shared_ptr,
    // keeping them allocated (and thus their bytes unchanged) until the copy
    // goes away.
    butil::GpuBuf& request_device_attachment() { return _request_device_attachment; }
    const butil::GpuBuf& request_device_attachment() const { return _request_device_attachment; }
#endif  // BRPC_WITH_GDR

    ConnectionType connection_type() const { return _connection_type; }
    // Get the called method. May-be nullptr for non-pb services.
    const google::protobuf::MethodDescriptor* method() const { return _method; }
#if BRPC_WITH_FLATBUFFERS
    // Borrowed descriptor. The caller must keep it alive until the RPC ends.
    const flatbuffers::MethodDescriptor* flatbuffers_method() const {
        return _flatbuffers_method;
    }
#endif

    // Get the controllers for accessing sub channels in combo channels.
    // Ordinary channel:
    //   sub_count() is 0 and sub() is always nullptr.
    // ParallelChannel/PartitionChannel:
    //   sub_count() is #sub-channels and sub(i) is the controller for 
    //   accessing i-th sub channel inside ParallelChannel, if i is outside
    //    [0, sub_count() - 1], sub(i) is nullptr.
    //   NOTE: You must test sub() against nullptr, ALWAYS. Even if i is inside 
    //   range, sub(i) can still be nullptr:
    //   * the rpc call may fail and terminate before accessing the sub channel
    //   * the sub channel was skipped
    // SelectiveChannel/DynamicPartitionChannel:
    //   sub_count() is always 1 and sub(0) is the controller of successful
    //   or last call to sub channels.
    int sub_count() const;
    const Controller* sub(int index) const;

    // Get/own SampledRequest for sending dumped requests.
    // Deleted along with controller.
    void reset_sampled_request(SampledRequest* req);
    const SampledRequest* sampled_request() const { return _sampled_request; }
    SampledRequest* release_sampled_request();


    // Attach a StreamCreator to this RPC. Notice that the ownership of sc has
    // been transferred to cntl, and sc->DestroyStreamCreator() would be called
    // only once to destroy sc.
    void set_stream_creator(StreamCreator* sc);

    // Make the RPC end when the HTTP response has complete headers and let
    // user read the remaining body by using ReadProgressiveAttachmentBy().
    void response_will_be_read_progressively() { add_flag(FLAGS_READ_PROGRESSIVELY); }
    // Make the RPC end when the HTTP request has complete headers and let
    // user read the remaining body by using ReadProgressiveAttachmentBy().
    void request_will_be_read_progressively() { add_flag(FLAGS_READ_PROGRESSIVELY); }
    // True if response_will_be_read_progressively() was called.
    bool is_response_read_progressively() const { return has_flag(FLAGS_READ_PROGRESSIVELY); }

    // Read the remaining body after RPC:
    // - This function can only be called once.
    // - If user called response_will_be_read_progressively() but
    //   ReadProgressiveAttachmentBy(), controller will set a reader ignoring
    //   all bytes read before self's Reset() or dtor.
    // - If user did not call response_will_be_read_progressively() and calls
    //   ReadProgressiveAttachmentBy(), the reader is Destroyed() immediately.
    // - Any error occurred will destroy the reader by calling r->Destroy().
    // - r->Destroy() is guaranteed to be called once and only once.
    void ReadProgressiveAttachmentBy(ProgressiveReader* r);
    
    // True if ReadProgressiveAttachmentBy() was ever called successfully.
    bool has_progressive_reader() const { return has_flag(FLAGS_PROGRESSIVE_READER); }
    
    // RPC may fail with EOVERCROWDED if the socket to write is too full
    // (limited by -socket_max_unwritten_bytes). In some scenarios, user
    // may wish to suppress the error completely. To do this, call this
    // method before doing the RPC.
    void ignore_eovercrowded() { add_flag(FLAGS_IGNORE_EOVERCROWDED); }
    
    // Set if the field of bytes in protobuf message should be encoded
    // to base64 string in HTTP request.
    void set_pb_bytes_to_base64(bool f) { set_flag(FLAGS_PB_BYTES_TO_BASE64, f); }
    bool has_pb_bytes_to_base64() const { return has_flag(FLAGS_PB_BYTES_TO_BASE64); }

    // Set if the single repeated field in protobuf message should be encoded
    // as array when serialize/deserialize to/from json.
    void set_pb_single_repeated_to_array(bool f) { set_flag(FLAGS_PB_SINGLE_REPEATED_TO_ARRAY, f); }
    bool has_pb_single_repeated_to_array() const { return has_flag(FLAGS_PB_SINGLE_REPEATED_TO_ARRAY); }

    // Set if convert the repeated field that has no entry to a empty array
    // of json in HTTP response.
    void set_pb_jsonify_empty_array(bool f) { set_flag(FLAGS_PB_JSONIFY_EMPTY_ARRAY, f); }
    bool has_pb_jsonify_empty_array() const { return has_flag(FLAGS_PB_JSONIFY_EMPTY_ARRAY); }
    
    // Whether to always print primitive fields. By default proto3 primitive
    // fields with default values will be omitted in JSON output. For example, an
    // int32 field set to 0 will be omitted. Set this flag to true will override
    // the default behavior and print primitive fields regardless of their values.
    void set_always_print_primitive_fields(bool f) { set_flag(FLAGS_ALWAYS_PRINT_PRIMITIVE_FIELDS, f); }
    bool has_always_print_primitive_fields() const { return has_flag(FLAGS_ALWAYS_PRINT_PRIMITIVE_FIELDS); }
    

    // Tell RPC that done of the RPC can be run in the same thread where
    // the RPC is issued, otherwise done is always run in a different thread.
    // In current implementation, this option only affects RPC that fails
    // before sending the request.
    // This option is *rarely* needed by ordinary users. Don't set this option
    // if you don't know the consequences. Read implementions in channel.cpp
    // and controller.cpp to know more.
    void allow_done_to_run_in_place()
    { add_flag(FLAGS_ALLOW_DONE_TO_RUN_IN_PLACE); }
    // True iff above method was called.
    bool is_done_allowed_to_run_in_place() const
    { return has_flag(FLAGS_ALLOW_DONE_TO_RUN_IN_PLACE); }

    // Create a background KEEPWRITE bthread to write to socket when issuing
    // RPCs, instead of trying to write to socket once in calling thread (see
    // `Socket::StartWrite` in socket.cpp).
    // The socket write could take some time (several microseconds maybe), if
    // you cares about it and don't want the calling thread to be blocked, you
    // can set this flag.
    // Should provides better batch effect in situations like when you are
    // continually issuing lots of async RPC calls in only one thread.
    void set_write_to_socket_in_background(bool f) { set_flag(FLAGS_WRITE_TO_SOCKET_IN_BACKGROUND, f); }
    bool write_to_socket_in_background() const { return has_flag(FLAGS_WRITE_TO_SOCKET_IN_BACKGROUND); }

    // ------------------------------------------------------------------------
    //                      Server-side methods.
    // These calls shall be made from the server side only. Their results are
    // undefined on the client side (may crash).
    // ------------------------------------------------------------------------

    // Returns true if the client canceled the RPC or the connection has broken,
    // so the server may as well give up on replying to it. The server should still
    // call the final "done" callback.
    // Note: Reaching deadline of the RPC would not affect this function, which means
    // even if deadline has been reached, this function may still return false.
    bool IsCanceled() const override;

    // Asks that the given callback be called when the RPC is canceled or the
    // connection has broken.  The callback will always be called exactly once.
    // If the RPC completes without being canceled/broken connection, the callback
    // will be called after completion.  If the RPC has already been canceled/broken
    // when NotifyOnCancel() is called, the callback will be called immediately.
    //
    // NotifyOnCancel() must be called no more than once per request.
    void NotifyOnCancel(google::protobuf::Closure* callback) override;

    // Returns the authenticated result. nullptr if there is no authentication
    const AuthContext* auth_context() const { return _auth_context; }

    // Whether the underlying channel is using SSL
    bool is_ssl() const;

    // Get the peer certificate, which can be printed by ostream
    x509_st* get_peer_certificate() const;

    // Mutable header of http response.
    HttpHeader& http_response() {
        if (_http_response == nullptr) {
            _http_response = new HttpHeader;
        }
        return *_http_response;
    }
    bool has_http_response() const { return _http_response; }
    HttpHeader* release_http_response() {
        HttpHeader* const tmp = _http_response;
        _http_response = nullptr;
        return tmp;
    }
    
    // User attached data or body of http response, which is wired to network
    // directly instead of being serialized into protobuf messages.
    butil::IOBuf& response_attachment() { return _response_attachment; }

#if BRPC_WITH_GDR
    // Device-memory attachment of the response (GDR only). On the server side
    // the caller appends caller-registered device ranges before Done();
    // brpc holds a reference to each range until the NIC finishes reading it.
    // On the client side this is a borrowed view over brpc's GDR pool blocks
    // and is valid only until Done() is called. The device bytes bypass
    // parsing, compression and serialization; with checksum_with_attachment
    // the device bytes are D2H-copied by brpc and covered by the checksum.
    // NOTE on lifetime (same contract as the IOBuf attachments): the returned
    // reference is valid only until the Controller is Reset/destroyed, so do
    // not store the reference beyond Done(). A COPY of this GpuBuf is safe to
    // keep (same as IOBuf): it shares the underlying blocks via shared_ptr,
    // keeping them allocated (and thus their bytes unchanged) until the copy
    // goes away.
    butil::GpuBuf& response_device_attachment() { return _response_device_attachment; }
    const butil::GpuBuf& response_device_attachment() const { return _response_device_attachment; }
#endif  // BRPC_WITH_GDR

    // Response Body of a failed HTTP call is set to be ErrorText() by default,
    // even if response_attachment() is non-empty.
    // If this flag is true, the http body of a failed HTTP call will not be
    // replaced by ErrorText() and should be managed by user self.
    void manage_http_body_on_error(bool manage_or_not)
    { set_flag(FLAGS_MANAGE_HTTP_BODY_ON_ERROR, manage_or_not); }
    
    bool does_manage_http_body_on_error() const
    { return has_flag(FLAGS_MANAGE_HTTP_BODY_ON_ERROR); }

    // Create a ProgressiveAttachment to write (often after RPC).
    // If `stop_style' is FORCE_STOP, the underlying socket will be failed
    // immediately when the socket becomes idle or server is stopped.
    // Default value of `stop_style' is WAIT_FOR_STOP.
    butil::intrusive_ptr<ProgressiveAttachment>
    CreateProgressiveAttachment(StopStyle stop_style = WAIT_FOR_STOP);

    bool has_progressive_writer() const { return _wpa != nullptr; }

    // Set compression method for response.
    void set_response_compress_type(CompressType t) { _response_compress_type = t; }

    // Set checksum type for response.
    void set_response_checksum_type(ChecksumType t) { _response_checksum_type = t; }

    // Whether the response's checksum (see set_response_checksum_type) also
    // covers the attachment, in addition to the serialized body. See
    // set_request_checksum_attachment() for details; the same caveat about
    // progressive attachment reading applies here.
    void set_response_checksum_attachment(bool with_attachment) {
        set_flag(FLAGS_RESPONSE_CHECKSUM_WITH_ATTACHMENT, with_attachment);
    }
    
    // Non-zero when this RPC call is traced (by rpcz or rig).
    // NOTE: Only valid at server-side, always zero at client-side.
    uint64_t trace_id() const;
    uint64_t span_id() const;

    // Tell RPC to close the connection instead of sending back response.
    // If this controller was not SetFailed() before, ErrorCode() will be
    // set to ECLOSE.
    // NOTE: the underlying connection is not closed immediately.
    void CloseConnection(const char* reason_fmt, ...);

    // True if CloseConnection() was called.
    bool IsCloseConnection() const { return has_flag(FLAGS_CLOSE_CONNECTION); }

    // ServerOptions.security_mode is turned on, and the RPC is from
    // connections accepted from port (rather than internal_port)
    bool is_security_mode() const { return has_flag(FLAGS_SECURITY_MODE); }

    // The server running this RPC session.
    // Always nullptr at client-side.
    const Server* server() const { return _server; }

    // Get the data attached to current RPC session. The data is created by 
    // ServerOptions.session_local_data_factory and reused between different
    // RPC. If factory is nullptr, this method returns nullptr.
    void* session_local_data();

    // Get the data attached to a mongo session(practically a socket).
    MongoContext* mongo_session_data() { return _mongo_session_data.get(); }
    
    // -------------------------------------------------------------------
    //                      Both-side methods.
    // Following methods can be called from both client and server. But they
    // may have different or opposite semantics.
    // -------------------------------------------------------------------

    // Client-side: successful or last server called. Accessible from 
    // PackXXXRequest() in protocols.
    // Server-side: returns the client sending the request
    butil::EndPoint remote_side() const { return _remote_side; }
    
    // Client-side: the local address for talking with server, undefined until
    // this RPC succeeds (because the connection may not be established 
    // before RPC).
    // Server-side: the address that clients access.
    butil::EndPoint local_side() const { return _local_side; }

    // Protocol of the request sent by client or received by server.
    ProtocolType request_protocol() const { return _request_protocol; }

    // Resets the Controller to its initial state so that it may be reused in
    // a new call.  Must NOT be called while an RPC is in progress.
    void Reset() override {
        ResetNonPods();
        ResetPods();
    }
    
    // Causes Failed() to return true on the client side.  "reason" will be
    // incorporated into the message returned by ErrorText().
    // NOTE: Change http_response().status_code() according to `error_code'
    // as well if the protocol is HTTP. If you want to overwrite the 
    // status_code, call http_response().set_status_code() after SetFailed()
    // (rather than before SetFailed)
    void SetFailed(const std::string& reason) override;
    void SetFailed(int error_code, const char* reason_fmt, ...)
        __attribute__ ((__format__ (__printf__, 3, 4)));
    
    // After a call has finished, returns true if the RPC call failed.
    // The response to Channel is undefined when Failed() is true.
    // Calling Failed() before a call has finished is undefined.
    bool Failed() const override;

    // If Failed() is true, return description of the errors.
    // NOTE: ErrorText() != berror(ErrorCode()). 
    std::string ErrorText() const override;

    // Last error code. Equals 0 iff Failed() is false.
    // If there's retry, latter code overwrites former one.
    int ErrorCode() const { return _error_code; }

    // Getters:
    const Inheritable& inheritable() { return _inheritable; }
    bool has_log_id() const { return has_flag(FLAGS_LOG_ID); }
    uint64_t log_id() const { return _inheritable.log_id; }
    const std::string& request_id() const { return _inheritable.request_id; }
    CompressType request_compress_type() const { return _request_compress_type; }
    CompressType response_compress_type() const { return _response_compress_type; }
    ChecksumType request_checksum_type() const { return _request_checksum_type; }
    ChecksumType response_checksum_type() const { return _response_checksum_type; }
    bool request_checksum_attachment() const { return has_flag(FLAGS_REQUEST_CHECKSUM_WITH_ATTACHMENT); }
    bool response_checksum_attachment() const { return has_flag(FLAGS_RESPONSE_CHECKSUM_WITH_ATTACHMENT); }
    const HttpHeader& http_request() const 
    { return _http_request != nullptr ? *_http_request : DefaultHttpHeader(); }
    
    const HttpHeader& http_response() const
    { return _http_response != nullptr ? *_http_response : DefaultHttpHeader(); }

    const butil::IOBuf& request_attachment() const { return _request_attachment; }
    const butil::IOBuf& response_attachment() const { return _response_attachment; }

    // Get the object to write key/value which will be flushed into
    // LOG(INFO) when this controller is deleted.
    KVMap& SessionKV();
    
    // Flush SessionKV() into `os'
    void FlushSessionKV(std::ostream& os);

    // Contextual prefixes for LOGD/LOGI/LOGW/LOGE/LOGF macros
    class LogPrefixDummy {
    public:
        LogPrefixDummy(const Controller* cntl) : _cntl(cntl) {}
        void DoPrintLogPrefix(std::ostream& os) const { _cntl->DoPrintLogPrefix(os); }
    private:
        const Controller* _cntl;
    };
    friend class LogPrefixDummy;
    LogPrefixDummy LogPrefix() const { return LogPrefixDummy(this); }

    // Return true if the remote side creates a stream.
    bool has_remote_stream() { return _remote_stream_settings != nullptr; }

    // The id to cancel RPC call or join response.
    CallId call_id();

    // Get/set idl names. Notice that the names must be string-constant.
    // int32_t Echo(EchoRequest req, EchoResponse res);
    //                           ^                 ^
    //                       request_name      response_name
    void set_idl_names(const IdlNames& names) { _idl_names = names; }
    IdlNames idl_names() const { return _idl_names; }

    // Get/set idl result. The type is limited to be integral.
    // int32_t Echo(EchoRequest req, EchoResponse res);
    //    ^
    //  result
    void set_idl_result(int64_t result) { _idl_result = result; }
    int64_t idl_result() const { return _idl_result; }

    const std::string& thrift_method_name() { return _thrift_method_name; }

    // Get sock option. .e.g get vip info through ttm kernel module hook,
    int GetSockOption(int level, int optname, void* optval, socklen_t* optlen);

    // Get deadline of this RPC (since the Epoch in microseconds).
    // -1 means no deadline.
    int64_t deadline_us() const { return _deadline_us; }

    using AfterRpcRespFnType = std::function<void(Controller* cntl,
                                               const google::protobuf::Message* req,
                                               const google::protobuf::Message* res)>;

    void set_after_rpc_resp_fn(AfterRpcRespFnType&& fn) { _after_rpc_resp_fn = fn; }

    void CallAfterRpcResp(const google::protobuf::Message* req, const google::protobuf::Message* res);

    void set_request_content_type(ContentType type) {
        _request_content_type = type;
    }
    ContentType request_content_type() const {
        return _request_content_type;
    }

    void set_response_content_type(ContentType type) {
        _response_content_type = type;
    }
    ContentType response_content_type() const {
        return _response_content_type;
    }

    // If brpc acts as a server, this interface exposes the time when the RPC was received from the
    // socket. This function can be used in scenarios where the user code needs to understand the RPC
    // reception time, such as for precise control of timeouts. Users will require timing to start
    // from the receipt of the RPC. When the user processing function starts to handle the RPC, if
    // it is found that the RPC has timed out, it will be directly discarded
    void set_rpc_received_us(int64_t received_us) { _rpc_received_us = received_us; }

    // Get the received time of RPC (in microseconds), if the returned value is 0, it means that
    // the received time of RPC is not recorded in the controller.
    int64_t get_rpc_received_us() const { return _rpc_received_us; }

private:
    struct CompletionInfo {
        CallId id;           // call_id of the corresponding request
        bool responded;      // triggered by a response rather than other errors
    };

    // Call this method when receiving response/failure. If RPC failed,
    // it will try to retry this RPC. Otherwise, it calls user `done'
    // if it exists and destroys the correlation_id. Note that
    // the correlation_id MUST have been locked before this call.
    // Parameter `new_bthread':
    // false - Run this function in the current bthread/pthread. Note that
    //         it could last for a long time or even block the caller (as
    //         it contains user's `done')
    // true  - Creates a new bthread to run this function and returns to
    //         the caller immediately
    // Parameter `id':
    //         It will be used to checked against `_correlation_id' and
    //         `_current_call.nretry'. If not matched, nothing will happen,
    //         which means this event has been processed before
    // Parameter `saved_error':
    //         If the above check failed, `_error_code' will be reverted to this
    void OnVersionedRPCReturned(const CompletionInfo&,
                                bool new_bthread, int saved_error);

    static void* RunEndRPC(void* arg);
    void EndRPC(const CompletionInfo&);

    static int HandleSocketFailed(bthread_id_t, void* data, int error_code,
                                  const std::string& error_text);
    void HandleSendFailed();

    static int RunOnCancel(bthread_id_t, void* data, int error_code);
    
    void set_auth_context(const AuthContext* ctx);

    // MongoContext is created by ParseMongoRequest when the first msg comes
    // over a socket, then stored in MongoContextMessage of the socket. cntl
    // gets a shared reference of the data in PocessMongoRequest. When socket
    // is recycled, the container, AKA MongoContextMessage is destroyed, which
    // has no infuluence on the cntl(s) who already gets the shared reference
    // of the MongoContext. The MongoContext will not be recycled until both
    // the container(MongoContextMessage) and all related cntl(s) are recycled.
    void set_mongo_session_data(MongoContext* data);

    // Reset POD/non-POD fields.
    void ResetPods();
    void ResetNonPods();

    void StartCancel() override;

    // Using fixed start_realtime_us (microseconds since the Epoch) gives
    // more accurate deadline.
    void IssueRPC(int64_t start_realtime_us);

    struct ClientSettings {
        int32_t timeout_ms;
        int32_t backup_request_ms;
        BackupRequestPolicy* backup_request_policy;
        int max_retry;
        int32_t tos;
        ConnectionType connection_type;         
        CompressType request_compress_type;
        ChecksumType request_checksum_type;
        bool request_checksum_with_attachment;
        uint64_t log_id;
        bool has_request_code;
        int64_t request_code;
    };

    void SaveClientSettings(ClientSettings*) const;
    void ApplyClientSettings(const ClientSettings&);
 
    bool FailedInline() const { return _error_code; }

    CallId get_id(int nretry) const {
        CallId id = { _correlation_id.value + nretry + 1 };
        return id;
    }

    // Tell RPC that this particular call is used to do health check.
    bool is_health_check_call() const { return has_flag(FLAGS_HEALTH_CHECK_CALL); }

public:
    CallId current_id() const {
        CallId id = { _correlation_id.value + _current_call.nretry + 1 };
        return id;
    }
private:
    
    // Append server information to `_error_text'
    void AppendServerIdentiy();

    // Contexts for tracking and ending a sent request.
    // One RPC to a channel may send several requests due to retrying.
    struct Call {
        Call() { Reset(); }
        Call(Call*); //move semantics
        ~Call();
        void Reset();
        void OnComplete(Controller* c, int error_code, bool responded, bool end_of_rpc);

        int nretry;                     // sent in nretry-th retry.
        bool need_feedback;             // The LB needs feedback.
        bool enable_circuit_breaker;    // The channel enabled circuit_breaker
        bool touched_by_stream_creator; 
        SocketId peer_id;               // main server id
        int64_t begin_time_us;          // sent real time.
        // The actual `Socket' for sending RPC. It's socket id will be
        // exactly the same as `peer_id' if `_connection_type' is
        // CONNECTION_TYPE_SINGLE. Otherwise, it may be a temporary
        // socket fetched from socket pool
        SocketUniquePtr sending_sock;
        // How sending_sock is treated when this call completes, must be set
        // in every constructor and Reset(). See BindSockAction.
        BindSockAction bind_sock_action;
        StreamUserData* stream_user_data;
    };

    void HandleStreamConnection(Socket *host_socket);

    bool SingleServer() const { return _single_server_id != INVALID_SOCKET_ID; }

    void SubmitSpan();

    void OnRPCBegin(int64_t begin_time_us) {
        _begin_time_us = begin_time_us;
        // make latency_us() return 0 when RPC is not over
        _end_time_us = begin_time_us;
    }

    void OnRPCEnd(int64_t end_time_us);

    static void RunDoneInBackupThread(void*);
    void DoneInBackupThread();

    // Utilities for manipulating _flags
    inline void add_flag(uint32_t f) { _flags |= f; }
    inline void clear_flag(uint32_t f) { _flags &= ~f; }
    inline void set_flag(uint32_t f, bool t)
    { return t ? add_flag(f) : clear_flag(f); }
    inline bool has_flag(uint32_t f) const { return _flags & f; }

    // BindSockAction stored in the FLAGS_BIND_SOCK_* bits of _flags instead
    // of a dedicated member.
    void set_bind_sock_action(BindSockAction action) {
        clear_flag(FLAGS_BIND_SOCK_RESERVE | FLAGS_BIND_SOCK_USE);
        if (action == BIND_SOCK_RESERVE) {
            add_flag(FLAGS_BIND_SOCK_RESERVE);
        } else if (action == BIND_SOCK_USE) {
            add_flag(FLAGS_BIND_SOCK_USE);
        }
    }
    BindSockAction bind_sock_action() const {
        if (has_flag(FLAGS_BIND_SOCK_RESERVE)) {
            return BIND_SOCK_RESERVE;
        }
        if (has_flag(FLAGS_BIND_SOCK_USE)) {
            return BIND_SOCK_USE;
        }
        return BIND_SOCK_NONE;
    }

    void set_used_by_rpc() { add_flag(FLAGS_USED_BY_RPC); }
    bool is_used_by_rpc() const { return has_flag(FLAGS_USED_BY_RPC); }

    bool has_enabled_circuit_breaker() const { 
        return has_flag(FLAGS_ENABLED_CIRCUIT_BREAKER); 
    }

    bool is_ending_rpc() const { return has_flag(FLAGS_ENDING_RPC); }

    std::string& protocol_param() { return _thrift_method_name; }
    const std::string& protocol_param() const { return _thrift_method_name; }

    void DoPrintLogPrefix(std::ostream& os) const;

private:
    // NOTE: align and group fields to make Controller as compact as possible.

    std::shared_ptr<Span> _span;
    uint32_t _flags; // all boolean fields inside Controller
    int32_t _error_code;
    std::string _error_text;
    butil::EndPoint _remote_side;
    butil::EndPoint _local_side;
    
    void* _session_local_data;
    const Server* _server;
    bthread_id_t _oncancel_id;
    const AuthContext* _auth_context;        // Authentication result
    butil::intrusive_ptr<MongoContext> _mongo_session_data;
    SampledRequest* _sampled_request;

    ProtocolType _request_protocol;
    // Some of them are copied from `Channel' which might be destroyed
    // after CallMethod.
    int _max_retry;
    const RetryPolicy* _retry_policy;
    // Synchronization object for one RPC call. It remains unchanged even
    // when retry happens. Synchronous RPC will wait on this id.
    CallId _correlation_id;

    ConnectionType _connection_type;

    // Used by ParallelChannel
    int _fail_limit;
    
    uint32_t _pipelined_count;

    // [Timeout related]
    int32_t _timeout_ms;
    int32_t _connect_timeout_ms;
    int32_t _backup_request_ms;
    int32_t _progressive_read_timeout_ms;
    SocketId _progressive_read_socket_id;
    // Priority: `_backup_request_policy' > `_backup_request_ms'.
    BackupRequestPolicy* _backup_request_policy;
    // If this rpc call has retry/backup request,this var save the real timeout for current call
    int64_t _real_timeout_ms;
    // Deadline of this RPC (since the Epoch in microseconds).
    int64_t _deadline_us;
    // Timer registered to trigger RPC timeout event
    bthread_timer_t _timeout_id;

    // Begin/End time of a single RPC call (since Epoch in microseconds)
    int64_t _begin_time_us;
    int64_t _end_time_us;
    short _tos;    // Type of service.
    // The index of parse function which `InputMessenger' will use
    int _preferred_index;
    CompressType _request_compress_type;
    CompressType _response_compress_type;
    ChecksumType _request_checksum_type;
    ChecksumType _response_checksum_type;
    std::string _checksum_value;
    Inheritable _inheritable;
    int _pchan_sub_count;
    google::protobuf::Message* _response;
    google::protobuf::Closure* _done;
    RPCSender* _sender;
    uint64_t _request_code;
    SocketId _single_server_id;
    butil::intrusive_ptr<SharedLoadBalancer> _lb;

    // for passing parameters to created bthread, don't modify it otherwhere.
    CompletionInfo _tmp_completion_info;
    
    Call _current_call;
    Call* _unfinished_call;
    ExcludedServers* _accessed;
    
    StreamCreator* _stream_creator;

    // Fields will be used when making requests
    Protocol::PackRequest _pack_request;
    const google::protobuf::MethodDescriptor* _method;
    // Declared whatever BRPC_WITH_FLATBUFFERS is, so the layout does not
    // depend on it. Always null when the option is OFF.
    const flatbuffers::MethodDescriptor* _flatbuffers_method;
    const Authenticator* _auth;
    butil::IOBuf _request_buf;
    IdlNames _idl_names;
    int64_t _idl_result;

    HttpHeader* _http_request;
    HttpHeader* _http_response;

    // User fields of baidu_std protocol.
    UserFieldsMap* _request_user_fields;
    UserFieldsMap* _response_user_fields;

    std::unique_ptr<KVMap> _session_kv;

    // Fields with large size but low access frequency 
    butil::IOBuf _request_attachment;
    butil::IOBuf _response_attachment;

#if BRPC_WITH_GDR
    butil::GpuBuf _request_device_attachment;
    butil::GpuBuf _response_device_attachment;
#endif  // BRPC_WITH_GDR

    // Only SerializedRequest supports `_request_content_type'.
    ContentType _request_content_type;
    // Only SerializedResponse supports `_response_content_type'.
    ContentType _response_content_type;

    // Writable progressive attachment
    butil::intrusive_ptr<ProgressiveAttachment> _wpa;
    // Readable progressive attachment
    butil::intrusive_ptr<ReadableProgressiveAttachment> _rpa;

    // TODO: Replace following fields with StreamCreator
    // Defined at client side
    StreamIds _request_streams;
    // Defined at server side
    StreamIds _response_streams;
    // Defined at both sides
    StreamSettings *_remote_stream_settings;

    // Whether/how to reserve the sending socket after the RPC (mysql
    // transactions) is stored in the FLAGS_BIND_SOCK_* bits of _flags; see
    // set_bind_sock_action()/bind_sock_action(). The socket reserved by a
    // previous RPC and reused when the action is BIND_SOCK_USE:
    SocketUniquePtr _bind_sock;
    // Opaque per-RPC slot a protocol codec may use to carry typed state from
    // serialize_request to pack_request/parse (e.g. the mysql prepared-statement
    // stub). Not owned by Controller.
    void* _session_data;

    // Thrift method name, only used when thrift protocol enabled
    std::string _thrift_method_name;

    uint32_t _auth_flags;

    AfterRpcRespFnType _after_rpc_resp_fn;

    // The point in time when the rpc is read from the socket
    int64_t _rpc_received_us;
};

// Advises the RPC system that the caller desires that the RPC call be
// canceled. If the call is canceled, the "done" callback will still be
// called and the Controller will indicate that the call failed at that
// time.
void StartCancel(CallId id);

// Suspend until the RPC finishes.
void Join(CallId id);

// Get a global closure for doing nothing. Used in semi-synchronous
// RPC calls. Example:
//   stub1.method1(&cntl1, &request1, &response1, brpc::DoNothing());
//   stub2.method2(&cntl2, &request2, &response2, brpc::DoNothing());
//   ...
//   brpc::Join(cntl1.call_id());
//   brpc::Join(cntl2.call_id());
google::protobuf::Closure* DoNothing();

// Convert non-web symbols to web equivalence.
void WebEscape(const std::string& source, std::string* output);
std::string WebEscape(const std::string& source);

// True if Ctrl-C is ever pressed.
bool IsAskedToQuit();

// Send Ctrl-C to current process.
void AskToQuit();

std::ostream& operator<<(std::ostream& os, const Controller::LogPrefixDummy& p);

} // namespace brpc

// Print contextual logs prefixed with "@rid=REQUEST_ID" which marks a session
// and eases debugging. The REQUEST_ID is carried in http/rpc request or 
// inherited from another controller.
// As a server:
//   Call CLOG*(cntl) << ... to log instead of LOG(*) << ..
// As a client:
//   Inside a service:
//     Use Controller(service_cntl->inheritable()) to create controllers which 
//     inherit session info from the service's requests
//   Standalone brpc client:
//     Set cntl->set_request_id(REQUEST_ID);
//   Standalone http client:
//     Set header 'X-REQUEST-ID'
#define CLOGD(cntl) LOG(DEBUG) << (cntl)->LogPrefix()
#define CLOGI(cntl) LOG(INFO) << (cntl)->LogPrefix()
#define CLOGW(cntl) LOG(WARNING) << (cntl)->LogPrefix()
#define CLOGE(cntl) LOG(ERROR) << (cntl)->LogPrefix()
#define CLOGF(cntl) LOG(FATAL) << (cntl)->LogPrefix()
#define CVLOG(v, cntl) VLOG(v) << (cntl)->LogPrefix()

#endif  // BRPC_CONTROLLER_H
