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


#include <arpa/inet.h>                               // inet_pton
#include <inttypes.h>
#include <google/protobuf/descriptor.h>
#include <gflags/gflags.h>
#include <memory>
#include "butil/time.h"                              // milliseconds_from_now
#include "butil/logging.h"
#include "butil/third_party/murmurhash3/murmurhash3.h"
#include "butil/strings/string_util.h"
#include "bthread/unstable.h"                        // bthread_timer_add
#include "brpc/socket_map.h"                         // SocketMapInsert
#include "brpc/compress.h"
#include "brpc/global.h"
#include "brpc/span.h"
#include "brpc/details/load_balancer_with_naming.h"
#include "brpc/controller.h"
#include "brpc/channel.h"
#include "brpc/serialized_request.h"
#include "brpc/serialized_response.h"
#include "brpc/details/usercode_backup_pool.h"       // TooManyUserCode
#include "brpc/rdma/rdma_helper.h"
#include "brpc/policy/esp_authenticator.h"
#include "brpc/transport_factory.h"
#include "brpc/details/controller_private_accessor.h"
#include "brpc/details/ssl_helper.h"
#if BRPC_WITH_FLATBUFFERS
#include "brpc/flatbuffers/message.h"
#include "brpc/flatbuffers/service.h"
#endif

