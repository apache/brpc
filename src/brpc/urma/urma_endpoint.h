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

#ifndef BRPC_URMA_ENDPOINT_H
#define BRPC_URMA_ENDPOINT_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include "butil/atomicops.h"
#include "butil/iobuf.h"
#include "butil/macros.h"
#include "butil/synchronization/lock.h"
#include "bthread/types.h"

#include "brpc/socket.h"

#if BRPC_WITH_URMA

#include "brpc/urma/urma_connection.h"
#include "brpc/urma/urma_handshake.h"
#include "brpc/urma/urma_handshake.pb.h"

namespace brpc {

class UrmaTransport;

namespace urma {

class UrmaHandshake;
class UrmaConnection;
struct ParsedHello;

DECLARE_bool(urma_use_polling);
DECLARE_int32(urma_poller_num);
DECLARE_bool(urma_disable_bthread);

// Per-connection application-level connect object. Returned by
// UrmaTransport::Connect(); its StartConnect spawns the client-side handshake
// bthread that drives the URMA negotiation over the already-connected TCP fd.
class UrmaConnect : public AppConnect {
    friend class UrmaEndpoint;
public:
    void StartConnect(const Socket* socket,
                      void (*done)(int err, void* data), void* data) override;
    void StopConnect(Socket*) override;

    struct RunGuard {
        explicit RunGuard(UrmaConnect* rc) : this_rc(rc) {}
        ~RunGuard() { if (this_rc) this_rc->Run(); }
        UrmaConnect* this_rc;
    };

private:
    void Run();
    void (*_done)(int, void*){nullptr};
    void* _data{nullptr};
    int _error{0};
};

// Per-Socket negotiation and brpc stream integration. Native resources live
// behind the UrmaConnection interface.
class BAIDU_CACHELINE_ALIGNMENT UrmaEndpoint {
    friend class UrmaConnect;
    friend class Socket;
    friend class ::brpc::UrmaTransport;
    friend class UrmaHandshakeClientV2;
    friend class UrmaHandshakeServerV2;
    friend class UrmaHandshakeClientV3;
    friend class UrmaHandshakeServerV3;
    friend int DrainBytes(UrmaEndpoint*, size_t);
    friend int ReadBodyAndNegotiate(UrmaEndpoint*, ParsedHello*, bool*);

public:
    explicit UrmaEndpoint(Socket* s);
    ~UrmaEndpoint();

    // ---- Global initialization / release ----
    // Initialize the selected URMA connection provider. Called once at
    // GlobalUrmaInitializeOrDie.
    static int GlobalInitialize();
    static bool GlobalRelease();

    // ---- Per-connection lifecycle ----
    // Reset the endpoint back to UNINIT for reuse.
    void Reset();

    // ---- Data path (called by UrmaTransport) ----
    // Cut data from the IOBuf list and pass it to the underlying connection.
    // Returns bytes accepted, or -1 (errno set; EAGAIN when not writable).
    ssize_t CutFromIOBufList(butil::IOBuf** data, size_t ndata);

    // Whether the endpoint can accept more sends.
    bool IsWritable() const;

    // Wait on the owning Socket's epollout butex for send capacity.
    int WaitWritable(butil::atomic<int>* butex, int expected,
                     const timespec* deadline);

    // For debug: dump endpoint state to @os.
    void DebugInfo(std::ostream& os,
                   butil::StringPiece connector = "\n") const;

    // Edge-triggered callback installed on the TCP socket when the transport
    // is URMA. Dispatches on _state (see the .cpp for the full state machine):
    //   UNINIT (server)  -> start the server handshake bthread
    //   < ESTABLISHED    -> wake the handshake bthread parked in ReadFromFd
    //   FALLBACK_TCP     -> hand off to InputMessenger::OnNewMessages
    //   ESTABLISHED      -> drain stray TCP bytes
    static void OnNewDataFromTcp(Socket* m);

    // Initialize the per-tag polling infrastructure (polling mode).
    static int PollingModeInitialize(bthread_tag_t tag,
                                     std::function<void()> callback,
                                     std::function<void()> init_fn,
                                     std::function<void()> release_fn);
    static void PollingModeRelease(bthread_tag_t tag);
    static void SetOnConnectionErrorBeforeFailHookForTest(
        void (*hook)(SocketId));

    // ---- Handshake IO helpers (also used by urma_handshake.cpp) ----
    // Read at most @len bytes from the TCP fd into @data; waits on _read_butex
    // on EAGAIN. Returns 0 on success, -1 on IO error (errno set).
    int ReadFromFd(void* data, size_t len);
    // Push @len bytes back into the TCP input processor so it can re-parse
    // them (used on fallback when the magic is not "URMA").
    void PushBackToReadBuf(const void* data, size_t len);
    // Write at most @len bytes from @data to the TCP fd; waits on
    // _epollout_butex on EAGAIN. Returns 0 on success, -1 on IO error.
    int WriteToFd(void* data, size_t len);
    // Write an IOBuf to the TCP fd (used by v3 protobuf handshake).
    int WriteToFd(butil::IOBuf& data);

