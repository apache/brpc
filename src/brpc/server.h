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


#ifndef BRPC_SERVER_H
#define BRPC_SERVER_H

// To brpc developers: This is a header included by user, don't depend
// on internal structures, use opaque pointers instead.

#include "bthread/errno.h"        // Redefine errno
#include "bthread/bthread.h"      // Server may need some bthread functions,
                                  // e.g. bthread_usleep
#include <functional>
#include <memory>
#include <google/protobuf/service.h>                 // google::protobuf::Service
#include "butil/config.h"
#include "butil/macros.h"                            // DISALLOW_COPY_AND_ASSIGN
#include "butil/memory/ref_counted.h"
#include "butil/containers/doubly_buffered_data.h"   // DoublyBufferedData
#include "bvar/bvar.h"
#include "butil/containers/case_ignored_flat_map.h"  // [CaseIgnored]FlatMap
#include "butil/ptr_container.h"
#include "brpc/controller.h"                   // brpc::Controller
#include "brpc/ssl_options.h"                  // ServerSSLOptions
#include "brpc/describable.h"                  // User often needs this
#include "brpc/data_factory.h"                 // DataFactory
#include "brpc/builtin/tabbed.h"
#include "brpc/details/profiler_linker.h"
#include "brpc/health_reporter.h"
#include "brpc/adaptive_max_concurrency.h"
#include "brpc/http2.h"
#include "brpc/redis.h"
#include "brpc/interceptor.h"
#include "brpc/concurrency_limiter.h"
#include "brpc/baidu_master_service.h"
#include "brpc/rpc_pb_message_factory.h"
#include "brpc/socket_mode.h"

namespace brpc {

namespace details {
class ServerTLSContext;
}

// Forward-declared in every build: MethodProperty and Server keep the same
// layout whatever BRPC_WITH_FLATBUFFERS is.
namespace flatbuffers {
class Service;
class MethodDescriptor;
}  // namespace flatbuffers

class Acceptor;
class MethodStatus;
class NsheadService;
class ThriftService;
class SimpleDataPool;
class MongoServiceAdaptor;
class RestfulMap;
class RtmpService;
class RedisService;
struct SocketSSLContext;

struct ServerOptions {
    ServerOptions();  // Constructed with default options.

    // NOTE: an early rejection of Server::Start() (e.g. an invalid
    // enabled_protocols) happens before the options are adopted, so it keeps
    // the existing ownership of every field: the caller still owns what it
    // owned before the call, and the Server keeps whatever it took over from
    // a previous Start(). Fields documented as owned by Server are freed by
    // the Server destructor once the options are adopted, even if Start()
    // fails later, e.g. when the port cannot be bound.

    // connections without data transmission for so many seconds will be closed
    // Default: -1 (disabled)
    int idle_timeout_sec;

    // If this option is not empty, a file named so containing Process Id
    // of the server will be created when the server is started.
    // Default: ""
    std::string pid_file;

    // Process requests in format of nshead_t + blob.
    // Owned by Server and deleted in server's destructor.
    // Default: nullptr
    NsheadService* nshead_service;

    // Process requests in format of thrift_binary_head_t + blob.
    // Owned by Server and deleted in server's destructor.
    // Default: nullptr
    ThriftService* thrift_service;

    // Adaptor for Mongo protocol, check src/brpc/mongo_service_adaptor.h for details
    // The adaptor will not be deleted by server
    // and must remain valid when server is running.
    const MongoServiceAdaptor* mongo_service_adaptor;

    // Turn on authentication for all services if `auth' is not nullptr.
    // Default: nullptr
    const Authenticator* auth;

    // false: `auth' is not owned by server and must be valid when server is running.
    // true:  `auth' is owned by server and will be deleted when server is destructed.
    // Default: false
    bool server_owns_auth;

    // Turn on request interception  if `interceptor' is not nullptr.
    // Default: nullptr
    const Interceptor* interceptor;

    // false: `interceptor' is not owned by server and must be valid when server is running.
    // true:  `interceptor' is owned by server and will be deleted when server is destructed.
    // Default: false
    bool server_owns_interceptor;

    // Number of pthreads that server runs on. Notice that this is just a hint,
    // you can't assume that the server uses exactly so many pthreads because
    // pthread workers are shared by all servers and channels inside a
    // process. And there're no "io-thread" and "worker-thread" anymore,
    // brpc automatically schedules "io" and "worker" code for better
    // parallelism and less context switches.
    // If this option <= 0, number of pthread workers is not changed.
    // Default: #cpu-cores
    int num_threads;

