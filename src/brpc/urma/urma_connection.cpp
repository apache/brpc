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

#include "brpc/urma/urma_connection.h"

#if BRPC_WITH_URMA
#include <atomic>
#include <cerrno>
#include <unistd.h>
#include <gflags/gflags.h>
#include "butil/logging.h"
#include "brpc/urma/urma_dedicated_connection.h"

namespace brpc {
namespace urma {

int UrmaConnection::AttachCqCarrier(const SocketOptions& options,
                                    int fd,
                                    bool own_fd,
                                    std::function<SocketUser*()> adopt_user,
                                    SocketId* out_sid) {
    auto close_owned_fd = [&]() {
        if (own_fd && fd >= 0) {
            close(fd);
        }
    };
    if (!out_sid || !adopt_user) {
        close_owned_fd();
        errno = EINVAL;
        return -1;
    }
    *out_sid = INVALID_SOCKET_ID;
    SocketId sid = INVALID_SOCKET_ID;
    if (Socket::Create(options, &sid) < 0) {
        const int saved_errno = errno;
        close_owned_fd();
        errno = saved_errno;
        return -1;
    }
    SocketUniquePtr cq_socket;
    if (Socket::Address(sid, &cq_socket) != 0) {
        close_owned_fd();
        errno = EPIPE;
        return -1;
    }
    // Ownership transfers unconditionally to cq_socket; BeforeRecycle cleans up
    // the attached SocketUser exactly once when cq_socket is recycled.
    cq_socket->_user = adopt_user();
    if (fd >= 0 && cq_socket->ResetFileDescriptor(fd) != 0) {
        const int saved_errno = errno ? errno : EIO;
        if (cq_socket->_fd.load(butil::memory_order_acquire) == fd) {
            cq_socket->_fd.store(-1, butil::memory_order_release);
        }
        close_owned_fd();
        cq_socket->SetFailed(saved_errno, "Fail to attach CQ fd");
        errno = saved_errno;
        return -1;
    }
    *out_sid = sid;
    return 0;
}

void UrmaConnection::DetachCqCarrier(SocketId* sid, bool close_fd) {
    if (!sid || *sid == INVALID_SOCKET_ID) {
        return;
    }
    const SocketId target = *sid;
    *sid = INVALID_SOCKET_ID;
    SocketUniquePtr carrier;
    if (Socket::Address(target, &carrier) == 0) {
        if (!close_fd) {
            const int fd = carrier->_fd.load(butil::memory_order_acquire);
            if (fd >= 0) {
                carrier->_io_event.RemoveConsumer(fd);
            }
            // The provider owns the fd; carrier owns only its user hook.
            carrier->_fd.store(-1, butil::memory_order_release);
        }
        carrier->SetFailed();
    }
}

bool UrmaConnection::MatchesSocketEpollOutButex(
        const Socket* socket, const butil::atomic<int>* butex) {
    return socket != nullptr && butex != nullptr &&
           butex == socket->_epollout_butex;
}

void UrmaConnection::WakeSocketEpollOut(Socket* socket) {
    if (socket) {
        socket->WakeAsEpollOut();
    }
}

// Intentionally process-lived, like the common registered-memory service.
// No atexit cleanup: IOBuf TLS chains may outlive atexit handlers.
DEFINE_string(urma_resource_mode, "dedicated",
              "URMA resource backend: dedicated or pooled (startup only)");

namespace {
std::atomic<UrmaResourceMode> g_resource_mode{UrmaResourceMode::DEDICATED};
}  // namespace

int CreateUrmaConnectionProvider(UrmaResourceMode mode,
                                 std::unique_ptr<UrmaConnectionProvider>* out) {
    if (!out) {
        errno = EINVAL;
        return -1;
    }
    switch (mode) {
    case UrmaResourceMode::DEDICATED:
        return CreateDedicatedUrmaConnectionProvider(out);
    case UrmaResourceMode::POOLED:
        // Pooled backend will be added in follow-up PRs.
        errno = ENOTSUP;
        return -1;
    }
    errno = ENOTSUP;
    return -1;
}

int ConfigureUrmaResourceMode() {
    UrmaResourceMode mode;
    if (FLAGS_urma_resource_mode == "dedicated") {
        mode = UrmaResourceMode::DEDICATED;
    } else if (FLAGS_urma_resource_mode == "pooled") {
        mode = UrmaResourceMode::POOLED;
    } else {
        errno = EINVAL;
        return -1;
    }
    g_resource_mode.store(mode, std::memory_order_relaxed);
    return 0;
}

UrmaResourceMode GetUrmaResourceMode() {
    return g_resource_mode.load(std::memory_order_relaxed);
}

static auto* g_provider = new std::unique_ptr<UrmaConnectionProvider>;

int InitializeUrmaConnectionProvider(const UrmaConnectionCallbacks& callbacks) {
    if (*g_provider) {
        errno = EALREADY;
        return -1;
    }
    const auto mode = GetUrmaResourceMode();
    if (CreateUrmaConnectionProvider(mode, g_provider) != 0) {
        return -1;
    }
    if ((*g_provider)->Initialize(callbacks) != 0) {
        g_provider->reset();
        return -1;
    }
    return 0;
}

UrmaConnectionProvider* GetUrmaConnectionProvider() {
    return g_provider->get();
}

bool ShutdownUrmaConnectionProvider() {
    if (*g_provider) {
        if (!(*g_provider)->Shutdown()) {
            return false;
        }
        g_provider->reset();
    }
    return DrainOrphanDedicatedUrmaResources();
}

}  // namespace urma
}  // namespace brpc
#endif  // BRPC_WITH_URMA
