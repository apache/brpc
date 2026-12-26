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

#if BRPC_WITH_UBRING

#include <errno.h>

#include <gflags/gflags.h>
#include <array>
#include "butil/fd_utility.h"
#include "butil/logging.h"                   // CHECK, LOG
#include "butil/scoped_lock.h"
#include "butil/sys_byteorder.h"             // HostToNet,NetToHost
#include "bthread/bthread.h"
#include "brpc/errno.pb.h"
#include "brpc/event_dispatcher.h"
#include "brpc/input_messenger.h"
#include "brpc/socket.h"
#include "brpc/reloadable_flags.h"
#include "brpc/ubshm/ub_helper.h"
#include "brpc/ubshm/ub_endpoint.h"
#include "brpc/ubshm/shm/shm_def.h"
#include "brpc/ubshm/shm/shm_mgr.h"
#include "brpc/ubshm/common/common.h"
#include "brpc/ubshm_transport.h"
#include "brpc/ubshm/ubr_trx.h"

DECLARE_int32(task_group_ntags);

namespace brpc {
DECLARE_bool(log_connection_close);
namespace ubring {

extern bool g_skip_ub_init;
DEFINE_int32(data_queue_size, 4, "data queue size for UB");
DEFINE_bool(ub_trace_verbose, false, "Print log message verbosely");
BRPC_VALIDATE_GFLAG(ub_trace_verbose, brpc::PassValidate);
DEFINE_int32(ub_poller_num, 1, "Poller number in ub polling mode.");
DEFINE_bool(ub_poller_yield, false, "Yield thread in UBRing polling mode.");
DEFINE_bool(ub_edisp_unsched, false, "Disable event dispatcher schedule");
DEFINE_bool(ub_disable_bthread, false, "Disable bthread in UBRing polling mode.");

static const size_t IOBUF_IOV_MAX = 256;

static const char* MAGIC_STR = "UB";
static const size_t MAGIC_STR_LEN = 2;
static const size_t HELLO_MSG_LEN_MIN = 64;
static const size_t ACK_MSG_LEN = 4;
static uint16_t g_ub_hello_msg_len = 64;
static uint16_t g_ub_hello_version = 3;
static uint16_t g_ub_impl_version = 1;

static const uint32_t ACK_MSG_UB_OK = 0x1;

static butil::Mutex* g_ubring_resource_mutex = nullptr;

void HelloFormatExtension::Serialize(void* data) const {
    char* current_pos = static_cast<char*>(data);
    const uint16_t net_extension_len = butil::HostToNet16(extension_len);
    memcpy(current_pos, &net_extension_len, sizeof(net_extension_len));
    current_pos += sizeof(net_extension_len);
    const uint16_t net_format_id = butil::HostToNet16(format_id);
    memcpy(current_pos, &net_format_id, sizeof(net_format_id));
}

void HelloFormatExtension::Deserialize(const void* data) {
    const char* current_pos = static_cast<const char*>(data);
    uint16_t net_extension_len;
    memcpy(&net_extension_len, current_pos, sizeof(net_extension_len));
    extension_len = butil::NetToHost16(net_extension_len);
    current_pos += sizeof(net_extension_len);
    uint16_t net_format_id;
    memcpy(&net_format_id, current_pos, sizeof(net_format_id));
    format_id = butil::NetToHost16(net_format_id);
}

UbrDataFormat PreferredDataFormatForShmType(SHM_TYPE shm_type) {
    switch (shm_type) {
    case SHM_TYPE_IPC:
        return UBR_DATA_FORMAT_IPC_V2;
    case SHM_TYPE_UBS:
        return UBR_DATA_FORMAT_LEGACY_64;
    default:
        return UBR_DATA_FORMAT_NONE;
    }
}

UbrDataFormat SelectDataFormat(UbrDataFormat local_format,
                               uint16_t remote_format_id) {
    if ((local_format != UBR_DATA_FORMAT_LEGACY_64 &&
         local_format != UBR_DATA_FORMAT_IPC_V2) ||
        remote_format_id != static_cast<uint16_t>(local_format)) {
        return UBR_DATA_FORMAT_NONE;
    }
    return local_format;
}

void HelloMessage::Serialize(void* data) const {
    char* current_pos = static_cast<char*>(data);
    const uint16_t net_msg_len = butil::HostToNet16(msg_len);
    memcpy(current_pos, &net_msg_len, sizeof(net_msg_len));
    current_pos += sizeof(net_msg_len);
    const uint16_t net_hello_ver = butil::HostToNet16(hello_ver);
    memcpy(current_pos, &net_hello_ver, sizeof(net_hello_ver));
    current_pos += sizeof(net_hello_ver);
    const uint16_t net_impl_ver = butil::HostToNet16(impl_ver);
    memcpy(current_pos, &net_impl_ver, sizeof(net_impl_ver));
    current_pos += sizeof(net_impl_ver);
    const uint64_t net_len = butil::HostToNet64(len);
    memcpy(current_pos, &net_len, sizeof(net_len));
    current_pos += sizeof(net_len);
    memcpy(current_pos, shm_name, SHM_MAX_NAME_BUFF_LEN);
}

void HelloMessage::Deserialize(void* data) {
    char* current_pos = static_cast<char*>(data);
    uint16_t net_msg_len;
    memcpy(&net_msg_len, current_pos, sizeof(net_msg_len));
    msg_len = butil::NetToHost16(net_msg_len);
    current_pos += sizeof(net_msg_len);
    uint16_t net_hello_ver;
    memcpy(&net_hello_ver, current_pos, sizeof(net_hello_ver));
    hello_ver = butil::NetToHost16(net_hello_ver);
    current_pos += sizeof(net_hello_ver);
    uint16_t net_impl_ver;
    memcpy(&net_impl_ver, current_pos, sizeof(net_impl_ver));
    impl_ver = butil::NetToHost16(net_impl_ver);
    current_pos += sizeof(net_impl_ver);
    uint64_t net_len;
    memcpy(&net_len, current_pos, sizeof(net_len));
    len = butil::NetToHost64(net_len);
    current_pos += sizeof(net_len);
    memcpy(shm_name, current_pos, SHM_MAX_NAME_BUFF_LEN);
    // shm_name arrives verbatim from the peer and is used downstream as a
    // C-string (strncpy/strrchr/snprintf("%s")/shm allocate+map). A peer that
    // fills all SHM_MAX_NAME_BUFF_LEN bytes without a terminator would make
    // those scans run past the buffer, so force termination here.
    shm_name[SHM_MAX_NAME_BUFF_LEN - 1] = '\0';
}

std::string HelloMessage::toString() const {
    constexpr size_t MAX_LEN = 16 + 6 + 16 + 6 + 16 + 6 + 20 + 6 + SHM_MAX_NAME_BUFF_LEN + 32;
    std::array<char, MAX_LEN> buf;
    int n = snprintf(buf.data(), buf.size(),
        "msg_len=%u, hello_ver=%u, impl_ver=%u, len=%lu, shm_name=%.*s",
        msg_len,
        hello_ver,
        impl_ver,
        static_cast<unsigned long>(len),  // compatible with 32/64-bit
        static_cast<int>(SHM_MAX_NAME_BUFF_LEN),  // limit max output length
        shm_name
    );
    return std::string(buf.data(), static_cast<size_t>(n));
}

bool BuildServerShmName(const char* peer_name,
                        char (&shm_name)[SHM_MAX_NAME_BUFF_LEN]) {
    const int result = snprintf(shm_name, SHM_MAX_NAME_BUFF_LEN, "%s_%s",
                                peer_name, SERVER_SHM_NAME_SUFFIX);
    if (UNLIKELY(result < 0 || result >= SHM_MAX_NAME_BUFF_LEN)) {
        LOG(WARNING) << "Build server shared memory name failed, ret=" << result;
        return false;
    }
    return true;
}

UBShmEndpoint::UBShmEndpoint(Socket* s)
    : _socket(s)
    , _socket_id(s ? s->id() : INVALID_SOCKET_ID)
    , _state(UNINIT)
    , _ub_ring(nullptr)
{
    _read_butex = bthread::butex_create_checked<butil::atomic<int>>();
}

UBShmEndpoint::~UBShmEndpoint() {
    Reset();
    bthread::butex_destroy(_read_butex);
}

void UBShmEndpoint::Reset() {
    // DeallocateResources() closes the ring once its users are gone and drops
    // the poller registration.
    DeallocateResources();

    _negotiated_data_format = UBR_DATA_FORMAT_NONE;
    _state = UNINIT;
}

// _ring_ref and _ring_closed implement one protocol that keeps DeallocateResources()
// from closing the ring while a poller or a sender is using it:
//   user:   _ring_ref++ (seq_cst), then check _ring_closed (seq_cst)
//   owner:  _ring_closed = true (seq_cst), then read _ring_ref (seq_cst)
// Both sides access the two variables with sequential consistency, so either
// the teardown sees the counter of a new user, or the user sees the closed
// flag. Mixing in a weaker order would let a user return a ring that the
// teardown already destroyed.
bool UBShmEndpoint::AcquireRing(UBRing** ring) {
    _ring_ref.fetch_add(1, butil::memory_order_seq_cst);
    if (_ring_closed.load(butil::memory_order_seq_cst)) {
        ReleaseRing();
        return false;
    }
    *ring = _ub_ring.load(butil::memory_order_seq_cst);
    if (BAIDU_UNLIKELY(*ring == nullptr)) {
        ReleaseRing();
        return false;
    }
    return true;
}

void UBShmEndpoint::ReleaseRing() {
    // This is deliberately the only access: once the counter reads zero the
    // endpoint may close the ring and destroy itself, so a wake-up epilogue
    // here would touch freed memory.
    _ring_ref.fetch_sub(1, butil::memory_order_seq_cst);
}

void UBConnect::StartConnect(const Socket* socket,
                               void (*done)(int err, void* data),
                               void* data) {
    auto* ub_transport = static_cast<UBShmTransport*>(socket->_transport.get());
    CHECK(ub_transport->_ub_ep != nullptr);
    SocketUniquePtr s;
    if (Socket::Address(socket->id(), &s) != 0) {
        done(EFAILEDSOCKET, data);
        return;
    }
    if (!IsUBAvailable()) {
        ub_transport->_ub_ep->_state = UBShmEndpoint::FALLBACK_TCP;
        ub_transport->_ub_state = UBShmTransport::UB_OFF;
        done(0, data);
        return;
    }
    _done = done;
    _data = data;
    bthread_t tid;
    bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
    bthread_attr_set_name(&attr, "UBProcessHandshakeAtClient");
    int rc = bthread_start_background(&tid, &attr,
                                     UBShmEndpoint::ProcessHandshakeAtClient,
                                     ub_transport->_ub_ep);
    if (rc != 0) {
        LOG(ERROR) << "Fail to start handshake bthread: " << berror(rc);
        _done(rc, _data);
    } else {
        s.release();
    }
}

void UBConnect::StopConnect(Socket* socket) { }

void UBConnect::Run() {
    _done(errno, _data);
}

static void TryReadOnTcpDuringRdmaEst(Socket* s) {
    int progress = Socket::PROGRESS_INIT;
    while (true) {
        uint8_t tmp;
        ssize_t nr = read(s->fd(), &tmp, 1);
        if (nr < 0) {
            if (errno != EAGAIN) {
                const int saved_errno = errno;
                PLOG(WARNING) << "Fail to read from " << s;
                s->SetFailed(saved_errno, "Fail to read from %s: %s",
                        s->description().c_str(), berror(saved_errno));
                return;
            }
            if (!s->MoreReadEvents(&progress)) {
                break;
            }
        } else if (nr == 0) {
            s->SetEOF();
            return;
        } else {
            LOG(WARNING) << "Read unexpected data from " << s;
            s->SetFailed(EPROTO, "Read unexpected data from %s",
                    s->description().c_str());
            return;
        }
    }
}

void UBShmEndpoint::OnNewDataFromTcp(Socket* m) {
    auto* ub_transport = static_cast<UBShmTransport*>(m->_transport.get());
    UBShmEndpoint* ep = ub_transport->GetUBShmEp();
    CHECK(ep != nullptr);

    int progress = Socket::PROGRESS_INIT;
    while (true) {
        if (ep->_state == UNINIT) {
            if (!m->CreatedByConnect()) {
                if (!IsUBAvailable()) {
                    ep->_state = FALLBACK_TCP;
                    ub_transport->_ub_state = UBShmTransport::UB_OFF;
                    continue;
                }
                bthread_t tid;
                ep->_state = S_HELLO_WAIT;
                SocketUniquePtr s;
                m->ReAddress(&s);
                bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
                bthread_attr_set_name(&attr, "UBProcessHandshakeAtServer");
                if (bthread_start_background(&tid, &attr,
                            ProcessHandshakeAtServer, ep) < 0) {
                    ep->_state = UNINIT;
                    LOG(FATAL) << "Fail to start handshake bthread";
                } else {
                    s.release();
                }
            } else {
                // The connection may be closed or reset before the client
                // starts handshake. This will be handled by client handshake.
                // Ignore the exception here.
            }
        } else if (ep->_state < ESTABLISHED) {  // during handshake
            ep->_read_butex->fetch_add(1, butil::memory_order_release);
            bthread::butex_wake(ep->_read_butex);
        } else if (ep->_state == FALLBACK_TCP){  // handshake finishes
            InputMessenger::OnNewMessages(m);
            return;
        } else if (ep->_state == ESTABLISHED) {
            TryReadOnTcpDuringRdmaEst(ep->_socket);
            return;
        }
        if (!m->MoreReadEvents(&progress)) {
            break;
        }
    }
}
bool HelloNegotiationValid(HelloMessage& msg) {
    if (msg.hello_ver == g_ub_hello_version &&
        msg.impl_ver == g_ub_impl_version) {
        // This can be modified for future compatibility
        return true;
    }
    return false;
}

static const int WAIT_TIMEOUT_MS = 50;

int UBShmEndpoint::ReadFromFd(void* data, size_t len) {
    CHECK(data != nullptr);
    int nr = 0;
    size_t received = 0;
    do {
        const timespec duetime = butil::milliseconds_from_now(WAIT_TIMEOUT_MS);
        nr = read(_socket->fd(), (uint8_t*)data + received, len - received);
        if (nr < 0) {
            if (errno == EAGAIN) {
                const int expected_val = _read_butex->load(butil::memory_order_acquire);
                if (bthread::butex_wait(_read_butex, expected_val, &duetime) < 0) {
                    if (errno != EWOULDBLOCK && errno != ETIMEDOUT) {
                        return -1;
                    }
                }
            } else {
                return -1;
            }
        } else if (nr == 0) {
            errno = EEOF;
            return -1;
        } else {
            received += nr;
        }
    } while (received < len);
    return 0;
}

int UBShmEndpoint::WriteToFd(void* data, size_t len) {
    CHECK(data != nullptr);
    int nw = 0;
    size_t written = 0;
    do {
        const timespec duetime = butil::milliseconds_from_now(WAIT_TIMEOUT_MS);
        nw = write(_socket->fd(), (uint8_t*)data + written, len - written);
        if (nw < 0) {
            if (errno == EAGAIN) {
                if (_socket->WaitEpollOut(_socket->fd(), true, &duetime, false) < 0) {
                    if (errno != ETIMEDOUT) {
                        return -1;
                    }
                }
            } else {
                return -1;
            }
        } else {
            written += nw;
        }
    } while (written < len);
    return 0;
}

inline void UBShmEndpoint::TryReadOnTcp() {
    if (_socket->_nevent.fetch_add(1, butil::memory_order_acq_rel) == 0) {
        if (_state == FALLBACK_TCP) {
            InputMessenger::OnNewMessages(_socket);
        } else if (_state == ESTABLISHED) {
            TryReadOnTcpDuringRdmaEst(_socket);
        }
    }
}

void* UBShmEndpoint::ProcessHandshakeAtClient(void* arg) {
    UBShmEndpoint* ep = static_cast<UBShmEndpoint*>(arg);
    ep->_negotiated_data_format = UBR_DATA_FORMAT_NONE;
    SocketUniquePtr s(ep->_socket);
    UBConnect::RunGuard rg((UBConnect*)s->_app_connect.get());

    LOG_IF(INFO, FLAGS_ub_trace_verbose) 
        << "Start handshake on " << s->_local_side;

    uint8_t data[g_ub_hello_msg_len];

    ep->_state = C_ALLOC_SHM;
    auto* ub_transport = static_cast<UBShmTransport*>(s->_transport.get());
    size_t local_shm_len = (size_t)(FLAGS_data_queue_size) * MB_TO_BYTE;
    SHM local_trx_shm = {nullptr, local_shm_len, 0, {0}, (uint32_t)s->fd()};
    auto shm_name_str = butil::endpoint2str(s->local_side());
    const char* shm_name = shm_name_str.c_str();
    if (ep->AllocateClientResources(&local_trx_shm, shm_name) < 0) {
        LOG(WARNING) << "Fallback to tcp:" << s->description();
        ub_transport->_ub_state = UBShmTransport::UB_OFF;
        ep->_state = FALLBACK_TCP;
        return nullptr;
    }

    ep->_state = C_HELLO_SEND;
    HelloMessage local_msg{};
    local_msg.msg_len = g_ub_hello_msg_len;
    local_msg.hello_ver = g_ub_hello_version;
    local_msg.impl_ver = g_ub_impl_version;
    local_msg.len = local_shm_len;
    memcpy(local_msg.shm_name, local_trx_shm.name, SHM_MAX_NAME_BUFF_LEN);
    memcpy(data, MAGIC_STR, MAGIC_STR_LEN);
    local_msg.Serialize((char*)data + MAGIC_STR_LEN);
    if (ep->WriteToFd(data, g_ub_hello_msg_len) < 0) {
        const int saved_errno = errno;
        PLOG(WARNING) << "Fail to send hello message to server:" << s->description();
        s->SetFailed(saved_errno, "Fail to complete ubring handshake from %s: %s",
                s->description().c_str(), berror(saved_errno));
        ep->_state = FAILED;
        return nullptr;
    }
    LOG_IF(INFO, FLAGS_ub_trace_verbose) << "client handshake message : " << local_msg.toString();

    ep->_state = C_HELLO_WAIT;
    if (ep->ReadFromFd(data, MAGIC_STR_LEN) < 0) {
        const int saved_errno = errno;
        PLOG(WARNING) << "Fail to get hello message from server:" << s->description();
        s->SetFailed(saved_errno, "Fail to complete ubring handshake from %s: %s",
                s->description().c_str(), berror(saved_errno));
        ep->_state = FAILED;
        return nullptr;
    }
    if (memcmp(data, MAGIC_STR, MAGIC_STR_LEN) != 0) {
        LOG(WARNING) << "Read unexpected data during handshake:" << s->description();
        s->SetFailed(EPROTO, "Fail to complete ubring handshake from %s: %s",
                s->description().c_str(), berror(EPROTO));
        ep->_state = FAILED;
        return nullptr;
    }

    if (ep->ReadFromFd(data, HELLO_MSG_LEN_MIN - MAGIC_STR_LEN) < 0) {
        const int saved_errno = errno;
        PLOG(WARNING) << "Fail to get Hello Message from server:" << s->description();
        s->SetFailed(saved_errno, "Fail to complete ubring handshake from %s: %s",
                s->description().c_str(), berror(saved_errno));
        ep->_state = FAILED;
        return nullptr;
    }
    HelloMessage remote_msg;
    remote_msg.Deserialize(data);
    if (remote_msg.msg_len != HELLO_MSG_LEN_MIN) {
        LOG(WARNING) << "Fail to parse Hello Message length from server:"
                     << s->description();
        s->SetFailed(EPROTO, "Fail to complete ubring handshake from %s: %s",
                s->description().c_str(), berror(EPROTO));
        ep->_state = FAILED;
        return nullptr;
    }

    const UbrDataFormat local_format =
        PreferredDataFormatForShmType(GetShmType());
    UbrDataFormat selected_format = UBR_DATA_FORMAT_NONE;
    if (!HelloNegotiationValid(remote_msg)) {
        LOG(WARNING) << "Fail to negotiate with server, fallback to tcp:"
                     << s->description();
        ub_transport->_ub_state = UBShmTransport::UB_OFF;
    } else {
        HelloFormatExtension local_extension = {
            HelloFormatExtension::WIRE_SIZE,
            static_cast<uint16_t>(local_format)};
        local_extension.Serialize(data);
        ep->_state = C_FORMAT_SEND;
        if (ep->WriteToFd(data, HelloFormatExtension::WIRE_SIZE) < 0) {
            const int saved_errno = errno;
            PLOG(WARNING) << "Fail to send format extension to server:"
                          << s->description();
            s->SetFailed(saved_errno,
                    "Fail to complete ubring handshake from %s: %s",
                    s->description().c_str(), berror(saved_errno));
            ep->_state = FAILED;
            return nullptr;
        }

        ep->_state = C_FORMAT_WAIT;
        if (ep->ReadFromFd(data, HelloFormatExtension::WIRE_SIZE) < 0) {
            const int saved_errno = errno;
            PLOG(WARNING) << "Fail to read format extension from server:"
                          << s->description();
            s->SetFailed(saved_errno,
                    "Fail to complete ubring handshake from %s: %s",
                    s->description().c_str(), berror(saved_errno));
            ep->_state = FAILED;
            return nullptr;
        }
        HelloFormatExtension remote_extension;
        remote_extension.Deserialize(data);
        if (remote_extension.extension_len == HelloFormatExtension::WIRE_SIZE) {
            selected_format =
                SelectDataFormat(local_format, remote_extension.format_id);
        }
        if (selected_format == UBR_DATA_FORMAT_NONE) {
            LOG(WARNING) << "Fail to negotiate data format with server, "
                         << "fallback to tcp:" << s->description();
            ub_transport->_ub_state = UBShmTransport::UB_OFF;
        } else {
            ep->_state = C_MAP_REMOTE_SHM;
            bool mapped = false;
            UBRing* ring = nullptr;
            if (ep->AcquireRing(&ring)) {
                mapped = ring->UbrMapRemoteShm(
                    &local_trx_shm, shm_name, remote_msg.len,
                    selected_format) >= 0;
                ep->ReleaseRing();
            }
            if (!mapped) {
                LOG(WARNING) << "Fail to map the remote shm, fallback to tcp:"
                             << s->description();
                ub_transport->_ub_state = UBShmTransport::UB_OFF;
            } else {
                ub_transport->_ub_state = UBShmTransport::UB_ON;
            }
        }
    }

    ep->_state = C_ACK_SEND;
    uint32_t flags = 0;
    if (ub_transport->_ub_state != UBShmTransport::UB_OFF) {
        flags |= ACK_MSG_UB_OK;
    }
    const uint32_t net_flags = butil::HostToNet32(flags);
    memcpy(data, &net_flags, sizeof(net_flags));
    if (ep->WriteToFd(data, ACK_MSG_LEN) < 0) {
        const int saved_errno = errno;
        PLOG(WARNING) << "Fail to send Ack Message to server:" << s->description();
        s->SetFailed(saved_errno, "Fail to complete ubring handshake from %s: %s",
                s->description().c_str(), berror(saved_errno));
        ep->_state = FAILED;
        return nullptr;
    }

    if (ub_transport->_ub_state == UBShmTransport::UB_ON) {
        ep->_negotiated_data_format = selected_format;
        ep->_state = ESTABLISHED;
        UBRing* ring = nullptr;
        if (ep->AcquireRing(&ring)) {
            ring->UbrUnlinkLocalShm();
            ep->ReleaseRing();
        }
        LOG_IF(INFO, FLAGS_ub_trace_verbose) 
            << "Client handshake ends (use ubring) on " << s->description();
    } else {
        ep->_state = FALLBACK_TCP;
        LOG_IF(INFO, FLAGS_ub_trace_verbose) 
            << "Client handshake ends (use tcp) on " << s->description();
    }

    errno = 0;

    return nullptr;
}

void* UBShmEndpoint::ProcessHandshakeAtServer(void* arg) {
    UBShmEndpoint* ep = static_cast<UBShmEndpoint*>(arg);
    ep->_negotiated_data_format = UBR_DATA_FORMAT_NONE;
    SocketUniquePtr s(ep->_socket);

    LOG_IF(INFO, FLAGS_ub_trace_verbose)
        << "Start handshake on " << s->description();

    uint8_t data[g_ub_hello_msg_len];

    ep->_state = S_HELLO_WAIT;
    if (ep->ReadFromFd(data, MAGIC_STR_LEN) < 0) {
        const int saved_errno = errno;
        PLOG(WARNING) << "Fail to read Hello Message from client:" << s->description() << " " << s->_remote_side;
        s->SetFailed(saved_errno, "Fail to complete ubring handshake from %s: %s",
                s->description().c_str(), berror(saved_errno));
        ep->_state = FAILED;
        return nullptr;
    }
    auto* ub_transport = static_cast<UBShmTransport*>(s->_transport.get());
    if (memcmp(data, MAGIC_STR, MAGIC_STR_LEN) != 0) {
        LOG_IF(INFO, FLAGS_ub_trace_verbose) << "It seems that the "
            << "client does not use RDMA, fallback to TCP:"
            << s->description();
        s->fd_input_processor().read_buf().append(data, MAGIC_STR_LEN);
        ep->_state = FALLBACK_TCP;
        ub_transport->_ub_state = UBShmTransport::UB_OFF;
        ep->TryReadOnTcp();
        return nullptr;
    }

    if (ep->ReadFromFd(data, g_ub_hello_msg_len - MAGIC_STR_LEN) < 0) {
        const int saved_errno = errno;
        PLOG(WARNING) << "Fail to read Hello Message from client:" << s->description();
        s->SetFailed(saved_errno, "Fail to complete ubring handshake from %s: %s",
                s->description().c_str(), berror(saved_errno));
        ep->_state = FAILED;
        return nullptr;
    }

    HelloMessage remote_msg;
    remote_msg.Deserialize(data);
    LOG_IF(INFO, FLAGS_ub_trace_verbose) << "server receive handshake message : " << remote_msg.toString();
    if (remote_msg.msg_len != HELLO_MSG_LEN_MIN) {
        LOG(WARNING) << "Fail to parse Hello Message length from client:"
                     << s->description();
        s->SetFailed(EPROTO, "Fail to complete ubring handshake from %s: %s",
                s->description().c_str(), berror(EPROTO));
        ep->_state = FAILED;
        return nullptr;
    }
    const UbrDataFormat local_format =
        PreferredDataFormatForShmType(GetShmType());
    if (!HelloNegotiationValid(remote_msg)) {
        LOG(WARNING) << "Fail to negotiate with client, fallback to tcp:"
                     << s->description();
        ub_transport->_ub_state = UBShmTransport::UB_OFF;
    } else {
        ep->_state = S_ALLOC_SHM;
        ubring::SHM remote_trx_shm = {nullptr, remote_msg.len, 0, {0}, (uint32_t)ep->_socket->fd()};
        strncpy(remote_trx_shm.name, remote_msg.shm_name, SHM_MAX_NAME_BUFF_LEN);

        size_t local_shm_len = (size_t)(FLAGS_data_queue_size) * MB_TO_BYTE;
        // server-side shared memory name
        ubring::SHM local_trx_shm = {nullptr, local_shm_len, 0, {0}, (uint32_t)ep->_socket->fd()};
        char client_name[SHM_MAX_NAME_BUFF_LEN];
        strncpy(client_name, remote_msg.shm_name, SHM_MAX_NAME_BUFF_LEN);

        char *client_ip_port = strrchr(client_name, '_');
        if (client_ip_port != nullptr) {
            *client_ip_port = '\0';
        }
        const bool server_name_valid =
            BuildServerShmName(client_name, local_trx_shm.name);
        if (!server_name_valid) {
            ub_transport->_ub_state = UBShmTransport::UB_OFF;
        }
        if (server_name_valid &&
            ep->AllocateServerResources(&remote_trx_shm, &local_trx_shm,
                                        local_format) < 0) {
            LOG(WARNING) << "Fail to allocate ub resources, fallback to tcp:"
                         << s->description();
            ub_transport->_ub_state = UBShmTransport::UB_OFF;
        }
    }

    ep->_state = S_HELLO_SEND;
    HelloMessage local_msg{};
    local_msg.msg_len = g_ub_hello_msg_len;
    if (ub_transport->_ub_state == UBShmTransport::UB_OFF) {
        local_msg.impl_ver = 0;
        local_msg.hello_ver = 0;
    } else {
        local_msg.hello_ver = g_ub_hello_version;
        local_msg.impl_ver = g_ub_impl_version;
        local_msg.len = (FLAGS_data_queue_size) * MB_TO_BYTE;
        memcpy(local_msg.shm_name, remote_msg.shm_name, SHM_MAX_NAME_BUFF_LEN);
    }
    memcpy(data, MAGIC_STR, MAGIC_STR_LEN);
    local_msg.Serialize((char*)data + MAGIC_STR_LEN);
    if (ep->WriteToFd(data, g_ub_hello_msg_len) < 0) {
        const int saved_errno = errno;
        PLOG(WARNING) << "Fail to send Hello Message to client:" << s->description();
        s->SetFailed(saved_errno, "Fail to complete ub handshake from %s: %s",
                s->description().c_str(), berror(saved_errno));
        ep->_state = FAILED;
        return nullptr;
    }

    UbrDataFormat selected_format = UBR_DATA_FORMAT_NONE;
    if (HelloNegotiationValid(remote_msg) &&
        HelloNegotiationValid(local_msg)) {
        ep->_state = S_FORMAT_WAIT;
        if (ep->ReadFromFd(data, HelloFormatExtension::WIRE_SIZE) < 0) {
            const int saved_errno = errno;
            PLOG(WARNING) << "Fail to read format extension from client:"
                          << s->description();
            s->SetFailed(saved_errno,
                    "Fail to complete ubring handshake from %s: %s",
                    s->description().c_str(), berror(saved_errno));
            ep->_state = FAILED;
            return nullptr;
        }
        HelloFormatExtension remote_extension;
        remote_extension.Deserialize(data);
        HelloFormatExtension local_extension = {
            HelloFormatExtension::WIRE_SIZE, UBR_DATA_FORMAT_NONE};
        if (remote_extension.extension_len == HelloFormatExtension::WIRE_SIZE) {
            selected_format =
                SelectDataFormat(local_format, remote_extension.format_id);
        }
        if (selected_format != UBR_DATA_FORMAT_NONE) {
            local_extension.format_id =
                static_cast<uint16_t>(selected_format);
        } else {
            ub_transport->_ub_state = UBShmTransport::UB_OFF;
        }
        local_extension.Serialize(data);
        ep->_state = S_FORMAT_SEND;
        if (ep->WriteToFd(data, HelloFormatExtension::WIRE_SIZE) < 0) {
            const int saved_errno = errno;
            PLOG(WARNING) << "Fail to send format extension to client:"
                          << s->description();
            s->SetFailed(saved_errno,
                    "Fail to complete ubring handshake from %s: %s",
                    s->description().c_str(), berror(saved_errno));
            ep->_state = FAILED;
            return nullptr;
        }
    }

    ep->_state = S_ACK_WAIT;
    if (ep->ReadFromFd(data, ACK_MSG_LEN) < 0) {
        const int saved_errno = errno;
        PLOG(WARNING) << "Fail to read ack message from client:" << s->description();
        s->SetFailed(saved_errno, "Fail to complete ubring handshake from %s: %s",
                s->description().c_str(), berror(saved_errno));
        ep->_state = FAILED;
        return nullptr;
    }

    uint32_t net_flags;
    memcpy(&net_flags, data, sizeof(net_flags));
    const uint32_t flags = butil::NetToHost32(net_flags);
    if (flags & ACK_MSG_UB_OK) {
        if (ub_transport->_ub_state == UBShmTransport::UB_OFF ||
            selected_format == UBR_DATA_FORMAT_NONE) {
            LOG(WARNING) << "Invalid successful ACK from client:"
                         << s->description();
            s->SetFailed(EPROTO, "Fail to complete ub handshake from %s: %s",
                    s->description().c_str(), berror(EPROTO));
            ep->_state = FAILED;
            return nullptr;
        } else {
            ub_transport->_ub_state = UBShmTransport::UB_ON;
            ep->_negotiated_data_format = selected_format;
            ep->_state = ESTABLISHED;
            UBRing* ring = nullptr;
            if (ep->AcquireRing(&ring)) {
                ring->UbrUnlinkLocalShm();
                ep->ReleaseRing();
            }
            LOG_IF(INFO, FLAGS_ub_trace_verbose) 
                << "Server handshake ends (use ubring) on " << s->description();
        }
    } else {
        ub_transport->_ub_state = UBShmTransport::UB_OFF;
        ep->_state = FALLBACK_TCP;
        LOG_IF(INFO, FLAGS_ub_trace_verbose) 
            << "Server handshake ends (use tcp) on " << s->description();
    }
    ep->TryReadOnTcp();

    return nullptr;
}

static inline bool IsRingWritable(UBRing* ring) {
    return ring->IsUbrTrxWriteable(EPOLLET) == 0;
}

bool UBShmEndpoint::IsWritable() {
    if (BAIDU_UNLIKELY(g_skip_ub_init)) {
        // Just for UT
        return false;
    }
    UBRing* ring = nullptr;
    if (!AcquireRing(&ring)) {
        return false;
    }
    const bool writable = IsRingWritable(ring);
    ReleaseRing();
    return writable;
}

ssize_t UBShmEndpoint::CutFromIOBufList(butil::IOBuf** from, size_t ndata) {
    if (BAIDU_UNLIKELY(g_skip_ub_init)) {
        // Just for UT
        errno = EAGAIN;
        return -1;
    }
    if (BAIDU_UNLIKELY(ndata == 0)) {
        return 0;
    }
    struct iovec vec[IOBUF_IOV_MAX];
    size_t nvec = 0;
    for (size_t i = 0; i < ndata; ++i) {
        const butil::IOBuf* p = from[i];
        const size_t nref = p->backing_block_num();
        for (size_t j = 0; j < nref && nvec < IOBUF_IOV_MAX; ++j, ++nvec) {
            butil::StringPiece sp = p->backing_block(j);
            vec[nvec].iov_base = const_cast<char*>(sp.data());
            vec[nvec].iov_len = sp.size();
        }
    }

    UBRing* ring = nullptr;
    if (BAIDU_UNLIKELY(!AcquireRing(&ring))) {
        // The endpoint is being released.
        errno = EPIPE;
        return -1;
    }
    ssize_t nw = 0;
    errno = 0;
    nw = ring->UbrTrxWritev(vec, nvec);
    ReleaseRing();
    if (UNLIKELY(nw == -1)) {
        if (errno == EMSGSIZE) {
            LOG(ERROR) << "Non-blocking send msg failed, message is larger than ubring capacity.";
        } else {
            LOG(ERROR) << "Non-blocking send msg in failed, connection has been closed.";
            errno = EPIPE;
        }
    } else if (UNLIKELY(nw == UBRING_RETRY)) {
        errno = EAGAIN;
        nw = -1;
    }
    if (nw <= 0) {
        return nw;
    }
    size_t npop_all = nw;
    for (size_t i = 0; i < ndata; ++i) {
        npop_all -= from[i]->pop_front(npop_all);
        if (npop_all == 0) {
            break;
        }
    }
    return nw;
}

int UBShmEndpoint::AllocateClientResources(ubring::SHM* local_trx_shm, const char* shm_name) {
    if (BAIDU_UNLIKELY(g_skip_ub_init)) {
        // For UT
        return 0;
    }

    CHECK(_ub_ring.load(butil::memory_order_relaxed) == nullptr);
    // TODO: Pooling management
    std::unique_ptr<UBRing> ring(new UBRing());

    SocketOptions options;
    options.keytable_pool = _socket->_keytable_pool;
    SocketId poller_sid = INVALID_SOCKET_ID;
    if (Socket::Create(options, &poller_sid) < 0) {
        PLOG(WARNING) << "Fail to create socket for UBRing poller";
        return -1;
    }
    // The poller resolves the endpoint from the owning Socket, see PollerUser.
    // Attach the user only now: Socket::Create() may fail before it takes
    // ownership of the user, which would leak it.
    SocketUniquePtr poller_socket;
    if (Socket::Address(poller_sid, &poller_socket) != 0) {
        LOG(WARNING) << "Fail to address the socket for UBRing poller";
        ReleasePollerSocket(poller_sid);
        return -1;
    }
    poller_socket->set_user(new PollerUser(_socket_id));
    auto& pollers = _poller_groups[bthread_self_tag()].pollers;
    if (BAIDU_UNLIKELY(pollers.empty())) {
        LOG(ERROR) << "No UBRing poller for bthread_tag=" << bthread_self_tag();
        ReleasePollerSocket(poller_sid);
        return -1;
    }
    int ret = ring->UbrAllocateLocalShm(local_trx_shm, shm_name);
    if (ret != 0) {
        ReleasePollerSocket(poller_sid);
        return ret;
    }
    // Publish the registration and let the poller poll the endpoint. The lock
    // keeps a concurrent PollerRegisterEvent() from seeing the new socket id
    // before the ADD that creates its poller entry.
    BAIDU_SCOPED_LOCK(_poller_mutex);
    _poller.store(&pollers[butil::fmix32(poller_sid) % pollers.size()],
                  butil::memory_order_seq_cst);
    _poller_sid.store(poller_sid, butil::memory_order_seq_cst);
    _ring_closed.store(false, butil::memory_order_seq_cst);
    _ub_ring.store(ring.release(), butil::memory_order_seq_cst);
    EnqueuePollerOp(PollerSidOp::ADD, EPOLLIN);
    return 0;
}

int UBShmEndpoint::AllocateServerResources(ubring::SHM* remote_trx_shm,
                                           ubring::SHM* local_trx_shm,
                                           UbrDataFormat format) {
    if (BAIDU_UNLIKELY(g_skip_ub_init)) {
        // For UT
        return 0;
    }

    CHECK(_ub_ring.load(butil::memory_order_relaxed) == nullptr);
    // TODO: Pooling management
    std::unique_ptr<UBRing> ring(new UBRing());

    SocketOptions options;
    options.keytable_pool = _socket->_keytable_pool;
    SocketId poller_sid = INVALID_SOCKET_ID;
    if (Socket::Create(options, &poller_sid) < 0) {
        PLOG(WARNING) << "Fail to create socket for UBRing poller";
        return -1;
    }
    // The poller resolves the endpoint from the owning Socket, see PollerUser.
    // Attach the user only now: Socket::Create() may fail before it takes
    // ownership of the user, which would leak it.
    SocketUniquePtr poller_socket;
    if (Socket::Address(poller_sid, &poller_socket) != 0) {
        LOG(WARNING) << "Fail to address the socket for UBRing poller";
        ReleasePollerSocket(poller_sid);
        return -1;
    }
    poller_socket->set_user(new PollerUser(_socket_id));
    auto& pollers = _poller_groups[bthread_self_tag()].pollers;
    if (BAIDU_UNLIKELY(pollers.empty())) {
        LOG(ERROR) << "No UBRing poller for bthread_tag=" << bthread_self_tag();
        ReleasePollerSocket(poller_sid);
        return -1;
    }
    int ret = ring->UbrAllocateServerShm(
        remote_trx_shm, local_trx_shm, format);
    if (ret != 0) {
        ReleasePollerSocket(poller_sid);
        return ret;
    }
    // Publish the registration and let the poller poll the endpoint. The lock
    // keeps a concurrent PollerRegisterEvent() from seeing the new socket id
    // before the ADD that creates its poller entry.
    BAIDU_SCOPED_LOCK(_poller_mutex);
    _poller.store(&pollers[butil::fmix32(poller_sid) % pollers.size()],
                  butil::memory_order_seq_cst);
    _poller_sid.store(poller_sid, butil::memory_order_seq_cst);
    _ring_closed.store(false, butil::memory_order_seq_cst);
    _ub_ring.store(ring.release(), butil::memory_order_seq_cst);
    EnqueuePollerOp(PollerSidOp::ADD, EPOLLIN);
    return ret;
}

void UBShmEndpoint::ReleasePollerSocket(SocketId poller_sid) {
    // SetFailed() addresses the socket first: when that fails the socket is
    // already failed or recycled and only has to be dereferenced.
    Socket::SetFailed(poller_sid);
}

void UBShmEndpoint::DeallocateResources() {
    UBRing* ring = nullptr;
    SocketId poller_sid = INVALID_SOCKET_ID;
    {
        // Holding _poller_mutex orders the REMOVE below after every ADD/MOD
        // that a sender enqueued, and orders it before the registration is
        // cleared, so a sender that captured this registration can no longer
        // enqueue an op for it.
        BAIDU_SCOPED_LOCK(_poller_mutex);
        // Stop handing the ring out first (see the protocol above
        // AcquireRing()), so that no new user can start.
        _ring_closed.store(true, butil::memory_order_seq_cst);
        ring = _ub_ring.exchange(nullptr, butil::memory_order_seq_cst);
        if (ring == nullptr) {
            return;
        }
        // Remove the socket id from the poller set so that the poller stops
        // polling this endpoint as well.
        EnqueuePollerOp(PollerSidOp::REMOVE, EPOLLET);
        poller_sid = _poller_sid.exchange(INVALID_SOCKET_ID,
                                          butil::memory_order_seq_cst);
        _poller.store(nullptr, butil::memory_order_seq_cst);
    }
    if (INVALID_SOCKET_ID != poller_sid) {
        SocketUniquePtr s;
        if (Socket::Address(poller_sid, &s) == 0) {
            s->_fd = -1;
            s->SetFailed();
        }
    }
    // A poller or a sender may be inside the ring right now: closing the trx
    // invalidates the shared memory it reads, so wait for it to leave. Such a
    // user never releases the endpoint by itself (the poller keeps the owning
    // Socket referenced and the other users do not touch it), so the wait
    // ends.
    // The counter is polled instead of being waited on with a butex: the last
    // ReleaseRing() must be a single atomic op, so that nothing touches this
    // endpoint after the counter reached zero and the ring is closed. Sleep
    // briefly at first to keep the teardown responsive, then back off so that
    // a long wait (e.g. a handshake that is mapping the shared memory) does not
    // wake up this thread all the time.
    int sleep_us = 10;
    while (_ring_ref.load(butil::memory_order_seq_cst) != 0) {
        bthread_usleep(sleep_us);
        if (sleep_us < 1000) {
            sleep_us *= 2;
        }
    }
    ring->UbrTrxClose();
    delete ring;
}

void UBShmEndpoint::PollIn(UBShmEndpoint* ep, Socket* s, UBRing* ring,
                           uint32_t ep_event) {
    InputMessageClosure last_msg;
    while (true) {
        // A busy peer may keep the ring readable for a long time and this loop
        // drains it until it is empty. Leave as soon as the endpoint is being
        // released, otherwise the teardown would wait for the peer to stop
        // sending.
        if (BAIDU_UNLIKELY(ep->_ring_closed.load(butil::memory_order_seq_cst))) {
            return;
        }
        int ret = ring->IsUbrTrxReadable(ep_event);
        if (ret < 0) {
            return;
        }

        InputMessengerProcessor& processor = s->fd_input_processor();
        bool read_eof = false;
        while (!read_eof) {
            if (BAIDU_UNLIKELY(
                    ep->_ring_closed.load(butil::memory_order_seq_cst))) {
                return;
            }
            const int64_t received_us = butil::cpuwide_time_us();
            const int64_t base_realtime = butil::gettimeofday_us() - received_us;

            const ssize_t nr = processor.read_buf().append_from_reader(
                ring, processor.OnceReadSize());
            if (nr <= 0) {
                if (0 == nr) {
                    // Set `read_eof' flag and proceed to feed EOF into `Protocol'
                    // (implied by an empty processor.read_buf()), which may produce
                    // a new `InputMessageBase' under some protocols such as HTTP
                    LOG_IF(WARNING, FLAGS_log_connection_close) << *s << " was closed by remote side";
                    read_eof = true;
                } else if (errno != EAGAIN) {
                    if (errno == EINTR) {
                        continue;
                    }
                    const int saved_errno = errno;
                    PLOG(WARNING) << "Fail to read from " << *s;
                    s->SetFailed(saved_errno, "Fail to read from %s: %s",
                                 s->description().c_str(), berror(saved_errno));
                    return;
                } else {
                    return;
                }
            }

            if (processor.ProcessNewMessage(nr, read_eof, received_us,
                                            base_realtime, &last_msg) < 0) {
                return;
            }
        }

        if (read_eof) {
            s->SetEOF();
        }
    }
}

void UBShmEndpoint::PollOut(Socket* s, UBRing* ring) {
    if (IsRingWritable(ring)) {
        s->WakeAsEpollOut();
    }
}

int UBShmEndpoint::GlobalInitialize() {
    g_ubring_resource_mutex = new butil::Mutex;
    _poller_groups = std::vector<PollerGroup>(FLAGS_task_group_ntags);
    return 0;
}

void UBShmEndpoint::GlobalRelease() {
    for (int i = 0; i < FLAGS_task_group_ntags; ++i) {
        PollingModeRelease(i);
    }
}

std::vector<UBShmEndpoint::PollerGroup> UBShmEndpoint::_poller_groups;

int UBShmEndpoint::PollingModeInitialize(bthread_tag_t tag,
                                        std::function<void()> callback,
                                        std::function<void()> init_fn,
                                        std::function<void()> release_fn) {
    auto& group = _poller_groups[tag];
    auto& pollers = group.pollers;
    auto& running = group.running;
    bool expected = false;
    if (!running.compare_exchange_strong(expected, true)) {
        return 0;
    }
    struct FnArgs {
        Poller* poller;
        std::atomic<bool>* running;
    };
    auto fn = [](void* p) -> void* {
        std::unique_ptr<FnArgs> args(static_cast<FnArgs*>(p));
        auto poller = args->poller;
        auto running = args->running;
        // Socket id -> events to poll for.
        std::unordered_map<SocketId, uint32_t> poller_sids;
        // Sids to forget after an iteration, see the loop below.
        std::vector<SocketId> released_sids;
        PollerSidOp op;

        if (poller->init_fn) {
            poller->init_fn();
        }
        while (running->load(std::memory_order_relaxed)) {
            while (poller->op_queue.Dequeue(op)) {
                if (op.type == PollerSidOp::ADD) {
                    // Keep the events of an entry that is already there.
                    poller_sids.emplace(op.sid, op.events);
                } else if (op.type == PollerSidOp::REMOVE) {
                    poller_sids.erase(op.sid);
                } else if (op.type == PollerSidOp::MOD) {
                    poller_sids[op.sid] = op.events;
                }
            }
            // An endpoint can be released while a poller is resolving it, so
            // its id must not stay registered and be resolved again on every
            // poll.
            released_sids.clear();
            for (const auto& entry : poller_sids) {
                const SocketId sid = entry.first;
                const uint32_t events = entry.second;
                SocketUniquePtr poller_socket;
                if (Socket::Address(sid, &poller_socket) < 0) {
                    released_sids.push_back(sid);
                    continue;
                }
                auto* user = static_cast<PollerUser*>(poller_socket->user());
                if (user == nullptr) {
                    released_sids.push_back(sid);
                    continue;
                }
                // Resolve the endpoint from the owning Socket and keep that
                // Socket referenced: the endpoint may be released concurrently
                // by Reset() and must not be dereferenced directly.
                SocketUniquePtr owner;
                if (Socket::Address(user->owner_id, &owner) < 0) {
                    released_sids.push_back(sid);
                    continue;
                }
                auto* transport =
                    static_cast<UBShmTransport*>(owner->_transport.get());
                UBShmEndpoint* ep = transport->GetUBShmEp();
                UBRing* ring = nullptr;
                if (!ep->AcquireRing(&ring)) {
                    released_sids.push_back(sid);
                    continue;
                }
                // This entry may be the stale registration of a previous
                // connection: the endpoint can be reset and registered again on
                // another poller while this one was resolving it, and
                // AcquireRing() then returns the new ring. Polling it here
                // would make two pollers read the same ring and input buffer.
                if (ep->_poller_sid.load(butil::memory_order_seq_cst) != sid) {
                    ep->ReleaseRing();
                    released_sids.push_back(sid);
                    continue;
                }

#ifdef UNIT_TEST
                PollerHook poller_hook =
                    PollerHookForTest().load(butil::memory_order_acquire);
                if (poller_hook != nullptr) {
                    poller_hook(ep);
                }
#endif
                if (events & EPOLLIN) {
                    PollIn(ep, owner.get(), ring, events);
                }

                if (events & EPOLLOUT) {
                    PollOut(owner.get(), ring);
                }
                ep->ReleaseRing();
            }
            for (size_t i = 0; i < released_sids.size(); ++i) {
                poller_sids.erase(released_sids[i]);
            }
            if (poller->callback) {
                poller->callback();
            }
            if (FLAGS_ub_poller_yield) {
                bthread_yield();
            }
        }

        if (poller->release_fn) {
            poller->release_fn();
        }

        return nullptr;
    };
    for (int i = 0; i < FLAGS_ub_poller_num; ++i) {
        auto args = new FnArgs{&pollers[i], &running};
        auto attr = FLAGS_ub_disable_bthread ? BTHREAD_ATTR_PTHREAD
                                               : BTHREAD_ATTR_NORMAL;
        attr.tag = tag;
        bthread_attr_set_name(&attr, "UBPolling");
        pollers[i].callback = callback;
        pollers[i].init_fn = init_fn; 
        pollers[i].release_fn = release_fn;
        auto rc = bthread_start_background(&pollers[i].tid, &attr, fn, args);
        if (rc != 0) {
            LOG(ERROR) << "Fail to start ubring polling bthread";
            return -1;
        }
    }
    return 0;
}

void UBShmEndpoint::PollingModeRelease(bthread_tag_t tag) {
    auto& group = _poller_groups[tag];
    auto& pollers = group.pollers;
    auto& running = group.running;
    running.store(false, std::memory_order_relaxed);
    for (int i = 0; i < FLAGS_ub_poller_num; ++i) {
        bthread_join(pollers[i].tid, nullptr);
    }
}

#ifdef UNIT_TEST
butil::atomic<PollerHook>& PollerHookForTest() {
    static butil::atomic<PollerHook> hook{nullptr};
    return hook;
}
#endif

void UBShmEndpoint::PollerRegisterEvent(PollerSidOp::OpType op,
                                        uint32_t events) {
    BAIDU_SCOPED_LOCK(_poller_mutex);
    // A sender may register EPOLLOUT after DeallocateResources() stopped
    // handing out the ring. Such an op must not reach the poller: it would be
    // applied after the REMOVE of the teardown and put the socket id back into
    // the poller set. The lock makes this check and the enqueue atomic with
    // respect to DeallocateResources().
    if (op != PollerSidOp::REMOVE &&
        _ring_closed.load(butil::memory_order_seq_cst)) {
        return;
    }
    EnqueuePollerOp(op, events);
}

void UBShmEndpoint::EnqueuePollerOp(PollerSidOp::OpType op, uint32_t events) {
    const SocketId sid = _poller_sid.load(butil::memory_order_seq_cst);
    if (INVALID_SOCKET_ID == sid) {
        return;
    }
    Poller* poller = _poller.load(butil::memory_order_seq_cst);
    if (poller == nullptr) {
        // The endpoint is released or not published yet.
        return;
    }
    poller->op_queue.Enqueue(PollerSidOp{sid, events, op});
}

}  // namespace ubring
}  // namespace brpc

#endif  // if BRPC_WITH_UBRING