    // Server-level max concurrency.
    // "concurrency" = "number of requests processed in parallel"
    //
    // In a traditional server, number of pthread workers also limits
    // concurrency. However brpc runs requests in bthreads which are
    // mapped to pthread workers, when a bthread context switches, it gives
    // the pthread worker to another bthread, yielding a higher concurrency
    // than number of pthreads. In some situations, higher concurrency may
    // consume more resources, to protect the server from running out of
    // resources, you may set this option.
    // If the server reaches the limitation, it responds client with ELIMIT
    // directly without calling service's callback. The client seeing ELIMIT
    // shall try another server.
    // NOTE: accesses to builtin services are not limited by this option.
    // Default: 0 (unlimited)
    int max_concurrency;

    // Maximum number of simultaneous connections on the public listener,
    // shared by all protocols and services, including builtin services.
    // Idle connections and connections awaiting TLS handshakes count too.
    // Excess connections are closed before protocol parsing or TLS, without
    // a response. The internal listener has a separate, unlimited count.
    // Other Server instances have independent limits, even if they share
    // the same service object on different ports.
    // Use Server::SetMaxConnections() to update the limit at runtime.
    // Default: 0 (unlimited)
    size_t max_connections;

    // Default value of method-level max concurrencies,
    // Overridable by Server.MaxConcurrencyOf().
    AdaptiveMaxConcurrency method_max_concurrency;

    // -------------------------------------------------------
    // Differences between session-local and thread-local data
    // -------------------------------------------------------
    // * session-local data has to be got from a server-side Controller.
    //   thread-local data can be got in any function running inside a server
    //   thread without an object.
    // * session-local data is attached to current RPC and invalid after
    //   calling `done'. thread-local data is attached to current server
    //   thread and invalid after leaving Service::CallMethod(). If you need
    //   to hand down data to an asynchronous `done' which is called outside
    //   Service::CallMethod(), you must use session-local data.
    // -----------------
    // General guideline
    // -----------------
    // * Choose a proper value for reserved_xxx_local_data, small value may
    //   not create enough data for all searching threads, while big value
    //   wastes memory.
    // * Comparing to reserving data, making them as small as possible and
    //   creating them on demand is better. Passing a lot of stuff via
    //   session-local data or thread-local data is definitely not a good design.

    // The factory to create/destroy data attached to each RPC session.
    // If this option is nullptr, Controller::session_local_data() is always nullptr.
    // NOT owned by Server and must be valid when Server is running.
    // Default: nullptr
    const DataFactory* session_local_data_factory;

    // Prepare so many session-local data before server starts, so that calls
    // to Controller::session_local_data() get data directly rather than
    // calling session_local_data_factory->Create() at first time. Useful when
    // Create() is slow, otherwise the RPC session may be blocked by the
    // creation of data and not served within timeout.
    // Default: 0
    size_t reserved_session_local_data;

    // The factory to create/destroy data attached to each searching thread
    // in server.
    // If this option is nullptr, brpc::thread_local_data() is always nullptr.
    // NOT owned by Server. Keep it valid until Join() or a failed Start()
    // returns. With a factory, shutdown waits for tasks using this Server's
    // keytable pool, including same-pool children created by admitted tasks.
    // Input processing uses tracked bthreads even with inline/coroutine input
    // enabled. Do not wait for Join() from a task using this pool.
    // Default: nullptr
    const DataFactory* thread_local_data_factory;

    // Prepare so many thread-local data before server starts, so that calls
    // to brpc::thread_local_data() get data directly rather than calling
    // thread_local_data_factory->Create() at first time. Useful when Create()
    // is slow, otherwise the RPC session may be blocked by the creation
    // of data and not served within timeout.
    // Default: 0
    size_t reserved_thread_local_data;

    // Call bthread_init_fn(bthread_init_args) in at least #bthread_init_count
    // bthreads before server runs, mainly for initializing bthread locals.
    // You have to set both `bthread_init_fn' and `bthread_init_count' to
    // enable the feature.
    // NOTE: enabled_protocols is validated before these callbacks run, so
    // protocols they register via RegisterProtocol() are too late.
    // With thread_local_data_factory, starting further tasks with the init
    // task's keytable pool returns ECANCELED until startup commits. Such a
    // child could otherwise wait for Start() while failed-start cleanup waits
    // for the child. Use an application-owned pool for independent work.
    bool (*bthread_init_fn)(void* args); // default: nullptr (do nothing)
    void* bthread_init_args;             // default: nullptr
    size_t bthread_init_count;           // default: 0