namespace brpc {

DECLARE_bool(enable_rpcz);
DECLARE_bool(usercode_in_pthread);
DEFINE_string(health_check_path, "", "Http path of health check call."
    "By default health check succeeds if the server is connectable."
    "If this flag is set, health check is not completed until a http "
    "call to the path succeeds within -health_check_timeout_ms(to make "
    "sure the server functions well).");
DEFINE_int32(health_check_timeout_ms, 500, "The timeout for both establishing "
    "the connection and the http call to -health_check_path over the connection");

ChannelOptions::ChannelOptions()
    : connect_timeout_ms(200)
    , timeout_ms(500)
    , backup_request_ms(-1)
    , max_retry(3)
    , enable_circuit_breaker(false)
    , protocol(PROTOCOL_BAIDU_STD)
    , connection_type(CONNECTION_TYPE_UNKNOWN)
    , succeed_without_server(true)
    , log_succeed_without_server(true)
    , socket_mode(SOCKET_MODE_TCP)
    , auth(nullptr)
    , backup_request_policy(nullptr)
    , retry_policy(nullptr)
    , ns_filter(nullptr)
{}

ChannelSSLOptions* ChannelOptions::mutable_ssl_options() {
    if (!_ssl_options) {
        _ssl_options.reset(new ChannelSSLOptions);
    }
    return _ssl_options.get();
}

ChannelSignature Channel::ComputeChannelSignature(const ChannelOptions& opt) {
    if (opt.socket_mode == SOCKET_MODE_TCP && opt.auth == nullptr &&
        !opt.has_ssl_options() &&
        opt.client_host.empty() &&
        opt.device_name.empty() &&
        opt.connection_group.empty() &&
        opt.hc_option.health_check_path.empty()) {
        // Returning zeroized result by default is more intuitive for users.
        return ChannelSignature();
    }
    uint32_t socket_mode = static_cast<uint32_t>(opt.socket_mode);
    uint32_t seed = 0;
    std::string buf;
    buf.reserve(1024);
    butil::MurmurHash3_x64_128_Context mm_ctx;
    do {
        buf.clear();
        butil::MurmurHash3_x64_128_Init(&mm_ctx, seed);

        // Separate socket reuse by transport mode with a fixed-width prefix.
        buf.append(reinterpret_cast<const char*>(&socket_mode), sizeof(socket_mode));
        if (!opt.connection_group.empty()) {
            buf.append("|conng=");
            buf.append(opt.connection_group);
        }
        if (!opt.client_host.empty()) {
            buf.append("|clih=");
            buf.append(opt.client_host);
        }
        if (!opt.device_name.empty()) {
            buf.append("|devn=");
            buf.append(opt.device_name);
        }
        if (opt.auth) {
            buf.append("|auth=");
            buf.append((char*)&opt.auth, sizeof(opt.auth));
        }
        if (!opt.hc_option.health_check_path.empty()) {
            buf.append("|health_check_path=");
            buf.append(opt.hc_option.health_check_path);
            buf.append("|health_check_timeout_ms=");
            buf.append(std::to_string(opt.hc_option.health_check_timeout_ms));
        }
        if (opt.has_ssl_options()) {
            const ChannelSSLOptions& ssl = opt.ssl_options();
            buf.push_back('|');
            buf.append(ssl.ciphers);
            buf.push_back('|');
            buf.append(ssl.protocols);
            buf.push_back('|');
            buf.append(ssl.sni_name);
            const VerifyOptions& verify = ssl.verify;
            buf.push_back('|');
            buf.append((char*)&verify.verify_depth, sizeof(verify.verify_depth));
            buf.push_back('|');
            buf.append((char*)&verify.verify_mode, sizeof(verify.verify_mode));
            buf.push_back('|');
            buf.append(verify.ca_file_path);
            buf.push_back('|');
            buf.append(verify.expected_peer_name);
        } else {
            // All disabled ChannelSSLOptions are the same
        }
        butil::MurmurHash3_x64_128_Update(&mm_ctx, buf.data(), buf.size());
        buf.clear();
    
        if (opt.has_ssl_options()) {
            const CertInfo& cert = opt.ssl_options().client_cert;
            if (!cert.certificate.empty()) {
                // Certificate may be too long (PEM string) to fit into `buf'
                butil::MurmurHash3_x64_128_Update(
                    &mm_ctx, cert.certificate.data(), cert.certificate.size());
                butil::MurmurHash3_x64_128_Update(
                    &mm_ctx, cert.private_key.data(), cert.private_key.size());
            }
        }
        // sni_filters has no effect in ChannelSSLOptions
        ChannelSignature result;
        butil::MurmurHash3_x64_128_Final(result.data, &mm_ctx);
        if (result != ChannelSignature()) {
            // the empty result is reserved for default case and cannot
            // be used, increment the seed and retry.
            return result;
        }
        ++seed;
    } while (true);
}

Channel::Channel(ProfilerLinker)
    : _server_id(INVALID_SOCKET_ID)
    , _serialize_request(nullptr)
    , _pack_request(nullptr)
    , _get_method_name(nullptr)
    , _preferred_index(-1) {
}

Channel::~Channel() {
    if (_server_id != INVALID_SOCKET_ID) {
        const ChannelSignature sig = ComputeChannelSignature(_options);
        SocketMapRemove(SocketMapKey(_server_address, sig));
    }
}


int Channel::InitChannelOptions(const ChannelOptions* options) {
    if (options) {  // Override default options if user provided one.
        _options = *options;
    }
    const Protocol* protocol = FindProtocol(_options.protocol);
    if (nullptr == protocol || !protocol->support_client()) {
        LOG(ERROR) << "Channel does not support the protocol";
        return -1;
    }
    if (_options.hc_option.health_check_path.empty()) {
        _options.hc_option.health_check_path = FLAGS_health_check_path;
        _options.hc_option.health_check_timeout_ms = FLAGS_health_check_timeout_ms;
    }
    auto ret = TransportFactory::ContextInitOrDie(_options.socket_mode, false, &_options);
    if (ret != 0) {
        LOG(ERROR) << "Fail to initialize transport context for channel, ret=" << ret;
        return -1;
    }

    _serialize_request = protocol->serialize_request;
    _pack_request = protocol->pack_request;
    _get_method_name = protocol->get_method_name;

    // Check connection_type
    if (_options.connection_type == CONNECTION_TYPE_UNKNOWN) {
        // Save has_error which will be overridden in later assignments to
        // connection_type.
        const bool has_error = _options.connection_type.has_error();
        
        if (protocol->supported_connection_type & CONNECTION_TYPE_SINGLE) {
            _options.connection_type = CONNECTION_TYPE_SINGLE;
        } else if (protocol->supported_connection_type & CONNECTION_TYPE_POOLED) {
            _options.connection_type = CONNECTION_TYPE_POOLED;
        } else {
            _options.connection_type = CONNECTION_TYPE_SHORT;
        }
        if (has_error) {
            LOG(ERROR) << "Channel=" << this << " chose connection_type="
                       << _options.connection_type.name() << " for protocol="
                       << _options.protocol.name();
        }
    } else {
        if (!(_options.connection_type & protocol->supported_connection_type)) {
            LOG(ERROR) << protocol->name << " does not support connection_type="
                       << ConnectionTypeToString(_options.connection_type);
            return -1;
        }
    }

    _preferred_index = get_client_side_messenger()->FindProtocolIndex(_options.protocol);
    if (_preferred_index < 0) {
        LOG(ERROR) << "Fail to get index for protocol="
                   << _options.protocol.name();
        return -1;
    }

    if (_options.protocol == PROTOCOL_ESP) {
        if (_options.auth == nullptr) {
            _options.auth = policy::global_esp_authenticator();
        }
    }

    // Normalize connection_group
    std::string& cg = _options.connection_group;
    if (!cg.empty() && (::isspace(cg.front()) || ::isspace(cg.back()))) {
        butil::TrimWhitespace(cg, butil::TRIM_ALL, &cg);
    }

    return 0;
}

int Channel::Init(const char* server_addr_and_port,
                  const ChannelOptions* options) {
    if (_server_id != INVALID_SOCKET_ID || _lb != NULL) {
        LOG(ERROR) << "Channel=" << this << " has already been initialized";
        return -1;
    }
    GlobalInitializeOrDie();
    butil::EndPoint point;
    const AdaptiveProtocolType& ptype = (options ? options->protocol : _options.protocol);
    const Protocol* protocol = FindProtocol(ptype);
    if (protocol == nullptr || !protocol->support_client()) {
        LOG(ERROR) << "Channel does not support the protocol";
        return -1;
    }
    if (protocol->parse_server_address != nullptr) {
        if (!protocol->parse_server_address(&point, server_addr_and_port)) {
            LOG(ERROR) << "Fail to parse address=`" << server_addr_and_port << '\'';
            return -1;
        }
    } else {
        if (str2endpoint(server_addr_and_port, &point) != 0 &&
            hostname2endpoint(server_addr_and_port, &point) != 0) {
            // Many users called the wrong Init(). Print some log to save
            // our troubleshooting time.
            if (strstr(server_addr_and_port, "://")) {
                LOG(ERROR) << "Invalid address=`" << server_addr_and_port
                           << "'. Use Init(naming_service_name, "
                    "load_balancer_name, options) instead.";
            } else {
                LOG(ERROR) << "Invalid address=`" << server_addr_and_port << '\'';
            }
            return -1;
        }
    }
    return InitSingle(point, server_addr_and_port, options);
}

int Channel::Init(const char* server_addr, int port,
                  const ChannelOptions* options) {
    if (_server_id != INVALID_SOCKET_ID || _lb != NULL) {
        LOG(ERROR) << "Channel=" << this << " has already been initialized";
        return -1;
    }
    GlobalInitializeOrDie();
    butil::EndPoint point;
    const AdaptiveProtocolType& ptype = (options ? options->protocol : _options.protocol);
    const Protocol* protocol = FindProtocol(ptype);
    if (protocol == nullptr || !protocol->support_client()) {
        LOG(ERROR) << "Channel does not support the protocol";
        return -1;
    }
    if (protocol->parse_server_address != nullptr) {
        if (!protocol->parse_server_address(&point, server_addr)) {
            LOG(ERROR) << "Fail to parse address=`" << server_addr << '\'';
            return -1;
        }
        point.port = port;
    } else {
        if (str2endpoint(server_addr, port, &point) != 0 &&
            hostname2endpoint(server_addr, port, &point) != 0) {
            LOG(ERROR) << "Invalid address=`" << server_addr << '\'';
            return -1;
        }
    }
    return InitSingle(point, server_addr, options, port);
}

static int CreateSocketSSLContext(const ChannelOptions& options,
                                  std::shared_ptr<SocketSSLContext>* ssl_ctx) {
    if (options.has_ssl_options()) {
        SSL_CTX* raw_ctx = CreateClientSSLContext(options.ssl_options());
        if (!raw_ctx) {
            LOG(ERROR) << "Fail to CreateClientSSLContext";
            return -1;
        }
        *ssl_ctx = std::make_shared<SocketSSLContext>();
        (*ssl_ctx)->raw_ctx = raw_ctx;
        (*ssl_ctx)->sni_name = options.ssl_options().sni_name;
        (*ssl_ctx)->alpn_protocols = options.ssl_options().alpn_protocols;
    } else {
        (*ssl_ctx) = nullptr;
    }
    return 0;
}

// TLS is enabled automatically for http and h2 channels to https:// addresses.
static bool IsHttps(const ChannelOptions& options, const std::string& scheme) {
    return scheme == "https" && (options.protocol == PROTOCOL_HTTP ||
                                 options.protocol == PROTOCOL_H2);
}

static void SetHttpsPeerName(const std::string& host,
                             ChannelOptions* options) {
    ChannelSSLOptions* ssl = options->mutable_ssl_options();
    std::string peer_name = host;
    if (host.size() > 2 && host.front() == '[' && host.back() == ']') {
        peer_name = host.substr(1, host.size() - 2);
    }
    // IP literals are verified against IP subjectAltName entries, and
    // RFC 6066 does not permit IP literals in the SNI HostName field.
    unsigned char address[sizeof(struct in6_addr)];
    const bool is_ip = inet_pton(AF_INET, peer_name.c_str(), address) == 1 ||
                       inet_pton(AF_INET6, peer_name.c_str(), address) == 1;
    if (ssl->sni_name.empty() && !is_ip) {
        ssl->sni_name = host;
    }
    VerifyOptions& verify = ssl->verify;
    if (verify.verify_depth > 0 &&
        verify.verify_mode != VerifyMode::VERIFY_NONE &&
        verify.expected_peer_name.empty()) {
        if (SupportsPeerNameVerification()) {
            verify.expected_peer_name = is_ip ? peer_name : host;
        } else {
            LOG_ONCE(WARNING)
                << "The TLS backend does not support server identity "
                << "verification; only the certificate chain will be verified";
        }
    }
}

int Channel::Init(butil::EndPoint server_addr_and_port,
                  const ChannelOptions* options) {
    return InitSingle(server_addr_and_port, "", options);
}

int Channel::InitSingle(const butil::EndPoint& server_addr_and_port,
                        const char* raw_server_address,
                        const ChannelOptions* options,
                        int raw_port) {
    if (_server_id != INVALID_SOCKET_ID || _lb != NULL) {
        LOG(ERROR) << "Channel=" << this << " has already been initialized";
        return -1;
    }
    GlobalInitializeOrDie();
    if (InitChannelOptions(options) != 0) {
        return -1;
    }
    int* port_out = raw_port == -1 ? &raw_port: nullptr;
    ParseURL(raw_server_address, &_scheme, &_service_name, port_out);
    const std::string host = _service_name;
    if (raw_port != -1) {
        _service_name.append(":").append(std::to_string(raw_port));
    }
    if (IsHttps(_options, _scheme)) {
        SetHttpsPeerName(host, &_options);
    }
    const int port = server_addr_and_port.port;
    if (port < 0) {
        LOG(ERROR) << "Invalid port=" << port;
        return -1;
    }
    butil::EndPoint client_endpoint;
    if (!_options.client_host.empty() &&
        butil::str2ip(_options.client_host.c_str(), &client_endpoint.ip) != 0 &&
        butil::hostname2ip(_options.client_host.c_str(), &client_endpoint.ip) != 0) {
        LOG(ERROR) << "Invalid client host=`" << _options.client_host << '\'';
        return -1;
    }
    _server_address = server_addr_and_port;
    const ChannelSignature sig = ComputeChannelSignature(_options);
    std::shared_ptr<SocketSSLContext> ssl_ctx;
    if (CreateSocketSSLContext(_options, &ssl_ctx) != 0) {
        return -1;
    }
    SocketOptions opt;
    opt.local_side = client_endpoint;
    opt.initial_ssl_ctx = ssl_ctx;
    opt.socket_mode = _options.socket_mode;
    opt.hc_option = _options.hc_option;
    opt.device_name = _options.device_name;
    if (SocketMapInsert(SocketMapKey(server_addr_and_port, sig),
                        &_server_id, opt) != 0) {
        LOG(ERROR) << "Fail to insert into SocketMap";
        return -1;
    }
    return 0;
}

int Channel::Init(const char* ns_url,
                  const char* lb_name,
                  const ChannelOptions* options) {
    if (lb_name == nullptr || *lb_name == '\0') {
        // Treat ns_url as server_addr_and_port
        return Init(ns_url, options);
    }
    if (_server_id != INVALID_SOCKET_ID || _lb != NULL) {
        LOG(ERROR) << "Channel=" << this << " has already been initialized";
        return -1;
    }
    GlobalInitializeOrDie();
    if (InitChannelOptions(options) != 0) {
        return -1;
    }
    int raw_port = -1;
    const int parse_rc = ParseURL(ns_url, &_scheme, &_service_name, &raw_port);
    const std::string host = _service_name;
    if (raw_port != -1) {
        _service_name.append(":").append(std::to_string(raw_port));
    }
    if (IsHttps(_options, _scheme)) {
        if (parse_rc != 0) {
            // Without the host, the server's identity can't be verified.
            LOG(ERROR) << "Fail to parse host of `" << ns_url << '\'';
            return -1;
        }
        SetHttpsPeerName(host, &_options);
    }
    butil::EndPoint client_endpoint;
    if (!_options.client_host.empty() &&
        butil::str2ip(_options.client_host.c_str(), &client_endpoint.ip) != 0 &&
        butil::hostname2ip(_options.client_host.c_str(), &client_endpoint.ip) != 0) {
        LOG(ERROR) << "Invalid client host=`" << _options.client_host << '\'';
        return -1;
    }
    std::unique_ptr<LoadBalancerWithNaming> lb(new LoadBalancerWithNaming);
    GetNamingServiceThreadOptions ns_opt;
    ns_opt.succeed_without_server = _options.succeed_without_server;
    ns_opt.log_succeed_without_server = _options.log_succeed_without_server;
    ns_opt.socket_option.socket_mode = _options.socket_mode;
    ns_opt.channel_signature = ComputeChannelSignature(_options);
    ns_opt.socket_option.hc_option =  _options.hc_option;
    ns_opt.socket_option.local_side = client_endpoint;
    ns_opt.socket_option.device_name = _options.device_name;
    if (CreateSocketSSLContext(_options,
                               &ns_opt.socket_option.initial_ssl_ctx) != 0) {
        return -1;
    }
    if (lb->Init(ns_url, lb_name, _options.ns_filter, &ns_opt) != 0) {
        LOG(ERROR) << "Fail to initialize LoadBalancerWithNaming";
        return -1;
    }
    _lb.reset(lb.release());
    return 0;
}

static void HandleTimeout(void* arg) {
    bthread_id_t correlation_id = { (uint64_t)arg };
    bthread_id_error(correlation_id, ERPCTIMEDOUT);
}

static void HandleBackupRequest(void* arg) {
    bthread_id_t correlation_id = { (uint64_t)arg };
    bthread_id_error(correlation_id, EBACKUPREQUEST);
}

void Channel::CallMethod(const google::protobuf::MethodDescriptor* method,
                         google::protobuf::RpcController* controller_base,
                         const google::protobuf::Message* request,
                         google::protobuf::Message* response,
                         google::protobuf::Closure* done) {
    static_cast<Controller*>(controller_base)->_flatbuffers_method = nullptr;
    CallMethodInternal(method, controller_base, request, response, done, false);
}

#if BRPC_WITH_FLATBUFFERS
void Channel::FBCallMethod(const flatbuffers::MethodDescriptor* method,
                           google::protobuf::RpcController* controller_base,
                           const flatbuffers::Message* request,
                           flatbuffers::Message* response,
                           google::protobuf::Closure* done) {
    static_cast<Controller*>(controller_base)->_flatbuffers_method = method;
    CallMethodInternal(nullptr, controller_base, request, response, done, true);
}
#endif

void Channel::CallMethodInternal(
        const google::protobuf::MethodDescriptor* method,
        google::protobuf::RpcController* controller_base,
        const google::protobuf::Message* request,
        google::protobuf::Message* response,
        google::protobuf::Closure* done, bool is_fb) {
    const int64_t start_send_real_us = butil::gettimeofday_us();
    Controller* cntl = static_cast<Controller*>(controller_base);
    cntl->OnRPCBegin(start_send_real_us);
    // Override max_retry first to reset the range of correlation_id
    if (cntl->max_retry() == UNSET_MAGIC_NUM) {
        cntl->set_max_retry(_options.max_retry);
    }
    if (cntl->max_retry() < 0) {
        // this is important because #max_retry decides #versions allocated
        // in correlation_id. negative max_retry causes undefined behavior.
        cntl->set_max_retry(0);
    }
    // HTTP needs this field to be set before any SetFailed()
    cntl->_request_protocol = _options.protocol;
    if (_options.protocol.has_param()) {
        CHECK(cntl->protocol_param().empty());
        cntl->protocol_param() = _options.protocol.param();
    }
    if (_options.protocol == brpc::PROTOCOL_HTTP && (_scheme == "https" || _scheme == "http")) {
        URI& uri = cntl->http_request().uri();
        if (uri.host().empty() && !_service_name.empty()) {
            uri.SetHostAndPort(_service_name);
        }
    }
    cntl->_preferred_index = _preferred_index;
    cntl->_retry_policy = _options.retry_policy;
    if (_options.enable_circuit_breaker) {
        cntl->add_flag(Controller::FLAGS_ENABLED_CIRCUIT_BREAKER);
    }
    const CallId correlation_id = cntl->call_id();
    const int rc = bthread_id_lock_and_reset_range(
                    correlation_id, nullptr, 2 + cntl->max_retry());
    if (rc != 0) {
        CHECK_EQ(EINVAL, rc);
        if (!cntl->FailedInline()) {
            cntl->SetFailed(EINVAL, "Fail to lock call_id=%" PRId64,
                            correlation_id.value);
        }
        LOG_IF(ERROR, cntl->is_used_by_rpc())
            << "Controller=" << cntl << " was used by another RPC before. "
            "Did you forget to Reset() it before reuse?";
        // Have to run done in-place. If the done runs in another thread,
        // Join() on this RPC is no-op and probably ends earlier than running
        // the callback and releases resources used in the callback.
        // Since this branch is only entered by wrongly-used RPC, the
        // potentially introduced deadlock(caused by locking RPC and done with
        // the same non-recursive lock) is acceptable and removable by fixing
        // user's code.
        if (done) {
            done->Run();
        }
        return;
    }
    cntl->set_used_by_rpc();
    const bool is_fb_protocol = (_options.protocol == PROTOCOL_FLATBUFFERS_RPC);

    if (cntl->_sender == nullptr && IsTraceable(Span::tls_parent().get())) {
        const int64_t start_send_us = butil::cpuwide_time_us();
        std::string method_name;
        if (_get_method_name && is_fb == is_fb_protocol) {
            method_name = butil::EnsureString(_get_method_name(method, cntl));
#if BRPC_WITH_FLATBUFFERS
        } else if (is_fb && cntl->_flatbuffers_method) {
            method_name = cntl->_flatbuffers_method->full_name();
#endif
        } else if (method) {
            method_name = butil::EnsureString(method->full_name());
        } else {
            const static std::string NULL_METHOD_STR = "null-method";
            method_name = NULL_METHOD_STR;
        }
        std::shared_ptr<Span> span = Span::CreateClientSpan(
            method_name, start_send_real_us - start_send_us);
        if (span) {
            ControllerPrivateAccessor accessor(cntl);
            span->set_log_id(cntl->log_id());
            span->set_base_cid(correlation_id);
            span->set_protocol(_options.protocol);
            span->set_start_send_us(start_send_us);
            accessor.set_span(span);
        }
    }
    // Override some options if they haven't been set by Controller
    if (cntl->timeout_ms() == UNSET_MAGIC_NUM) {
        cntl->set_timeout_ms(_options.timeout_ms);
    }
    // Since connection is shared extensively amongst channels and RPC,
    // overriding connect_timeout_ms does not make sense, just use the
    // one in ChannelOptions
    cntl->_connect_timeout_ms = _options.connect_timeout_ms;
    if (cntl->backup_request_ms() == UNSET_MAGIC_NUM &&
        nullptr == cntl->_backup_request_policy) {
        cntl->set_backup_request_ms(_options.backup_request_ms);
        cntl->_backup_request_policy = _options.backup_request_policy;
    }
    if (cntl->connection_type() == CONNECTION_TYPE_UNKNOWN) {
        cntl->set_connection_type(_options.connection_type);
    }
    cntl->_response = response;
    cntl->_done = done;
    cntl->_pack_request = _pack_request;
    cntl->_method = method;
    cntl->_auth = _options.auth;

    if (SingleServer()) {
        cntl->_single_server_id = _server_id;
        cntl->_remote_side = _server_address;
    }

    // Share the lb with controller.
    cntl->_lb = _lb;

    const char* entry_error = nullptr;
    if (is_fb != is_fb_protocol) {
        entry_error = is_fb ? "FlatBuffers calls require the fb_rpc protocol" :
                              "The fb_rpc protocol requires FBCallMethod";
    }
#if BRPC_WITH_FLATBUFFERS
    else if (is_fb) {
        if (!cntl->_flatbuffers_method || !request || !response) {
            entry_error = "FlatBuffers method, request and response "
                          "must not be null";
        } else if (_options.auth != nullptr) {
            // An authenticated shared socket may skip the packer's auth check.
            entry_error = "The fb_rpc protocol does not support authentication";
        } else if (!cntl->_request_streams.empty() ||
                   !cntl->_response_streams.empty()) {
            entry_error = "The fb_rpc protocol does not support streams";
        }
    }
#endif
    if (entry_error) {
        // A custom retry policy must not pack an unserialized request. Keep
        // the normal completion path; callbacks may delete the controller.
        cntl->set_max_retry(0);
        cntl->SetFailed(EINVAL, "%s", entry_error);
        return cntl->HandleSendFailed();
    }

    // Ensure that serialize_request is done before pack_request in all
    // possible executions, including:
    //   HandleSendFailed => OnVersionedRPCReturned => IssueRPC(pack_request)
    _serialize_request(&cntl->_request_buf, cntl, request);
    if (cntl->FailedInline()) {
        // Handle failures caused by serialize_request, and these error_codes
        // should be excluded from the retry_policy.
        return cntl->HandleSendFailed();
    }
    if (FLAGS_usercode_in_pthread &&
        done != nullptr &&
        TooManyUserCode()) {
        cntl->SetFailed(ELIMIT, "Too many user code to run when "
                        "-usercode_in_pthread is on");
        return cntl->HandleSendFailed();
    }

    if (!cntl->_request_streams.empty()) {
        // Currently we cannot handle retry and backup request correctly
        cntl->set_max_retry(0);
        cntl->set_backup_request_ms(-1);
        cntl->_backup_request_policy = nullptr;
    }

    if (cntl->backup_request_ms() >= 0 &&
        (cntl->backup_request_ms() < cntl->timeout_ms() ||
         cntl->timeout_ms() < 0)) {
        // Setup timer for backup request. When it occurs, we'll setup a
        // timer of timeout_ms before sending backup request.

        // _deadline_us is for truncating _connect_timeout_ms and resetting
        // timer when EBACKUPREQUEST occurs.
        if (cntl->timeout_ms() < 0) {
            cntl->_deadline_us = -1;
        } else {
            cntl->_deadline_us = cntl->timeout_ms() * 1000L + start_send_real_us;
        }
        const int rc = bthread_timer_add(
            &cntl->_timeout_id,
            butil::microseconds_to_timespec(
                cntl->backup_request_ms() * 1000L + start_send_real_us),
            HandleBackupRequest, (void*)correlation_id.value);
        if (BAIDU_UNLIKELY(rc != 0)) {
            cntl->SetFailed(rc, "Fail to add timer for backup request");
            return cntl->HandleSendFailed();
        }
    } else if (cntl->timeout_ms() >= 0) {
        // Setup timer for RPC timetout

        // _deadline_us is for truncating _connect_timeout_ms
        cntl->_deadline_us = cntl->timeout_ms() * 1000L + start_send_real_us;
        const int rc = bthread_timer_add(
            &cntl->_timeout_id,
            butil::microseconds_to_timespec(cntl->_deadline_us),
            HandleTimeout, (void*)correlation_id.value);
        if (BAIDU_UNLIKELY(rc != 0)) {
            cntl->SetFailed(rc, "Fail to add timer for timeout");
            return cntl->HandleSendFailed();
        }
    } else {
        cntl->_deadline_us = -1;
    }

    cntl->IssueRPC(start_send_real_us);
    if (done == nullptr) {
        // MUST wait for response when sending synchronous RPC. It will
        // be woken up by callback when RPC finishes (succeeds or still
        // fails after retry)
        Join(correlation_id);
        cntl->SubmitSpan();
        cntl->OnRPCEnd(butil::gettimeofday_us());
    }
}

void Channel::Describe(std::ostream& os, const DescribeOptions& opt) const {
    os << "Channel[";
    if (SingleServer()) {
        os << _server_address;
    } else {
        _lb->Describe(os, opt);
    }
    os << "]";
}

int Channel::Weight() {
    return (_lb ? _lb->Weight() : 0);
}

int Channel::CheckHealth() {
    if (_lb == nullptr) {
        SocketUniquePtr ptr;
        if (Socket::Address(_server_id, &ptr) == 0 && ptr->IsAvailable()) {
            return 0;
        }
        return -1;
    } else {
        SocketUniquePtr tmp_sock;
        LoadBalancer::SelectIn sel_in = { 0, false, true, 0, nullptr };
        LoadBalancer::SelectOut sel_out(&tmp_sock);
        return _lb->SelectServer(sel_in, &sel_out);
    }
}

} // namespace brpc