    // ---- Hello builders/parsers (used by urma_handshake.cpp) ----
    // Fill the v2 binary HelloMessage with this endpoint's local params.
    void FillLocalHelloV2(v2_wire::HelloMessage* out) const;
    // Fill the v3 protobuf UrmaHello with this endpoint's local params.
    void FillLocalHelloV3(UrmaHello* out) const;
    // Write "URM3" + 4B big-endian pb_size + protobuf bytes.
    int WriteHelloV3(const UrmaHello& msg);
    // Read pb_size (4B) + protobuf bytes; parse; validate. Sets *negotiated
    // to false (returns 0) if the message is invalid.
    int ReadAndParseHelloV3(ParsedHello* out, bool* negotiated);

private:
    enum State {
        UNINIT = 0x0,
        C_ALLOC_RES   = 0x1,  // client: allocate connection resources
        C_HELLO_SEND  = 0x2,
        C_HELLO_WAIT  = 0x3,
        C_IMPORT_PEER = 0x4,  // import peer segment and receive target
        C_ACK_SEND    = 0x5,
        S_HELLO_WAIT  = 0x11,
        S_ALLOC_RES   = 0x12,
        S_IMPORT_PEER = 0x13,
        S_HELLO_SEND  = 0x14,
        S_ACK_WAIT    = 0x15,
        ESTABLISHED   = 0x100,
        FALLBACK_TCP  = 0x200,
        FAILED        = 0x300
    };

    // Process handshake at the client / server (run in a background bthread).
    static void* ProcessHandshakeAtClient(void* arg);
    static void* ProcessHandshakeAtServer(void* arg);

    // Publish per-connection resources once. DeallocateResources logically
    // closes and detaches _connection so hardware resources reclaim once the
    // last in-flight handle exits.
    int AllocateResources(UrmaConnectionRole role);
    int PublishAllocatedConnection(UrmaConnectionHandle* connection,
                                   int create_rc, int create_errno);
    void DeallocateResources();

    // Translate ParsedHello into UrmaConnectionDescription and import peer.
    int ImportPeer(const ParsedHello& peer);

    // Accept bytes only from the current, open URMA connection and append them
    // to the input stream. Return false when the delivery is rejected.
    bool AppendReceivedBytes(SocketUniquePtr& socket,
                             const UrmaConnection* source,
                             butil::IOBuf data);
    // Parse accumulated input. Uses a local InputMessageClosure when last_msg
    // is nullptr (preserving original dedicated scope), or populates *last_msg.
    void ProcessReceivedBytes(SocketUniquePtr& socket,
                              InputMessageClosure* last_msg = nullptr);
    // Forward on_bytes to the Endpoint using the already pinned Socket.
    static bool OnReceivedBytes(SocketUniquePtr& socket,
                                const UrmaConnection* source,
                                butil::IOBuf data);
    // Forward input readiness; optional last_msg allows deferred dispatch.
    static void OnInputReady(SocketUniquePtr& socket,
                             InputMessageClosure* last_msg);
    // Report an asynchronous error only if its source is the current connection.
    static void OnConnectionError(SocketId socket_id,
                                  const UrmaConnectionHandle& source,
                                  int error);

    // Caller must keep the Socket alive. Reset requires quiescent old users.
    UrmaConnection* BorrowConnection() const {
        return _published_connection.load(std::memory_order_acquire);
    }
    UrmaConnectionHandle PinConnection() const;

    inline void TryReadOnTcp();
    bool AdvanceHandshakeState(State next);
    bool CompleteHandshake(UrmaTransport* transport);
    void RecordFailedErrorOnConnect(int error);
    int FailedError() const {
        const int err = _failed_error.load(butil::memory_order_acquire);
        if (err == 0 || err == EAGAIN || err == EWOULDBLOCK || err == EINTR) {
            return EIO;
        }
        return err;
    }
    void FallbackToTcp(UrmaTransport* transport, bool process_tcp);
    void FailHandshake(UrmaTransport* transport, int error,
                       const char* reason);

    // Construct a ParsedHello from local connection description.
    void MakeLocalParsedHello(ParsedHello* out) const;

    std::string GetStateStr() const;

    // Not owned.
    Socket* _socket;

    // Handshake state.
    butil::atomic<State> _state{UNINIT};
    int _handshake_version{0};  // 0 = unnegotiated; 2 = v2; 3 = v3
    butil::atomic<int64_t> _pending_received_bytes{0};
    // Lock order: _dispatch_mutex -> _connection_mutex.
    // _connection_mutex is a leaf lock protecting _connection,
    // _published_connection, and _connection_closed; never hold it across
    // ProcessNewMessage, Close, SetFailed, or provider calls.
    mutable butil::Mutex _dispatch_mutex;
    mutable butil::Mutex _connection_mutex;

    // Owned connection handle. Published once per handshake and detached in
    // DeallocateResources/Reset; Socket-pinned hot paths after URMA_ON use
    // BorrowConnection while concurrent observers (e.g. DebugInfo) pin it.
    UrmaConnectionHandle _connection;
    std::atomic<UrmaConnection*> _published_connection{nullptr};
    // Written under _connection_mutex; read lock-free on the RX hot path to
    // avoid taking _connection_mutex per delivery.
    butil::atomic<bool> _connection_closed{false};
    // Protected by _connection_mutex; records fatal errors arriving between
    // CreateConnection() registering its CQ/event source and _connection
    // publication.
    bool _allocating_connection{false};
    butil::atomic<int> _failed_error{0};
    std::vector<std::pair<std::weak_ptr<UrmaConnection>, int>>
        _early_connection_errors;
    InputMessengerProcessor _input_processor;

    // Butex for waking the handshake bthread parked in ReadFromFd.
    butil::atomic<int>* _read_butex{nullptr};

    DISALLOW_COPY_AND_ASSIGN(UrmaEndpoint);
};

}  // namespace urma
}  // namespace brpc

#else  // BRPC_WITH_URMA

namespace brpc {
namespace urma {
class UrmaEndpoint {};
}  // namespace urma
}  // namespace brpc

#endif  // BRPC_WITH_URMA

#endif  // BRPC_URMA_ENDPOINT_H