    // Provide builtin services at this port rather than the port to Start().
    // When your server needs to be accessed from public (including traffic
    // redirected by nginx or other http front-end servers), set this port
    // to a port number that's ONLY accessible from internal network
    // so that you can check out the builtin services from this port while
    // hiding them from public. Setting this option also enables security
    // protection code which we may add constantly.
    // Update: this option affects Tabbed services as well.
    // Update: this port carries builtin and Tabbed services only, requests
    // for ordinary services are rejected with EPERM and must be sent to the
    // port passed to Start().
    // Default: -1
    int internal_port;

    // Contain a set of builtin services to ease monitoring/debugging.
    // Read docs/cn/builtin_service.md for details.
    // DO NOT set this option to false if you don't even know what builtin
    // services are. They're very helpful for addressing runtime problems.
    // Setting to false makes -internal_port ineffective.
    // Default: true
    bool has_builtin_services;

    // Enable more secured code which protects internal information from exposure.
    bool security_mode() const { return internal_port >= 0 || !has_builtin_services; }

    // SSL related options. Refer to `ServerSSLOptions' for details
    bool has_ssl_options() const { return _ssl_options != nullptr; }
    const ServerSSLOptions& ssl_options() const { return *_ssl_options; }
    ServerSSLOptions* mutable_ssl_options();

    // Force ssl for all connections of the port to Start().
    bool force_ssl;

    // Transport used by accepted sockets.
    // Default: SOCKET_MODE_TCP
    SocketMode socket_mode;

    // [CAUTION] This option is for implementing specialized baidu-std proxies,
    // most users don't need it. Don't change this option unless you fully
    // understand the description below.
    // If this option is set, all baidu-std requests to the server will be delegated
    // to this service.
    //
    // Owned by Server and deleted in server's destructor.
    BaiduMasterService* baidu_master_service;

    // [CAUTION] This option is for implementing specialized http proxies,
    // most users don't need it. Don't change this option unless you fully
    // understand the description below.
    // If this option is set, all HTTP requests to the server will be delegated
    // to this service which fully decides what to call and what to send back,
    // including accesses to builtin services and pb services.
    // The service must have a method named "default_method" and the request
    // and response must have no fields.
    //
    // Owned by Server and deleted in server's destructor
    ::google::protobuf::Service* http_master_service;

    // If this field is on, contents on /health page is generated by calling
    // health_reporter->GenerateReport(). This object is NOT owned by server
    // and must remain valid when server is running.
    HealthReporter* health_reporter;

    // For processing RTMP connections. Read src/brpc/rtmp.h for details.
    // Default: nullptr (rtmp support disabled)
    RtmpService* rtmp_service;

    // Only enable these protocols, separated by spaces.
    // All names inside must be valid, check protocols name in global.cpp.
    // Protocols must be registered (RegisterProtocol) before Start(); a
    // protocol registered from bthread_init_fn is too late to be validated.
    // When this field is non-empty, only the listed protocols are served.
    // rdma_handshake is always served as it is a transport level handshake
    // dispatching no request; naming it here is allowed and changes nothing.
    // Builtin and restful services as well as http_master_service are served
    // through http/h2, so if any of them is enabled, http or h2 must be listed
    // as well, otherwise Server::Start() fails.
    // The value is applied by the first Start() of a Server; restarting it
    // with a different value fails, use a new Server instead.
    // Default: empty (all protocols)
    std::string enabled_protocols;

    // Customize parameters of HTTP2, defined in http2.h
    H2Settings h2_settings;

    // For processing Redis connections. Read src/brpc/redis.h for details.
    // Owned by Server and deleted in server's destructor.
    // Default: nullptr (disabled)
    RedisService* redis_service;

    // Optional info name for composing server bvar prefix. Read ServerPrefix() method for details;
    // Default: ""
    std::string server_info_name;

    // Server will run in this tagged bthread worker group
    // Default: BTHREAD_TAG_DEFAULT
    bthread_tag_t bthread_tag;

    // [CAUTION] This option is for implementing specialized rpc protobuf
    // message factory, most users don't need it. Don't change this option
    // unless you fully understand the description below.
    // If this option is set, all baidu-std rpc request message and response
    // message will be created by this factory.
    //
    // Owned by Server and deleted in server's destructor.
    RpcPBMessageFactory* rpc_pb_message_factory;

