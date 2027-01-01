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

#ifndef BRPC_URMA_CONNECTION_H
#define BRPC_URMA_CONNECTION_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <functional>
#include <memory>
#include <ostream>
#include <sys/types.h>
#include "bthread/types.h"
#include "butil/atomicops.h"
#include "butil/iobuf.h"
#include "brpc/socket.h"

#if BRPC_WITH_URMA
namespace brpc {
class InputMessageClosure;
namespace urma {

class UrmaConnection;
class UrmaConnectionProvider;
using UrmaConnectionHandle = std::shared_ptr<UrmaConnection>;

enum class UrmaResourceMode : uint8_t { DEDICATED = 0, POOLED = 1 };
enum class UrmaConnectionRole : uint8_t { CLIENT = 0, SERVER = 1 };

struct UrmaConnectionOptions {
    SocketId socket_id = INVALID_SOCKET_ID;
    UrmaConnectionRole role = UrmaConnectionRole::CLIENT;
    bthread_tag_t tag = 0;
    bthread_keytable_pool_t* keytable_pool = nullptr;  // Borrowed.
};

struct UrmaSegmentDescription {
    std::array<uint8_t, 16> eid{};
    uint32_t uasid = 0;
    uint64_t va = 0;
    uint64_t length = 0;
    uint32_t token_id = 0;
};

// Host-order description, never serialized by copying this struct.
struct UrmaConnectionDescription {
    UrmaResourceMode mode = UrmaResourceMode::DEDICATED;
    uint32_t receive_target_id = 0;
    std::array<uint8_t, 16> eid{};
    uint32_t uasid = 0;
    uint8_t tp_type = 0;
    uint32_t recv_buffer_size = 0;
    uint32_t recv_buffer_count = 0;
    UrmaSegmentDescription segment;
};

// Backends deliver continuous ordered bytes serially per connection using an
// already pinned Socket.
struct UrmaConnectionCallbacks {
    // Deliver ordered bytes serially per connection and parse them into
    // InputMessenger. When last_msg is nullptr (dedicated backend), the
    // endpoint uses a local InputMessageClosure; when non-null (future
    // pooled backend), the trailing message is returned for deferred
    // dispatch.
    bool (*on_deliver)(SocketUniquePtr& socket,
                       const UrmaConnection* source,
                       butil::IOBuf data,
                       InputMessageClosure* last_msg) = nullptr;
    void (*on_error)(SocketId socket_id,
                     const UrmaConnectionHandle& source,
                     int error) = nullptr;
};

class UrmaConnection {
public:
    virtual ~UrmaConnection() = default;
    virtual int GetLocalDescription(UrmaConnectionDescription* out) const = 0;
    virtual int ImportPeer(const UrmaConnectionDescription& peer) = 0;
    // Enable CQ carrier / poller callbacks after the endpoint owns this
    // connection and handshake parsing has completed. Idempotent.
    virtual int EnableReceive() = 0;
    // Consume exactly the accepted continuous prefix from the caller's IOBufs.
    // Retain accepted data until completion; leave the unaccepted suffix in
    // its original IOBufs, including when a later WR fails. Return a positive
    // prefix after partial success; only an empty input returns zero.
    // The caller serializes data sends and pins the owning Socket or connection.
    virtual ssize_t CutFromIOBufList(butil::IOBuf** data, size_t ndata) = 0;
    virtual bool IsWritable() const = 0;
    // Wait on the owning Socket's epollout butex after importing the peer.
    // The caller reads expected before checking IsWritable; no pointer is retained.
    virtual int WaitWritable(butil::atomic<int>* butex, int expected,
                             const timespec* deadline) = 0;
    // Detach this logical connection: reject new sends and deliveries, and wake
    // any blocked writers without waiting for admitted sends or in-flight
    // callbacks (their handles retain hardware and buffers until exit).
    // Dedicated backends also detach their per-connection CQ carrier here;
    // pooled backends leave shared queues and CQ registrations active for other
    // live connections until UrmaConnectionProvider::Shutdown().
    virtual void Close() = 0;
    virtual void DebugInfo(std::ostream& out) const = 0;

protected:
    // Shared Socket carrier and wakeup helpers for connection backends so
    // individual backend implementations do not require direct Socket friends.
    // @adopt_user is invoked only after Socket creation and addressing succeed,
    // transferring ownership unconditionally to the carrier's BeforeRecycle hook.
    // When @fd >= 0, attaches @fd to the carrier without taking ownership so
    // Socket recycling never closes a URMA-owned JFCE fd.
    static int AttachCqCarrier(const SocketOptions& options,
                               int fd,
                               std::function<SocketUser*()> adopt_user,
                               SocketId* out_sid);
    static void DetachCqCarrier(SocketId* sid);
    static void WakeSocketEpollOut(Socket* socket);
};

// Connection resource provider. In production, the process-global provider is
// initialized once at startup and lives for the lifetime of the process. Any
// standalone provider created in tests must stop traffic, release all
// connections, and exit pollers (outside poller threads) before Shutdown() or
// destruction.
class UrmaConnectionProvider {
public:
    virtual ~UrmaConnectionProvider() = default;
    virtual int Initialize(const UrmaConnectionCallbacks& callbacks) = 0;
    virtual int CreateConnection(const UrmaConnectionOptions& options,
                                 UrmaConnectionHandle* out) = 0;
    virtual int InitializePollingMode(bthread_tag_t tag,
                                      std::function<void()> callback,
                                      std::function<void()> init_fn,
                                      std::function<void()> release_fn) = 0;
    virtual void ReleasePollingMode(bthread_tag_t tag) = 0;
    // Stop every polling group without releasing the global IOBuf pool.
    virtual void ReleaseAllPollingModes() {}
    virtual bool Shutdown() = 0;
};

// Parse the startup-only mode before initializing device and memory services.
int ConfigureUrmaResourceMode();
// Read the mode fixed by common initialization; later flag changes have no effect.
UrmaResourceMode GetUrmaResourceMode();

// Creates an uninitialized provider; unsupported modes return ENOTSUP.
int CreateUrmaConnectionProvider(UrmaResourceMode mode,
                                 std::unique_ptr<UrmaConnectionProvider>* out);

// Process owner. Initialized after the common device and memory services.
int InitializeUrmaConnectionProvider(const UrmaConnectionCallbacks& callbacks);
UrmaConnectionProvider* GetUrmaConnectionProvider();
bool ShutdownUrmaConnectionProvider();

}  // namespace urma
}  // namespace brpc
#endif  // BRPC_WITH_URMA
#endif  // BRPC_URMA_CONNECTION_H