    // Ignore eovercrowded error on server side, i.e. , if eovercrowded is reported when server is processing a rpc request,
    // server will keep processing this request, it is expected to be used by some light-weight control-frame rpcs.
    // [CUATION] You should not enabling this option if your rpc is heavy-loaded.
    bool ignore_eovercrowded;

private:
    // SSLOptions is large and not often used, allocate it on heap to
    // prevent ServerOptions from being bloated in most cases.
    butil::PtrContainer<ServerSSLOptions> _ssl_options;
};

// This struct is originally designed to contain basic statistics of the
// server. But bvar contains more stats and is more convenient.
struct ServerStatistics {
    // Total connections on the public and internal listeners.
    size_t connection_count;
    // Cumulative connections rejected by the public listener's limit.
    size_t rejected_connection_count;
    int user_service_count;
    int builtin_service_count;
};

// Represent server's ownership of services.
enum ServiceOwnership {
    SERVER_OWNS_SERVICE,
    SERVER_DOESNT_OWN_SERVICE
};

struct ServiceOptions {
    ServiceOptions(); // constructed with default options.

    // SERVER_OWNS_SERVICE: the service will be deleted by the server.
    // SERVER_DOESNT_OWN_SERVICE: the service shall be deleted by user after
    // stopping the server.
    // Default: SERVER_DOESNT_OWN_SERVICE
    ServiceOwnership ownership;

    // If this option is non-empty, methods in the service will be exposed
    // on specified paths instead of default "/SERVICE/METHOD".
    // Mappings are in form of: "PATH1 => NAME1, PATH2 => NAME2 ..." where
    // PATHs are valid http paths, NAMEs are method names in the service.
    // Default: empty
    std::string restful_mappings;

    // Work with restful_mappings, if this flag is false, reject methods accessed
    // from default urls (SERVICE/METHOD).
    // Default: false
    bool allow_default_url;

    // [ Not recommended to change this option ]
    // If this flag is true, the service will convert http body to protobuf
    // when the pb schema is non-empty in http servings. The body must be
    // valid json or protobuf(wire-format) otherwise the request is rejected.
    // This option does not affect pure-http services (pb schema is empty).
    // Services that use older versions of brpc may need to turn this
    // conversion off and handle http requests by their own to keep compatible
    // with existing clients.
    // Default: true
    bool allow_http_body_to_pb;

    // decode json string to protobuf bytes using base64 decoding when this
    // option is turned on.
    // Default: false if BAIDU_INTERNAL is defined, otherwise true
    bool pb_bytes_to_base64;

    // decode json array to protobuf message which contains a single repeated field.
    // Default: false.
    bool pb_single_repeated_to_array;

    // enable server end progressive reading, mainly for http server
    // Default: false.
    bool enable_progressive_read;
};

// Represent ports inside [min_port, max_port]
struct PortRange {
    int min_port;
    int max_port;

    PortRange(int min_port2, int max_port2)
        : min_port(min_port2), max_port(max_port2) {
    }
};

// Server dispatches requests from clients to registered services and
// sends responses back to clients.
class Server {
public:
    enum Status {
        UNINITIALIZED = 0,
        READY = 1,
        RUNNING = 2,
        STOPPING = 3,
    };
    struct ServiceProperty {
        bool is_builtin_service;
        ServiceOwnership ownership;
        // `service' and `restful_map' are mutual exclusive, they can't be
        // both non-nullptr. If `restful_map' is not nullptr, the URL should be
        // further matched by it.
        google::protobuf::Service* service;
        RestfulMap* restful_map;

        bool is_user_service() const {
            return !is_builtin_service && !restful_map;
        }

        const std::string service_name() const;
    };
    typedef butil::FlatMap<std::string, ServiceProperty> ServiceMap;

    struct MethodProperty {
        bool is_builtin_service;
        bool own_method_status;
        // Parameters which have nothing to do with management of services, but
        // will be used when the service is queried.
        struct OpaqueParams {
            bool is_tabbed;
            bool allow_default_url;
            bool allow_http_body_to_pb;
            bool pb_bytes_to_base64;
            bool pb_single_repeated_to_array;
            bool enable_progressive_read;
            OpaqueParams();
        };
        OpaqueParams params;
        // nullptr if service of the method was never added as restful.
        // "@path1 @path2 ..." if the method was mapped from paths.
        std::string* http_url;
        google::protobuf::Service* service;
        const google::protobuf::MethodDescriptor* method;
        MethodStatus* status;
        AdaptiveMaxConcurrency max_concurrency;
        // ignore_eovercrowded on method-level, it should be used with carefulness. 
        // It might introduce inbalance between methods, 
        // as some methods(ignore_eovercrowded=true) might never return eovercrowded 
        // while other methods(ignore_eovercrowded=false) keep returning eovercrowded.
        // currently only valid for baidu_master_service, baidu_rpc, http_rpc, hulu_pbrpc and sofa_pbrpc protocols 
        bool ignore_eovercrowded;
        // Set only for FlatBuffers methods, whose `service' and `method'
        // above stay null. Always null when BRPC_WITH_FLATBUFFERS is OFF.
        flatbuffers::Service* fb_service;
        const flatbuffers::MethodDescriptor* fb_method;

        MethodProperty();
    };
    typedef butil::FlatMap<std::string, MethodProperty> MethodMap;

    struct ThreadLocalOptions {
        bthread_key_t tls_key;
        const DataFactory* thread_local_data_factory;

        ThreadLocalOptions()
            : tls_key(INVALID_BTHREAD_KEY)
            , thread_local_data_factory(nullptr) {}
    };

public:
    Server(ProfilerLinker = ProfilerLinker());
    ~Server();

    // A set of functions to start this server.
    // Returns 0 on success, -1 otherwise and errno is set appropriately.
    // Notes:
    // * Default options are taken if `opt' is nullptr.
    // * A server can be started more than once if the server is completely
    //   stopped by Stop() and Join().
    // * port can be 0, which makes kernel to choose a port dynamically.

    // Start on an address in form of "0.0.0.0:8000".
    int Start(const char* ip_port_str, const ServerOptions* opt);
    int Start(const butil::EndPoint& ip_port, const ServerOptions* opt);
    // Start on IP_ANY:port.
    int Start(int port, const ServerOptions* opt);
    // Start on `ip_str' + any useable port in `range'
    int Start(const char* ip_str, PortRange range, const ServerOptions *opt);
    // Start on IP_ANY + first useable port in `range'
    int Start(PortRange range, const ServerOptions* opt);

    // NOTE: Stop() is paired with Join() to stop a server without losing
    // requests. The point of separating them is that you can Stop() multiple
    // servers before Join() them, in which case the total time to Join is
    // time of the slowest Join(). Otherwise you have to Join() them one by
    // one, in which case the total time is sum of all Join().

    // Stop accepting new connections and requests from existing connections.
    // Returns 0 on success, -1 otherwise.
    int Stop(int closewait_ms/*not used anymore*/);

    // Wait until requests in progress are done. If Stop() is not called,
    // this function NEVER return. If Stop() is called, during the waiting,
    // this server responds new requests with `ELOGOFF' error immediately
    // without calling any service. When clients see the error, they should
    // try other servers.
    int Join();

    // Sleep until Ctrl-C is pressed, then stop and join this server.
    // CAUTION: Don't call signal(SIGINT, ...) in your program!
    // If signal(SIGINT, ..) is called AFTER calling this function, this
    // function may block indefinitely.
    void RunUntilAskedToQuit();

    // Add a service. Arguments are explained in ServiceOptions above.
    // NOTE: Adding a service while server is running is forbidden.
    // Returns 0 on success, -1 otherwise.
    int AddService(google::protobuf::Service* service,
                   ServiceOwnership ownership);
    int AddService(google::protobuf::Service* service,
                   ServiceOwnership ownership,
                   const butil::StringPiece& restful_mappings,
                   bool allow_default_url = false);
    int AddService(google::protobuf::Service* service,
                   const ServiceOptions& options);

    // Remove a service from this server.
    // NOTE: removing a service while server is running is forbidden.
    // Returns 0 on success, -1 otherwise.
    int RemoveService(google::protobuf::Service* service);

#if BRPC_WITH_FLATBUFFERS
    // FlatBuffers services are separate from the protobuf service maps, so
    // ListServices() and /list show protobuf services only; use
    // ListFlatBuffersServices() for these. Per-method options such as
    // MaxConcurrencyOf() and IgnoreEovercrowdedOf() accept their full names.
    // The service and its descriptor must remain valid until removal.
    // Add/Remove require a stopped server (READY). Ownership transfers only
    // after a successful Add; Remove deletes a server-owned service.
    // Like AddService/RemoveService, these methods are not thread-safe.
    // Full method names must not conflict with registered protobuf methods.
    // Returns 0 on success, -1 otherwise.
    int AddFlatBuffersService(flatbuffers::Service* service,
                              ServiceOwnership ownership);
    int RemoveFlatBuffersService(flatbuffers::Service* service);
    size_t GetFlatBuffersServiceCount() const;
    void ListFlatBuffersServices(std::vector<flatbuffers::Service*>* services) const;
#endif

    // Remove all services from this server.
    // NOTE: clearing services when server is running is forbidden.
    void ClearServices();

    // Dynamically add a new certificate into server. It can be called
    // while the server is running, but it's not thread-safe by itself.
    // Returns 0 on success, -1 otherwise.
    int AddCertificate(const CertInfo& cert);

    // Dynamically remove a former certificate from server. Can be called
    // while the server is running, but it's not thread-safe by itself.
    // Returns 0 on success, -1 otherwise.
    int RemoveCertificate(const CertInfo& cert);

    // Dynamically reset all certificates except the default one. It can be
    // called while the server is running, but it's not thread-safe by itself.
    // Returns 0 on success, -1 otherwise.
    int ResetCertificates(const std::vector<CertInfo>& certs);

    // Find a service by its ServiceDescriptor::full_name().
    // Returns the registered service pointer, nullptr on not found.
    // Notice that for performance concerns, this function does not lock service
    // list internally thus races with AddService()/RemoveService().
    google::protobuf::Service*
    FindServiceByFullName(const butil::StringPiece& full_name) const;

    // Find a service by its ServiceDescriptor::name().
    // Returns the registered service pointer, nullptr on not found.
    // Notice that for performance concerns, this function does not lock service
    // list internally thus races with AddService()/RemoveService().
    google::protobuf::Service*
    FindServiceByName(const butil::StringPiece& name) const;

    // Put all protobuf services registered by user into `services'.
    // ServerStatistics::user_service_count also counts FlatBuffers services.
    void ListServices(std::vector<google::protobuf::Service*>* services);

    // Get statistics of this server
    void GetStat(ServerStatistics* stat) const;

    // Atomically update the connection limit of the running public listener.
    // Existing connections are not closed when the limit is lowered.
    // Set to 0 to disable the limit. Does not change options().max_connections,
    // which records the startup setting.
    // Returns 0 on success, -1 if this Server is not running.
    int SetMaxConnections(size_t max_connections);

    // Get the options passed to Start().
    const ServerOptions& options() const { return _options; }

    // Status of this server.
    Status status() const { return _status; }

    // Return true iff this server is serving requests.
    bool IsRunning() const { return status() == RUNNING; }

    // Return the first service added to this server. If a service was once
    // returned by first_service() and then removed, first_service() will
    // always be nullptr.
    // This is useful for some production lines whose protocol does not
    // contain a service name, in which case this service works as the
    // default service.
    google::protobuf::Service* first_service() const
    { return _first_service; }

    // Set version string for this server, will be shown in /version page
    void set_version(const std::string& version) { _version = version; }
    const std::string& version() const { return _version; }

    // Return the address this server is listening
    butil::EndPoint listen_address() const { return _listen_addr; }

    // Last time that Start() was successfully called. 0 if Start() was
    // never called
    time_t last_start_time() const { return _last_start_time; }

    SimpleDataPool* session_local_data_pool() const { return _session_local_data_pool; }

    const ThreadLocalOptions& thread_local_options() const { return _tl_options; }

    // Print the html code of tabs into `os'.
    // current_tab_name is the tab highlighted.
    void PrintTabsBody(std::ostream& os, const char* current_tab_name) const;

    // This method is already deprecated.You should NOT call it anymore.
    int ResetMaxConcurrency(int max_concurrency);

    // Get/set max_concurrency associated with a method.
    // Example:
    //    server.MaxConcurrencyOf("example.EchoService.Echo") = 10;
    // or server.MaxConcurrencyOf("example.EchoService", "Echo") = 10;
    // or server.MaxConcurrencyOf(&service, "Echo") = 10;
    // The string-based forms also support registered FlatBuffers methods.
    // Note: These interfaces can ONLY be called before the server is started.
    // And you should NOT set the max_concurrency when you are going to choose
    // an auto concurrency limiter, eg `options.max_concurrency = "auto"`.If you
    // still called non-const version of the interface, your changes to the
    // maximum concurrency will not take effect.
    AdaptiveMaxConcurrency& MaxConcurrencyOf(const butil::StringPiece& full_method_name);
    int MaxConcurrencyOf(const butil::StringPiece& full_method_name) const;

    AdaptiveMaxConcurrency& MaxConcurrencyOf(const butil::StringPiece& full_service_name,
                          const butil::StringPiece& method_name);
    int MaxConcurrencyOf(const butil::StringPiece& full_service_name,
                         const butil::StringPiece& method_name) const;

    AdaptiveMaxConcurrency& MaxConcurrencyOf(google::protobuf::Service* service,
                          const butil::StringPiece& method_name);
    int MaxConcurrencyOf(google::protobuf::Service* service,
                         const butil::StringPiece& method_name) const;

    bool& IgnoreEovercrowdedOf(const butil::StringPiece& full_method_name);
    bool IgnoreEovercrowdedOf(const butil::StringPiece& full_method_name) const;

    int Concurrency() const {
        return butil::subtle::NoBarrier_Load(&_concurrency);
    };
  
    // Returns true if accept request, reject request otherwise.
    bool AcceptRequest(Controller* cntl) const;

    bool has_progressive_read_method() const {
        return this->_has_progressive_read_method;
    }

private:
friend class StatusService;
friend class ProtobufsService;
friend class ConnectionsService;
friend class BadMethodService;
friend class ServerPrivateAccessor;
friend class PrometheusMetricsService;
friend class Controller;
friend struct RevertServerStatus;

    // Destroy the keytable pool and tls key allocated in StartInternal()
    // when the start failed before RUNNING: Stop()/Join() are no-ops then,
    // and a retry would overwrite _keytable_pool and leak the previous one.
    void DestroyPreStartAllocations();

    // Destroy pooled keytables before deleting the server's TLS key.
    void DestroyThreadLocalResources();

    int AddServiceInternal(google::protobuf::Service* service,
                           bool is_builtin_service,
                           const ServiceOptions& options);

    int AddBuiltinService(google::protobuf::Service* service);

    // Remove all methods of `service' from internal structures.
    void RemoveMethodsOf(google::protobuf::Service* service);

    int AddBuiltinServices();

    // Initialize internal structure. Initializtion is
    // ensured to be called only once
    int InitializeOnce();

    int InitALPNOptions(const ServerSSLOptions* options,
                        const std::string& enabled_protocols);

    // Fails if ServerOptions.enabled_protocols has unknown names, or excludes
    // both http and h2 while features served through http/h2 (builtin
    // services, restful services and http_master_service) are enabled.
    int ValidateEnabledProtocols(const ServerOptions& options) const;

    // Create acceptor with handlers of protocols.
    Acceptor* BuildAcceptor();

    int StartInternal(const butil::EndPoint& endpoint,
                      const PortRange& port_range,
                      const ServerOptions *opt);

    // Number of user added services, not counting builtin services.
    size_t service_count() const {
        return _fullname_service_map.size() -
            _builtin_service_count -
            _virtual_service_count;
    }

    // Number of builtin services.
    size_t builtin_service_count() const { return _builtin_service_count; }

    static void* UpdateDerivedVars(void*);

    void GenerateVersionIfNeeded();
    void PutPidFileIfNeeded();

    const MethodProperty*
    FindMethodPropertyByFullName(const butil::StringPiece& fullname) const;

    const MethodProperty*
    FindMethodPropertyByFullName(const butil::StringPiece& full_service_name,
                                 const butil::StringPiece& method_name) const;

    const MethodProperty*
    FindMethodPropertyByNameAndIndex(const butil::StringPiece& service_name,
                                     int method_index) const;

#if BRPC_WITH_FLATBUFFERS
    const MethodProperty* FindFlatBuffersMethodPropertyByIndex(
        uint32_t service_index, int32_t method_index) const;
    MethodProperty* FindFlatBuffersMethodPropertyByFullName(
        const butil::StringPiece& full_method_name) const;
#endif

    // Visits every protobuf and FlatBuffers method property, including
    // builtin ones, so that per-method settings apply to both kinds.
    void ForEachMethodProperty(const std::function<void(MethodProperty*)>& fn);
    // Protobuf methods first, then FlatBuffers methods.
    MethodProperty* FindAnyMethodPropertyByFullName(
        const butil::StringPiece& full_method_name) const;

    const ServiceProperty*
    FindServicePropertyByFullName(const butil::StringPiece& fullname) const;

    const ServiceProperty*
    FindServicePropertyByName(const butil::StringPiece& name) const;

    std::string ServerPrefix() const;

    // Mapping from hostname to corresponding SSL_CTX
    typedef butil::CaseIgnoredFlatMap<std::shared_ptr<SocketSSLContext> > CertMap;
    struct CertMaps {
        CertMap cert_map;
        CertMap wildcard_cert_map;
    };

    struct SSLContext {
        std::shared_ptr<SocketSSLContext> ctx;
        std::vector<std::string> filters;
    };
    // Mapping from [certificate + private-key] to SSLContext
    typedef butil::FlatMap<std::string, SSLContext> SSLContextMap;

    void FreeSSLContexts();

    static int SSLSwitchCTXByHostname(struct ssl_st* ssl,
                                      int* al, void* se);

    static bool AddCertMapping(CertMaps& bg, const SSLContext& ssl_ctx);
    static bool RemoveCertMapping(CertMaps& bg, const SSLContext& ssl_ctx);
    static bool ResetCertMappings(CertMaps& bg, const SSLContextMap& ctx_map);
    static bool ClearCertMapping(CertMaps& bg);

    AdaptiveMaxConcurrency& MaxConcurrencyOf(MethodProperty*);
    int MaxConcurrencyOf(const MethodProperty*) const;

    static bool CreateConcurrencyLimiter(const AdaptiveMaxConcurrency& amc,
                                         ConcurrencyLimiter** out);

    template <typename T>
    int SetServiceMaxConcurrency(T* service) {
        if (nullptr != service && nullptr != service->_status) {
            const AdaptiveMaxConcurrency* amc = &service->_max_concurrency;
            if (amc->type() == AdaptiveMaxConcurrency::UNLIMITED()) {
                amc = &_options.method_max_concurrency;
            }
            ConcurrencyLimiter* cl = nullptr;
            if (!CreateConcurrencyLimiter(*amc, &cl)) {
                LOG(ERROR) << "Fail to create ConcurrencyLimiter for method";
                return -1;
            }
            service->_status->SetConcurrencyLimiter(cl);
        }
        return 0;
    }

    DISALLOW_COPY_AND_ASSIGN(Server);

    // Put frequently-accessed data pool at first.
    SimpleDataPool* _session_local_data_pool;
    ThreadLocalOptions _tl_options;

    Status _status;
    int _builtin_service_count;
    // number of the virtual services for mapping URL to methods.
    int _virtual_service_count;
    bool _failed_to_set_max_concurrency_of_method;
    bool _failed_to_set_ignore_eovercrowded;
    Acceptor* _am;
    Acceptor* _internal_am;
    // ServerOptions.enabled_protocols used to build `_am'. Acceptors cache
    // their protocol handlers, so a different value cannot be applied by
    // restarting this Server.
    std::string _built_enabled_protocols;

    // True while StartInternal() is running, so that services added during it
    // (e.g. from bthread_init_fn) are still checked against the protocols to
    // serve.
    bool _in_start;

    // Declared whatever BRPC_WITH_FLATBUFFERS is, so the layout does not
    // depend on it. Always null when the option is OFF.
    struct FlatBuffersServiceMap;
    std::unique_ptr<FlatBuffersServiceMap> _flatbuffers_services;

    // Use method->full_name() as key
    MethodMap _method_map;

    // Use service->full_name() as key
    ServiceMap _fullname_service_map;

    // In order to be compatible with some RPC framework that
    // uses service->name() to designate an RPC service
    ServiceMap _service_map;

    // The only non-builtin service in _service_map, otherwise nullptr.
    google::protobuf::Service* _first_service;

    // Store TabInfo of services inheriting Tabbed.
    TabInfoList* _tab_info_list;

    // Store url patterns for paths without exact service names, examples:
    //   *.flv => Method
    //   abc*  => Method
    RestfulMap* _global_restful_map;

    // Default certificate which can't be reloaded
    std::shared_ptr<SocketSSLContext> _default_ssl_ctx;

    // Reloadable SSL mappings
    butil::DoublyBufferedData<CertMaps> _reload_cert_maps;

    // Holds the memory of all SSL_CTXs
    SSLContextMap _ssl_ctx_map;

    ServerOptions _options;
    butil::EndPoint _listen_addr;

    // ALPN extention protocol-list format. Server initialize this with alpns options.
    // OpenSSL API use this variable to avoid conversion at each handshake.
    std::string _raw_alpns;

    std::string _version;
    time_t _last_start_time;
    bthread_t _derivative_thread;

    bthread_keytable_pool_t* _keytable_pool;
    scoped_refptr<details::ServerTLSContext> _tls_context;

    // mutable is required for `ServerPrivateAccessor' to change this bvar
    mutable bvar::Adder<int64_t> _nerror_bvar;
    mutable bvar::PerSecond<bvar::Adder<int64_t> > _eps_bvar;
    BAIDU_CACHELINE_ALIGNMENT mutable int32_t _concurrency;
    bvar::PassiveStatus<int32_t> _concurrency_bvar;

    bool _has_progressive_read_method;
};

// Get the data attached to current searching thread. The data is created by
// ServerOptions.thread_local_data_factory and reused between different threads.
// If ServerOptions.thread_local_data_factory is nullptr, return nullptr.
// If this function is not called inside a server thread, return nullptr.
void* thread_local_data();

// Test if a dummy server was already started.
bool IsDummyServerRunning();

// Start a dummy server listening at `port'. If a dummy server was already
// running, this function does nothing and fails.
// NOTE: The second parameter(ProfilerLinker) is for linking of profiling
// functions when corresponding macros are defined, just ignore it.
// Returns 0 on success, -1 otherwise.
int StartDummyServerAt(int port, ProfilerLinker = ProfilerLinker());

} // namespace brpc

#endif  // BRPC_SERVER_H
