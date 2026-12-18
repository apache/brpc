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

#include <errno.h>
#include <gflags/gflags.h>
#include <unistd.h>
#include <ctime>
#include <limits>
#include "bthread/bthread.h"
#include "butil/logging.h"
#include "butil/scoped_lock.h"
#include "brpc/socket.h"
#include "brpc/ubshm/ub_ring.h"
#include "brpc/ubshm/ub_ring_manager.h"
#include "brpc/ubshm/shm/shm_ipc.h"
#include "brpc/ubshm/shm/shm_mgr.h"
#include "brpc/ubshm/ubr_msg_v2.h"

namespace brpc {
namespace ubring {
uint32_t g_sleep_time[UBR_TASK_STEP_NUM] = {0};
DEFINE_int32(ub_disconnect_timeout_s, 5,
             "UBRing disconnection timeout in seconds.");
DEFINE_int32(ub_connect_timeout_s, 1,
             "UBRing connection timeout in seconds.");
DEFINE_int32(ub_hb_timer_interval_s, 5,
             "UBRing heartbeat timer interval in seconds.");
DEFINE_int32(ub_hb_retry_cnt, 10,
             "UBRing heartbeat retry count.");
DEFINE_int32(ub_event_queue_timer_interval_us, 100,
             "UBRing disconnection check interval in microseconds.");

namespace {
// The upper bit hands cleanup to the last active I/O.
constexpr int IO_CLEANUP_PENDING = 1 << 30;
}  // namespace

void UBRing::ScopedIo::Release(UbrTrx* trx) {
    if (ATOMIC_SUB(trx->active_io, 1) == IO_CLEANUP_PENDING + 1) {
        const int saved_errno = errno;
        UBRingManager::ScheduleCleanup(trx, 0);
        errno = saved_errno;
    }
}

UBRing::ScopedIo::ScopedIo(UbrTrx* trx) {
    if (trx == nullptr || ATOMIC_LOAD(trx->close_state) != UBR_CLOSE_FIRST) {
        return;
    }
    int count = ATOMIC_LOAD(trx->active_io);
    while (count < IO_CLEANUP_PENDING) {
        if (trx->active_io.compare_exchange_weak(count, count + 1)) {
            if (ATOMIC_LOAD(trx->close_state) == UBR_CLOSE_FIRST) {
                _trx = trx;
            } else {
                Release(trx);
            }
            return;
        }
    }
}

UBRing::ScopedIo::~ScopedIo() {
    if (_trx != nullptr) {
        Release(_trx);
    }
}

UBRing::UBRing(SocketId owner_sid, uint64_t owner_fd_version)
    : _owner_sid(owner_sid), _owner_fd_version(owner_fd_version) {}
UBRing::~UBRing()
{}

RETURN_CODE UBRing::RegisterShmName(SHM* target, const char* name) {
    std::lock_guard<pthread_mutex_t> lock(UBRingManager::g_ubr_trx_mgr_mtx);
    if (ATOMIC_LOAD(_trx->device_fault)) {
        return UBRING_ERR;
    }
    memcpy(target->name, name, sizeof(target->name));
    return UBRING_OK;
}

void UBRing::RecordShm(SHM* target, const SHM& source) {
    std::lock_guard<pthread_mutex_t> lock(UBRingManager::g_ubr_trx_mgr_mtx);
    *target = source;
}

RETURN_CODE UBRing::UbrTrxMapShm(SHM *local_shm, SHM *remote_shm)
{
    RETURN_CODE rc = UbrTrxMapLocalShm(local_shm);
    if (UNLIKELY(rc != UBRING_OK)) {
        LOG(ERROR) << "Trx map local shared memory failed.";
        return rc;
    }
    rc = UbrTrxMapRemoteShm(remote_shm);
    if (UNLIKELY(rc != UBRING_OK)) {
        LOG(ERROR) << "Trx map remote shared memory failed.";
        return rc;
    }
    return UBRING_OK;
}

bool UBRing::CommitHandshake() {
    std::lock_guard<pthread_mutex_t> lock(UBRingManager::g_ubr_trx_mgr_mtx);
    if (ATOMIC_LOAD(_trx->close_state) != UBR_CLOSE_FIRST ||
        ATOMIC_LOAD(_trx->device_fault)) {
        return false;
    }
    _trx->owner_sid = _owner_sid;
    _trx->owner_fd_version = _owner_fd_version;
    return true;
}

RETURN_CODE UBRing::UbrTrxAbort() {
    if (_trx == nullptr) {
        return UBRING_OK;
    }
    if (ATOMIC_LOAD(_trx->close_state) != UBR_CLOSE_FIRST) {
        return ReleaseTrx();
    }
    if (_trx->ubr_tx.local_tx_event_q.addr != nullptr) {
        const RETURN_CODE close_rc = UbrTrxCloseCheck(_trx);
        if (close_rc != UBRING_OK) {
            return close_rc;
        }
    }
    int expected = UBR_CLOSE_FIRST;
    if (!ATOMIC_COMPARE_EXCHANGE_STRONG(
            _trx->close_state, expected, UBR_CLOSE_SECOND)) {
        return ReleaseTrx();
    }
    // Drain timer callbacks before unmapping the queues they access.
    DeleteTimerSafe(_trx->close_timer);
    DeleteTimerSafe(_trx->heartbeat_timer);
    DeleteTimerSafe(_trx->cleanup_timer);
    UbrTrx* trx = _trx;
    _trx = nullptr;
    if (GetShmType() == SHM_TYPE_UBS) {
        // Keep the transaction slot alive while the SDK releases its mappings.
        UBRingManager::ScheduleCleanup(trx, 0);
    } else {
        UbrAsynClearCallback(trx);
    }
    return UBRING_OK;
}

RETURN_CODE UBRing::UbrTrxClose() {
    if (_trx == nullptr) {
        return UBRING_OK;
    }
    // Cleanup claims the transaction under this lock before it can unmap it.
    std::unique_lock<pthread_mutex_t> lock(UBRingManager::g_ubr_trx_mgr_mtx);
    UbrTrx* trx = _trx;
    if (ATOMIC_LOAD(trx->close_state) != UBR_CLOSE_FIRST) {
        lock.unlock();
        return ReleaseTrx();
    }
    if (ATOMIC_LOAD(trx->initializing) || trx->remote_shm.addr == nullptr) {
        lock.unlock();
        return UbrTrxAbort();
    }
    const RETURN_CODE close_check_rc = UbrTrxCloseCheck(trx);
    if (close_check_rc != UBRING_OK) {
        return close_check_rc == UBRING_REENTRY ? UBRING_OK : close_check_rc;
    }

    auto* remote_tx = reinterpret_cast<UbrEventQMsg*>(
        trx->ubr_rx.remote_tx_event_q.addr);
    if (remote_tx != nullptr) {
        remote_tx->StoreFlag(UBR_STATE_CLOSING);
    }
    auto* local_tx = reinterpret_cast<UbrEventQMsg*>(
        trx->ubr_tx.local_tx_event_q.addr);
    if (local_tx->LoadFlag() == UBR_STATE_CONNECTED) {
        local_tx->StoreFlag(UBR_STATE_CLOSED);
        trx->ubr_tx.trx_state.store(UBR_STATE_CLOSED, butil::memory_order_relaxed);
    }
    auto* remote_rx = reinterpret_cast<UbrEventQMsg*>(
        trx->ubr_tx.remote_rx_event_q.addr);
    if (remote_rx != nullptr) {
        remote_rx->StoreFlag(UBR_STATE_CLOSED);
    }

    const uint32_t disconnect_timeout_s = FLAGS_ub_disconnect_timeout_s;
    const uint64_t start_time = GetCurNanoSeconds();
    auto* local_rx = reinterpret_cast<UbrEventQMsg*>(
        trx->ubr_rx.local_rx_event_q.addr);
    bool timed_out = false;
    while (ATOMIC_LOAD(trx->close_state) == UBR_CLOSE_FIRST &&
           local_rx != nullptr && local_rx->LoadFlag() != UBR_STATE_CLOSED) {
        if (HasTimedOut(start_time, disconnect_timeout_s) != UBRING_OK) {
            timed_out = true;
            break;
        }
        lock.unlock();
        UbrSetSleepTask(UBR_TASK_CLOSE);
        bthread_usleep(1000);
        lock.lock();
    }
    lock.unlock();
    LOG_IF(WARNING, timed_out) << "Local shm " << trx->local_shm.name
        << " wait for the peer to close timed out, schedule cleanup.";
    const RETURN_CODE rc = ClearTrxResource(trx, UBR_SEND_CLOSE);
    ReleaseTrx();
    if (timed_out) {
        return UBRING_ERR_TIMEOUT;
    }
    return rc == UBRING_REENTRY ? UBRING_OK : rc;
}

RETURN_CODE UBRing::ReleaseTrx() {
    UbrTrx* trx = _trx;
    _trx = nullptr;
    return UBRingManager::ReleaseUbrTrxFromMgr(trx);
}

RETURN_CODE UBRing::UbrAddCloseTimer() {
    if (UNLIKELY(_trx == nullptr)) {
        LOG(ERROR) << "Trx add close timer failed, trx is null.";
        return UBRING_ERR;
    }

    const uint32_t event_q_timer_interval_ns =
        FLAGS_ub_event_queue_timer_interval_us * USEC_TO_NSEC;
    itimerspec time_spec = {
            .it_interval = {.tv_sec = 0, .tv_nsec = event_q_timer_interval_ns},
            .it_value = {.tv_sec = 0, .tv_nsec = 1}
    };
    if (!TimerStart(&time_spec, UbrTrxCloseCallback, _trx, &_trx->close_timer,
                    OnTimerError)) {
        LOG(ERROR) << "Start ubr close timer failed, trx local name=" << _trx->local_shm.name;
        return UBRING_ERR;
    }
    return UBRING_OK;
}

RETURN_CODE UBRing::UbrAddTimer() {
    if (UNLIKELY(UbrAddCloseTimer() != UBRING_OK)) {
        LOG(ERROR) << "Ubr " << _trx->local_shm.name << " add closed timer failed.";
        return UBRING_ERR;
    }

    if (UNLIKELY(UbrAddHBTimer() != UBRING_OK)) {
        DeleteTimerSafe(_trx->close_timer);
        _trx->close_timer = {};
        LOG(ERROR) << "Ubr " << _trx->local_shm.name << " add heartbeat timer failed.";
        return UBRING_ERR;
    }
    return UBRING_OK;
}

void* UBRing::UbrTrxCloseCallback(void* args) {
    auto* trx = (UbrTrx*) args;
    if (UNLIKELY(UBRing::UbrTrxCallbackCheck(trx) != UBRING_OK)) {
        return nullptr;
    }

    auto* local_rx_event_q = (UbrEventQMsg *)trx->ubr_rx.local_rx_event_q.addr;
    auto* local_tx_event_q = (UbrEventQMsg *)trx->ubr_tx.local_tx_event_q.addr;
    if (local_rx_event_q->LoadFlag() != UBR_STATE_CLOSED ||
        local_tx_event_q->LoadFlag() == UBR_STATE_CLOSED) {
        return nullptr;
    }
    UbrEventQMsg* remote_rx_event_q =
        (UbrEventQMsg*)trx->ubr_tx.remote_rx_event_q.addr;
    if (remote_rx_event_q != nullptr) {
        remote_rx_event_q->StoreFlag(UBR_STATE_CLOSED);
    }
    ClearTrxResource(trx, UBR_CALL_BACK_CLOSE);
    return nullptr;
}

RETURN_CODE UBRing::UbrAddHBTimer() {
    if (UNLIKELY(_trx == nullptr)) {
        LOG(ERROR) << "Trx add heartbeat timer failed, trx is null.";
        return UBRING_ERR;
    }

    itimerspec time_spec = {
            .it_interval = {.tv_sec = FLAGS_ub_hb_timer_interval_s, .tv_nsec = 0},
            .it_value = {.tv_sec = 0, .tv_nsec = 1}
    };
    if (!TimerStart(&time_spec, UbrTrxHBCallback, _trx, &_trx->heartbeat_timer,
                    OnTimerError)) {
        LOG(ERROR) << "Start ubr heartbeat timer failed.";
        return UBRING_ERR;
    }
    return UBRING_OK;
}

void UBRing::OnTimerError(void* arg) {
    UbrPassiveClearTrx(static_cast<UbrTrx*>(arg));
}

RETURN_CODE UBRing::UbrPassiveClearTrx(UbrTrx* trx) {
    const RETURN_CODE rc = ClearTrxResource(trx, UBR_PASSIVE_CLOSE);
    return rc == UBRING_REENTRY ? UBRING_OK : rc;
}

void* UBRing::UbrTrxHBCallback(void* args) {
    auto* trx = (UbrTrx*) args;
    if (UNLIKELY(UbrTrxCallbackCheck(trx) != UBRING_OK)) {
        return nullptr;
    }

    auto* local_data_status = (UbrDataStatusQMsg *)trx->ubr_tx.local_data_status_q.addr;
    auto* remote_data_status = (UbrDataStatusQMsg *)trx->ubr_rx.remote_data_status_q.addr;
    if (UNLIKELY(local_data_status == nullptr || remote_data_status == nullptr)) {
        LOG(ERROR) << "Heartbeat error, datastatus is NULL.";
        return nullptr;
    }

    if (trx->ubr_tx.trx_state.load(butil::memory_order_relaxed) !=
            UBR_STATE_CONNECTED ||
        trx->ubr_rx.trx_state.load(butil::memory_order_relaxed) !=
            UBR_STATE_CONNECTED) {
        LOG_EVERY_SECOND(INFO) << "Heartbeat cannot be started, wait connected state.";
        return nullptr;
    }

    remote_data_status->heart_beat = 1;
    if (local_data_status->heart_beat == 1) {
        local_data_status->heart_beat = 0;
        trx->ubr_tx.hb_retry_cnt = 0;
        return nullptr;
    }

    ++trx->ubr_tx.hb_retry_cnt;
    if (trx->ubr_tx.hb_retry_cnt <= FLAGS_ub_hb_retry_cnt) {
        return nullptr;
    }

    int fd = (int)trx->local_shm.fd;
    LOG(INFO) << "Hlc heartbeat, start to clear trx resource. hb_timer_fd=" << fd << ", shm_name=" << trx->local_shm.name;
    UbrPassiveClearTrx(trx);
    LOG(INFO) << "Hlc heartbeat clear trx resource finish.";
    return nullptr;
}

RETURN_CODE UBRing::UbrAddAsynClearTimer(UbrTrx *trx) {
    if (UNLIKELY(trx == nullptr)) {
        LOG(ERROR) << "Trx add close timer failed, trx is null.";
        return UBRING_ERR;
    }

    if (trx->cleanup_timer) {
        return UBRING_OK;
    }

    const int delay_s = FLAGS_ub_flying_io_timeout_s;
    const itimerspec time_spec = {
        {0, 0}, {delay_s, delay_s == 0 ? MSEC_TO_NSEC : 0}
    };
    auto enqueue_cleanup = [](void* args) -> void* {
        UBRingManager::ScheduleCleanup(static_cast<UbrTrx*>(args), 0);
        return nullptr;
    };
    if (TimerStart(&time_spec, enqueue_cleanup, trx, &trx->cleanup_timer)) {
        return UBRING_OK;
    }

    UBRingManager::ScheduleCleanup(
        trx, delay_s == 0 ? 1000 : static_cast<int64_t>(delay_s) * 1000000);
    return UBRING_OK;
}

void *UBRing::UbrAsynClearCallback(void *args)
{
    auto* trx = (UbrTrx*) args;
    if (UNLIKELY(trx == nullptr)) {
        LOG(ERROR) << "Trx close, trx is null.";
        return nullptr;
    }

    // The last in-flight operation requeues cleanup using the same reference.
    const int count = trx->active_io.fetch_or(IO_CLEANUP_PENDING);
    if ((count & ~IO_CLEANUP_PENDING) == 0) {
        FinishTrxCleanup(trx);
    }
    return nullptr;
}

void UBRing::FinishTrxCleanup(UbrTrx* trx) {
    if (UbrTrxFreeShm(trx) != UBRING_OK) {
        LOG_EVERY_SECOND(ERROR) << "Trx close, retry cleanup for "
                               << trx->local_shm.name;
        trx->cleanup_timer = {};
        UbrAddAsynClearTimer(trx);
        return;
    }

    if (UNLIKELY(UBRingManager::ReleaseUbrTrxFromMgr(trx) != UBRING_OK)) {
        LOG(ERROR) << "Trx close, release shm " << trx->local_shm.name << " trx failed.";
    }
}

static uint32_t AvailableSlots(uint32_t capacity, uint32_t write_pos,
                               uint32_t tail) {
    return write_pos > tail ? capacity - (write_pos - tail) : tail - write_pos;
}

int UBRing::UbrTrxSend(const void *buf, uint32_t buf_len)
{
    if (_trx == nullptr || _trx->data_format != UBR_DATA_FORMAT_LEGACY_64) {
        errno = EPROTONOSUPPORT;
        return UBRING_ERR;
    }
    ScopedIo io(_trx);
    if (!io) {
        errno = ENOTCONN;
        return UBRING_ERR;
    }
    if (UNLIKELY(CheckTrxSendPreCheck(_trx) != UBRING_OK)) {
        return UBRING_ERR;
    }
    // 1.2 Calculate space
    auto *data_status_msg = (UbrDataStatusQMsg *)_trx->ubr_tx.local_data_status_q.addr;
    auto *data_msg = (UbrMsgFormat *)_trx->ubr_tx.remote_data_q.addr;
    uint32_t cap = _trx->ubr_tx.capacity;
    uint32_t write_pos = _trx->ubr_tx.write_pos.load(butil::memory_order_relaxed);
    const uint32_t tail = data_status_msg->LoadTail();
    const uint32_t remain_chunk_num = AvailableSlots(cap, write_pos, tail);
    uint32_t need_msg_chunk_num = CalcUbrMsgChunkCnt(buf_len);
    if (need_msg_chunk_num >= cap) {
        LOG(ERROR) << "Ubr send failed, payload length=" << buf_len
                   << " needs " << need_msg_chunk_num << " chunks, capacity=" << cap << ".";
        errno = EMSGSIZE;
        return UBRING_ERR;
    }
    if (remain_chunk_num < need_msg_chunk_num) {
        return UBRING_RETRY;
    }
    UbrMsgFormat *msg = &(_trx->ubr_tx.local_msg_space);
    uint32_t total_send_len = 0;
    uint32_t remain_buf_len = buf_len;
    uint8_t is_last_pkt = 0;
    _trx->ubr_tx.out_io_id++;
    ((UbrEventQMsg *)_trx->ubr_tx.remote_rx_event_q.addr)->io_id = _trx->ubr_tx.out_io_id;
    while (remain_buf_len > 0) {
        is_last_pkt = (uint8_t)(remain_buf_len <= UBR_MSG_PAYLOAD_LEN);
        msg->header[UBR_MSG_FLAG_INDEX] = is_last_pkt ? UBR_MSG_CHUNK_EOF : UBR_MSG_CHUNK_EXIST;
        msg->header[UBR_MSG_LEN_INDEX] = is_last_pkt ? (uint8_t)remain_buf_len : UBR_MSG_PAYLOAD_LEN;
        msg->header[UBR_MSG_CUR_INDEX] = 0;
        memcpy(msg->payload.inner, (const uint8_t *)buf + total_send_len, msg->header[UBR_MSG_LEN_INDEX]);
        Copy64Byte((int8_t *)&data_msg[write_pos], (int8_t *)msg);
        write_pos = (write_pos + 1) % cap;
        total_send_len += msg->header[UBR_MSG_LEN_INDEX];
        remain_buf_len -= msg->header[UBR_MSG_LEN_INDEX];
    }
    _trx->ubr_tx.write_pos.store(write_pos, butil::memory_order_release);
    return (int)total_send_len;
}

int UBRing::UbrTrxRecv(void *buf, uint32_t buf_len)
{
    if (_trx == nullptr || _trx->data_format != UBR_DATA_FORMAT_LEGACY_64) {
        errno = EPROTONOSUPPORT;
        return UBRING_ERR;
    }
    ScopedIo io(_trx);
    if (!io) {
        return 0;
    }
    RETURN_CODE rc = UBRING_OK;
    if (UNLIKELY((rc = CheckTrxRecvParam(_trx, buf, buf_len)) != UBRING_OK)) {
        return (rc == UBR_NOT_CONNECTED) ? 0 : rc;
    }
    UbrMsgFormat *data_msg = (UbrMsgFormat *)_trx->ubr_rx.local_data_q.addr;
    uint32_t read_pos_end = _trx->ubr_rx.read_pos;
    uint8_t flag = data_msg[read_pos_end].header[UBR_MSG_FLAG_INDEX];
    if (flag == UBR_MSG_CHUNK_NONE) {
        return UBRING_RETRY;
    }
    return RecvLegacy(static_cast<uint8_t*>(buf), buf_len);
}

int UBRing::UbrTrxRecvBlockMode(uint8_t *dest, uint32_t buf_len)
{
    if (_trx == nullptr || _trx->data_format != UBR_DATA_FORMAT_LEGACY_64) {
        errno = EPROTONOSUPPORT;
        return UBRING_ERR;
    }
    ScopedIo io(_trx);
    if (!io) {
        return 0;
    }
    RETURN_CODE rc = UBRING_OK;
    if (UNLIKELY((rc = CheckTrxRecvParam(_trx, dest, buf_len)) != UBRING_OK)) {
        return (rc == UBR_NOT_CONNECTED) ? 0 : rc;
    }

    return RecvLegacy(dest, buf_len);
}

int UBRing::RecvLegacy(uint8_t* dest, uint32_t buf_len) {
    int32_t total_copied = 0;
    int32_t remaining_len = (int32_t)buf_len;
    bool not_eof_encountered = true;

    UbrRx *ubr_rx = &_trx->ubr_rx;
    UbrMsgFormat *data_msg = (UbrMsgFormat *)ubr_rx->local_data_q.addr;
    bool need_update_epoll_eof_pos = ubr_rx->read_pos == ubr_rx->ep_eof_pos;

    while (not_eof_encountered && remaining_len > 0) {
        if (UNLIKELY(CheckTrxRecvPreCheck(_trx) != UBRING_OK)) {
            return UBRING_ERR;
        }
        UbrMsgFormat *current_chunk = &data_msg[ubr_rx->read_pos];
        uint8_t flag = current_chunk->header[UBR_MSG_FLAG_INDEX];
        if (flag == UBR_MSG_CHUNK_NONE) {
            if (total_copied > 0) {
                break;
            }
            errno = EAGAIN;
            return -1;
        }
        if (flag == UBR_MSG_CHUNK_EOF) {
            not_eof_encountered = false;
        }
        uint8_t chunk_msg_len = current_chunk->header[UBR_MSG_LEN_INDEX];
        uint8_t cur_index = current_chunk->header[UBR_MSG_CUR_INDEX];
        if (UNLIKELY(!IsRecvChunkHeaderValid(chunk_msg_len, cur_index))) {
            LOG(ERROR) << "Trx recv failed, invalid chunk header msg_len="
                       << (uint32_t)chunk_msg_len << " cur_index=" << (uint32_t)cur_index;
            errno = EBADMSG;
            return UBRING_ERR;
        }
        uint8_t available_data = chunk_msg_len - cur_index;

        int32_t copy_len = (remaining_len < available_data) ? remaining_len : available_data;
        memcpy(dest + total_copied, data_msg[ubr_rx->read_pos].payload.inner + cur_index, (size_t)copy_len);
        total_copied += copy_len;
        remaining_len -= copy_len;
        current_chunk->header[UBR_MSG_CUR_INDEX] += (uint8_t)copy_len;
        if (LIKELY(current_chunk->header[UBR_MSG_CUR_INDEX] == chunk_msg_len)) {
            current_chunk->header[UBR_MSG_FLAG_INDEX] = UBR_MSG_CHUNK_NONE;
            UpdateDataQTail(_trx);
            ubr_rx->read_pos = (ubr_rx->read_pos + 1) % ubr_rx->capacity;
        }
    }
    if (need_update_epoll_eof_pos) {
        ubr_rx->ep_eof_pos = ubr_rx->read_pos;
    }
    return (int)total_copied;
}

ssize_t UBRing::UbrIpcV2Writev(const struct iovec* iov, int iovcnt)
{
    size_t total = 0;
    if (!ValidateIpcV2Iov(iov, iovcnt, total)) {
        errno = EINVAL;
        return -1;
    }
    if (total > static_cast<size_t>(std::numeric_limits<ssize_t>::max())) {
        errno = EMSGSIZE;
        return -1;
    }
    if (_trx->ubr_tx.remote_data_q.addr == nullptr ||
        _trx->ubr_tx.local_data_status_q.addr == nullptr ||
        _trx->ubr_tx.remote_rx_event_q.addr == nullptr) {
        errno = EPROTO;
        return -1;
    }

    UbrDataStatusQMsg* status = reinterpret_cast<UbrDataStatusQMsg*>(
        _trx->ubr_tx.local_data_status_q.addr);
    uint32_t write_pos = _trx->ubr_tx.write_pos.load(butil::memory_order_relaxed);
    IpcV2TxView tx(
        reinterpret_cast<IpcV2Slot*>(_trx->ubr_tx.remote_data_q.addr),
        &status->tail, _trx->ubr_tx.capacity, &write_pos);
    size_t written = 0;
    const IpcV2RingResult result = tx.TryWritev(iov, iovcnt, written);
    if (result == IPC_V2_RING_RETRY) {
        return UBRING_RETRY;
    }
    if (result == IPC_V2_RING_TOO_LARGE) {
        errno = EMSGSIZE;
        return -1;
    }
    if (result != IPC_V2_RING_OK) {
        errno = EBADMSG;
        return -1;
    }
    if (written != 0) {
        _trx->ubr_tx.write_pos.store(write_pos, butil::memory_order_release);
        ++_trx->ubr_tx.out_io_id;
        reinterpret_cast<UbrEventQMsg*>(
            _trx->ubr_tx.remote_rx_event_q.addr)->io_id =
                _trx->ubr_tx.out_io_id;
    }
    return static_cast<ssize_t>(written);
}

ssize_t UBRing::UbrIpcV2Readv(const struct iovec* iov, int iovcnt)
{
    size_t total = 0;
    if (!ValidateIpcV2Iov(iov, iovcnt, total)) {
        errno = EINVAL;
        return -1;
    }
    if (_trx->ubr_rx.local_data_q.addr == nullptr ||
        _trx->ubr_rx.remote_data_status_q.addr == nullptr) {
        errno = EPROTO;
        return -1;
    }

    UbrDataStatusQMsg* status = reinterpret_cast<UbrDataStatusQMsg*>(
        _trx->ubr_rx.remote_data_status_q.addr);
    IpcV2RxView rx(
        reinterpret_cast<IpcV2Slot*>(_trx->ubr_rx.local_data_q.addr),
        &status->tail, _trx->ubr_rx.capacity, &_trx->ubr_rx.read_pos,
        &_trx->ubr_rx.ipc_v2_read_offset);
    const bool update_ep_eof_pos =
        _trx->ubr_rx.read_pos == _trx->ubr_rx.ep_eof_pos;
    size_t read = 0;
    bool batch_end = false;
    const IpcV2RingResult result =
        rx.TryReadv(iov, iovcnt, read, batch_end);
    if (result == IPC_V2_RING_RETRY) {
        errno = EAGAIN;
        return -1;
    }
    if (result != IPC_V2_RING_OK) {
        errno = EBADMSG;
        return -1;
    }
    if (update_ep_eof_pos) {
        _trx->ubr_rx.ep_eof_pos = _trx->ubr_rx.read_pos;
    }
    return static_cast<ssize_t>(read);
}

ssize_t UBRing::UbrTrxWritev(const struct iovec *iov, int iovcnt)
{
    ScopedIo io(_trx);
    if (!io) {
        errno = ENOTCONN;
        return UBRING_ERR;
    }
    if (UNLIKELY(CheckTrxSendPreCheck(_trx) != UBRING_OK)) {
        return UBRING_ERR;
    }
    if (_trx->data_format == UBR_DATA_FORMAT_IPC_V2) {
        return UbrIpcV2Writev(iov, iovcnt);
    }
    if (_trx->data_format != UBR_DATA_FORMAT_LEGACY_64) {
        errno = EPROTONOSUPPORT;
        return UBRING_ERR;
    }

    size_t buf_len = 0;
    for (int i = 0; i < iovcnt; i++) {
        buf_len += iov[i].iov_len;
    }
    RETURN_CODE rc = WritevHasEnoughSpace(buf_len);
    if (rc != UBRING_OK) {
        return rc;
    }

    UbrMsgFormat *data_msg = (UbrMsgFormat *)_trx->ubr_tx.remote_data_q.addr;
    UbrMsgFormat *msg = &(_trx->ubr_tx.local_msg_space);
    int cur_iov = 0;
    size_t cur_iov_pos = 0;
    ssize_t total_send_len = 0;
    size_t pkt_remain_n = 0;
    size_t iov_remain = 0;
    size_t fulled = 0;
    uint8_t is_last_pkt = 0;
    uint8_t cur_pkt_len = 0;
    uint32_t write_pos = _trx->ubr_tx.write_pos.load(butil::memory_order_relaxed);
    _trx->ubr_tx.out_io_id++;
    ((UbrEventQMsg *)_trx->ubr_tx.remote_rx_event_q.addr)->io_id = _trx->ubr_tx.out_io_id;
    while (buf_len > 0) {
        is_last_pkt = (uint8_t)(buf_len <= UBR_MSG_PAYLOAD_LEN);
        cur_pkt_len = is_last_pkt ? (uint8_t)buf_len : UBR_MSG_PAYLOAD_LEN;
        msg->header[UBR_MSG_FLAG_INDEX] = is_last_pkt ? UBR_MSG_CHUNK_EOF : UBR_MSG_CHUNK_EXIST;
        msg->header[UBR_MSG_LEN_INDEX] = cur_pkt_len;
        msg->header[UBR_MSG_CUR_INDEX] = 0;
        pkt_remain_n = cur_pkt_len;
        while (cur_iov < iovcnt && pkt_remain_n > 0) {
            iov_remain = (iov[cur_iov].iov_len - cur_iov_pos);
            fulled = iov_remain > pkt_remain_n ? pkt_remain_n : iov_remain;
            memcpy((msg->payload.inner + (cur_pkt_len - (uint8_t)pkt_remain_n)),
                (uint8_t *)(iov[cur_iov].iov_base) + cur_iov_pos,
                fulled);
            pkt_remain_n -= fulled;
            cur_iov_pos += fulled;
            if (cur_iov_pos == iov[cur_iov].iov_len) {
                cur_iov++;
                cur_iov_pos = 0;
            }
        }

        Copy64Byte((int8_t *)&data_msg[write_pos], (int8_t *)msg);
        write_pos = (write_pos + 1) % _trx->ubr_tx.capacity;
        total_send_len += (ssize_t)cur_pkt_len;
        buf_len -= (int)cur_pkt_len;
    }
    _trx->ubr_tx.write_pos.store(write_pos, butil::memory_order_release);
    return total_send_len;
}

ssize_t UBRing::UbrTrxReadv(const struct iovec *iov, int iovcnt)
{
    ScopedIo io(_trx);
    if (!io) {
        return _trx == nullptr ? UBRING_ERR : 0;
    }
    RETURN_CODE rc = UBRING_OK;
    if (UNLIKELY((rc = CheckTrxRecvParam(_trx, iov, (uint32_t)iovcnt)) != UBRING_OK)) {
        return (rc == UBR_NOT_CONNECTED) ? 0 : rc;
    }
    if (_trx->data_format == UBR_DATA_FORMAT_IPC_V2) {
        return UbrIpcV2Readv(iov, iovcnt);
    }
    if (_trx->data_format != UBR_DATA_FORMAT_LEGACY_64) {
        errno = EPROTONOSUPPORT;
        return UBRING_ERR;
    }
    UbrMsgFormat *data_msg = (UbrMsgFormat *)_trx->ubr_rx.local_data_q.addr;
    uint32_t read_pos_end = _trx->ubr_rx.read_pos;
    uint8_t flag = data_msg[read_pos_end].header[UBR_MSG_FLAG_INDEX];
    if (flag == UBR_MSG_CHUNK_NONE) {
        errno = EAGAIN;
        return -1;
    }
    ssize_t nr = ReadvLegacy(iov, iovcnt);
    if (UNLIKELY(nr == -1)) {
        LOG(ERROR) << "Non-blocking readv msg in failed, connection has been closed.";
        errno = EPIPE;
        return -1;
    }
    return nr;
}

ssize_t UBRing::UbrTrxReadvBlockMode(const struct iovec *iov, int iovcnt)
{
    if (_trx == nullptr || _trx->data_format != UBR_DATA_FORMAT_LEGACY_64) {
        errno = EPROTONOSUPPORT;
        return UBRING_ERR;
    }
    ScopedIo io(_trx);
    if (!io) {
        return 0;
    }
    RETURN_CODE rc = UBRING_OK;
    if (UNLIKELY((rc = CheckTrxRecvParam(_trx, iov, (uint32_t)iovcnt)) != UBRING_OK)) {
        return (rc == UBR_NOT_CONNECTED) ? 0 : rc;
    }

    return ReadvLegacy(iov, iovcnt);
}

ssize_t UBRing::ReadvLegacy(const iovec* iov, int iovcnt) {
    size_t remain_buf_len = 0;
    for (int i = 0; i < iovcnt; i++) {
        remain_buf_len += iov[i].iov_len;
    }

    bool need_update_epoll_eof_pos = _trx->ubr_rx.read_pos == _trx->ubr_rx.ep_eof_pos;
    ssize_t total_recv_len = StartReadv(_trx, iov, iovcnt, remain_buf_len);

    if (need_update_epoll_eof_pos) {
        _trx->ubr_rx.ep_eof_pos = _trx->ubr_rx.read_pos;
    }
    return total_recv_len;
}

RETURN_CODE UBRing::IsUbrTrxReadable(uint32_t ep_event)
{
    ScopedIo io(_trx);
    if (!io) {
        return UBRING_ERR;
    }
    if (UNLIKELY(_trx->local_shm.addr == nullptr)) {
        LOG(ERROR) << "The trx local_shm to be checked is NULL.";
        return UBRING_ERR;
    }
    if (UNLIKELY(_trx->ubr_tx.trx_state.load(butil::memory_order_relaxed) !=
                 UBR_STATE_CONNECTED)) {
        return UBRING_ERR;
    }
    if (_trx->data_format == UBR_DATA_FORMAT_IPC_V2) {
        return IsIpcV2Readable(ep_event);
    }
    if (_trx->data_format != UBR_DATA_FORMAT_LEGACY_64) {
        return UBRING_ERR;
    }

    uint64_t io_id = ((UbrEventQMsg *)_trx->ubr_rx.local_rx_event_q.addr)->io_id;
    if ((ep_event & EPOLLET) && io_id == _trx->ubr_rx.in_io_id) {
        return MPA_MUXER_NOT_READY;
    }

    uint32_t read_pos_end = _trx->ubr_rx.read_pos;
    if (ep_event & EPOLLET) {
        read_pos_end = _trx->ubr_rx.ep_eof_pos;
    }

    UbrMsgFormat *data_msg = (UbrMsgFormat *)_trx->ubr_rx.local_data_q.addr;
    uint8_t flag = data_msg[read_pos_end].header[UBR_MSG_FLAG_INDEX];
    if (flag == UBR_MSG_CHUNK_NONE) {
        return MPA_MUXER_NOT_READY;
    }
    if (ep_event & EPOLLET) {
        _trx->ubr_rx.in_io_id = io_id;
    }
    return UBRING_OK;
}

static RETURN_CODE CheckWritableEdge(UbrTx& tx, uint32_t available,
                                     uint32_t ep_event) {
    const uint32_t previous =
        tx.ep_last_cap.exchange(available, butil::memory_order_relaxed);
    return available == 0 || ((ep_event & EPOLLET) && previous >= available)
        ? MPA_MUXER_NOT_READY : UBRING_OK;
}

RETURN_CODE UBRing::IsUbrTrxWriteable(uint32_t ep_event)
{
    ScopedIo io(_trx);
    if (!io) {
        return UBRING_ERR;
    }
    if (UNLIKELY(_trx->local_shm.addr == nullptr)) {
        LOG(ERROR) << "The trx local_shm to be checked is NULL.";
        return UBRING_ERR;
    }
    if (UNLIKELY((UbrEventQMsg *)_trx->ubr_tx.local_tx_event_q.addr == nullptr)) {
        LOG(ERROR) << "The trx local_tx_event_q addr is NULL.";
        return UBRING_ERR;
    }
    if (UNLIKELY((UbrEventQMsg *)_trx->ubr_tx.local_data_status_q.addr == nullptr)) {
        LOG(ERROR) << "The trx local_data_status_q addr is NULL.";
        return UBRING_ERR;
    }

    if (UNLIKELY(_trx->ubr_tx.trx_state.load(butil::memory_order_relaxed) !=
                 UBR_STATE_CONNECTED)) {
        LOG(ERROR) << "The trx is not connected state.";
        return UBRING_ERR;
    }
    if (_trx->data_format == UBR_DATA_FORMAT_IPC_V2) {
        return IsIpcV2Writeable(ep_event);
    }
    if (_trx->data_format != UBR_DATA_FORMAT_LEGACY_64) {
        return UBRING_ERR;
    }

    UbrDataStatusQMsg *data_status_msg = (UbrDataStatusQMsg *)_trx->ubr_tx.local_data_status_q.addr;
    UbrTx& tx = _trx->ubr_tx;
    const uint32_t write_pos = tx.write_pos.load(butil::memory_order_acquire);
    const uint32_t tail = data_status_msg->LoadTail();
    return CheckWritableEdge(tx, AvailableSlots(tx.capacity, write_pos, tail),
                             ep_event);
}

RETURN_CODE UBRing::IsIpcV2Readable(uint32_t ep_event)
{
    if (_trx->ubr_rx.local_rx_event_q.addr == nullptr ||
        _trx->ubr_rx.local_data_q.addr == nullptr ||
        _trx->ubr_rx.capacity < 2 ||
        _trx->ubr_rx.read_pos >= _trx->ubr_rx.capacity ||
        _trx->ubr_rx.ep_eof_pos >= _trx->ubr_rx.capacity) {
        return UBRING_ERR;
    }
    const uint64_t io_id = reinterpret_cast<UbrEventQMsg*>(
        _trx->ubr_rx.local_rx_event_q.addr)->io_id;
    if ((ep_event & EPOLLET) && io_id == _trx->ubr_rx.in_io_id) {
        return MPA_MUXER_NOT_READY;
    }
    const uint32_t pos = (ep_event & EPOLLET)
        ? _trx->ubr_rx.ep_eof_pos : _trx->ubr_rx.read_pos;
    IpcV2Slot* slots = reinterpret_cast<IpcV2Slot*>(
        _trx->ubr_rx.local_data_q.addr);
    IpcV2Slot& slot = slots[pos];
    const uint32_t state =
        __atomic_load_n(&slot.header.state, __ATOMIC_ACQUIRE);
    if (state == IPC_V2_SLOT_EMPTY &&
        (pos != _trx->ubr_rx.read_pos ||
         _trx->ubr_rx.ipc_v2_read_offset == 0)) {
        return MPA_MUXER_NOT_READY;
    }
    // Leave metadata validation to UbrIpcV2Readv so PollIn can observe
    // EBADMSG and fail the connection instead of repeatedly polling it.
    if (ep_event & EPOLLET) {
        _trx->ubr_rx.in_io_id = io_id;
    }
    return UBRING_OK;
}

RETURN_CODE UBRing::IsIpcV2Writeable(uint32_t ep_event)
{
    UbrTx& tx = _trx->ubr_tx;
    const uint32_t write_pos = tx.write_pos.load(butil::memory_order_acquire);
    if (tx.remote_data_q.addr == nullptr ||
        tx.local_data_status_q.addr == nullptr ||
        tx.capacity < 2 || write_pos >= tx.capacity) {
        return UBRING_ERR;
    }
    const auto* slots = reinterpret_cast<const IpcV2Slot*>(tx.remote_data_q.addr);
    const uint32_t current_state = __atomic_load_n(
        &slots[write_pos].header.state, __ATOMIC_ACQUIRE);
    if (current_state != IPC_V2_SLOT_EMPTY &&
        current_state != IPC_V2_SLOT_READY) {
        return UBRING_ERR;
    }
    const auto* status =
        reinterpret_cast<const UbrDataStatusQMsg*>(tx.local_data_status_q.addr);
    const uint32_t tail = status->LoadTail();
    if (tail >= tx.capacity) {
        return UBRING_ERR;
    }
    const uint32_t available = AvailableSlots(tx.capacity, write_pos, tail);
    if (available != 0 && current_state != IPC_V2_SLOT_EMPTY) {
        return UBRING_ERR;
    }
    return CheckWritableEdge(tx, available, ep_event);
}

RETURN_CODE UBRing::UbrSetTimeout(UbrTaskStep task_type, int timeout)
{
    if (task_type >= UBR_TASK_STEP_NUM || timeout < 0) {
        LOG(ERROR) << "Set timeout failed, invalid task type.";
        return UBRING_ERR;
    }

    g_sleep_time[task_type] = (uint32_t)timeout;
    LOG(INFO) << "Set timeout success, task_type=" << task_type << ", timeout=" << timeout;
    return UBRING_OK;
}

RETURN_CODE UBRing::UbrTrxFreeShm(UbrTrx *trx)
{
    if (trx == nullptr) {
        LOG(ERROR) << "Trx is NULL.";
        return UBRING_ERR;
    }

    if (!trx->local_shm_released) {
        int state = ATOMIC_LOAD(trx->local_name_state);
        if (state != UBR_SHM_NAME_RELEASING &&
            ATOMIC_COMPARE_EXCHANGE_STRONG(trx->local_name_state, state,
                                          UBR_SHM_NAME_RELEASING)) {
            // Device event lookup still reads the transaction's name.
            SHM local_shm = trx->local_shm;
            const RETURN_CODE rc = local_shm.len == 0 ? UBRING_OK
                : state == UBR_SHM_NAME_RELEASED
                    ? ShmRemoteFree(&local_shm) : ShmLocalFree(&local_shm);
            trx->local_shm.addr = local_shm.addr;
            trx->local_shm_released = rc == UBRING_OK ||
                rc == SHM_ERR_NOT_FOUND;
            ATOMIC_STORE(trx->local_name_state, trx->local_shm_released
                ? UBR_SHM_NAME_RELEASED : state);
        }
    }
    if (!trx->remote_shm_released) {
        // The peer owns its name. Releasing a mapping never deletes it.
        const RETURN_CODE rc = trx->remote_shm.len == 0
            ? UBRING_OK : ShmRemoteFree(&trx->remote_shm);
        trx->remote_shm_released = rc == UBRING_OK || rc == SHM_ERR_NOT_FOUND;
    }
    return trx->local_shm_released && trx->remote_shm_released
        ? UBRING_OK : UBRING_ERR;
}

RETURN_CODE UBRing::UnlinkLocalShm(UbrTrx* trx) {
    int expected = UBR_SHM_NAME_OWNED;
    if (!ATOMIC_COMPARE_EXCHANGE_STRONG(trx->local_name_state, expected,
                                       UBR_SHM_NAME_RELEASING)) {
        return expected == UBR_SHM_NAME_RELEASED ? UBRING_OK : UBRING_RETRY;
    }
    SHM local_shm = trx->local_shm;
    const RETURN_CODE rc = ShmFree(&local_shm);
    const bool released = rc == UBRING_OK || rc == SHM_ERR_NOT_FOUND;
    ATOMIC_STORE(trx->local_name_state,
                 released ? UBR_SHM_NAME_RELEASED : UBR_SHM_NAME_OWNED);
    if (!released && rc != SHM_ERR_RESOURCE_ATTACHED) {
        LOG(WARNING) << "Unlink local shm " << local_shm.name << " failed, rc=" << rc;
        return rc;
    }
    return UBRING_OK;
}

RETURN_CODE UBRing::UbrUnlinkLocalShm() {
    return _trx != nullptr ? UnlinkLocalShm(_trx) : UBRING_ERR;
}

void UBRing::PreWriteAddr(uint8_t *addr, size_t len)
{
    if (addr == nullptr) {
        return;
    }

    size_t i = 0;
    while (i < len) {
        if (i + sizeof(uint64_t) <= len) {
            *(uint64_t *)(addr + i) = (uint64_t)0;
            i += sizeof(uint64_t);
        } else if (i + sizeof(uint32_t) < len) {
            *(uint32_t *)(addr + i) = (uint32_t)0;
            i += sizeof(uint32_t);
        } else if (i + sizeof(uint16_t) < len) {
            *(uint16_t *)(addr + i) = (uint16_t)0;
            i += sizeof(uint16_t);
        } else {
            *(addr + i) = (uint8_t)0;
            i += sizeof(uint8_t);
        }
    }
}

void UBRing::PrewriteUbrTx(UbrTx *tx)
{
    if (tx == nullptr) {
        return;
    }
    PreWriteAddr(tx->remote_data_q.addr, tx->capacity * sizeof(UbrMsgFormat));
}

void UBRing::PrewriteUbrRx(UbrRx *rx)
{
    if (rx == nullptr) {
        return;
    }
    PreWriteAddr(rx->local_data_q.addr, rx->capacity * sizeof(UbrMsgFormat));
}

RETURN_CODE UBRing::UbrTrxMapLocalShm(SHM *local_shm)
{
    if (UNLIKELY(_trx == nullptr)) {
        LOG(ERROR) << "Trx map Shared memory failed, trx is null.";
        return UBRING_ERR;
    }
    if (UNLIKELY(local_shm == nullptr || local_shm->addr == nullptr)) {
        LOG(ERROR) << "Trx map Shared memory failed, local_shm is null or addr is NULL.";
        return UBRING_ERR;
    }
    RecordShm(&_trx->local_shm, *local_shm);
    _trx->ubr_tx.local_tx_event_q.addr = local_shm->addr + TX_EVENTQ_ADDR_OFFSET;
    _trx->ubr_tx.local_tx_event_q.len = UBR_EVENTQ_LEN;
    _trx->ubr_rx.local_rx_event_q.addr = local_shm->addr + RX_EVENTQ_ADDR_OFFSET;
    _trx->ubr_rx.local_rx_event_q.len = UBR_EVENTQ_LEN;
    _trx->ubr_tx.local_data_status_q.addr = local_shm->addr + DATASTATUSQ_ADDR_OFFSET;
    _trx->ubr_tx.local_data_status_q.len = UBR_DATASTATUSQ_LEN;
    size_t addr_aligned_offset = Aligned64Offset(local_shm->addr + DATAQ_ADDR_OFFSET);
    _trx->ubr_rx.local_data_q.addr = local_shm->addr + DATAQ_ADDR_OFFSET + addr_aligned_offset;
    _trx->ubr_rx.local_data_q.len = local_shm->len - DATAQ_ADDR_OFFSET - addr_aligned_offset;
    return UBRING_OK;
}

RETURN_CODE UBRing::UbrTrxMapRemoteShm(SHM *remote_shm)
{
    if (UNLIKELY(_trx == nullptr)) {
        LOG(ERROR) << "Trx map Shared memory failed, trx is null.";
        return UBRING_ERR;
    }
    if (UNLIKELY(remote_shm == nullptr || remote_shm->addr == nullptr)) {
        LOG(ERROR) << "Trx map Shared memory failed, remote_shm is null or addr is NULL.";
        return UBRING_ERR;
    }
    RecordShm(&_trx->remote_shm, *remote_shm);
    _trx->ubr_rx.remote_tx_event_q.addr = remote_shm->addr + TX_EVENTQ_ADDR_OFFSET;
    _trx->ubr_rx.remote_tx_event_q.len = UBR_EVENTQ_LEN;
    _trx->ubr_tx.remote_rx_event_q.addr = remote_shm->addr + RX_EVENTQ_ADDR_OFFSET;
    _trx->ubr_tx.remote_rx_event_q.len = UBR_EVENTQ_LEN;
    _trx->ubr_rx.remote_data_status_q.addr = remote_shm->addr + DATASTATUSQ_ADDR_OFFSET;
    _trx->ubr_rx.remote_data_status_q.len = UBR_DATASTATUSQ_LEN;
    size_t addr_aligned_offset = Aligned64Offset(remote_shm->addr + DATAQ_ADDR_OFFSET);
    _trx->ubr_tx.remote_data_q.addr = remote_shm->addr + DATAQ_ADDR_OFFSET + addr_aligned_offset;
    _trx->ubr_tx.remote_data_q.len = remote_shm->len - DATAQ_ADDR_OFFSET - addr_aligned_offset;
    return UBRING_OK;
}

RETURN_CODE UBRing::InitializeServerLegacyFormat()
{
    uint32_t local_data_msg_cap = (uint32_t)(_trx->ubr_rx.local_data_q.len / UBR_MSG_LEN);
    uint32_t remote_data_msg_cap = (uint32_t)(_trx->ubr_tx.remote_data_q.len / UBR_MSG_LEN);
    _trx->ubr_rx.capacity = local_data_msg_cap;
    _trx->ubr_tx.capacity = remote_data_msg_cap;
    RETURN_CODE rc = UBRingManager::GetUbrDealMsgMaxCnt(
        _trx->ubr_rx.capacity, &_trx->ubr_rx.deal_msg_max_cnt);
    if (UNLIKELY(rc != UBRING_OK)) {
        LOG(ERROR) << "Get ubring deal msg max cnt.";
        return rc;
    }
    PrewriteUbrRx(&_trx->ubr_rx);
    PrewriteUbrTx(&_trx->ubr_tx);

    reinterpret_cast<UbrDataStatusQMsg*>(_trx->ubr_tx.local_data_status_q.addr)
        ->StoreTail(remote_data_msg_cap - 1);
    reinterpret_cast<UbrDataStatusQMsg*>(_trx->ubr_rx.remote_data_status_q.addr)
        ->StoreTail(local_data_msg_cap - 1);
    return UBRING_OK;
}

RETURN_CODE UBRing::UbrServerTrxInit(SHM* local_shm, SHM* remote_shm,
                                     UbrDataFormat format)
{
    if (ATOMIC_LOAD(_trx->device_fault)) {
        return UBRING_ERR;
    }
    RETURN_CODE rc = UbrTrxMapShm(local_shm, remote_shm);
    if (UNLIKELY(rc != UBRING_OK)) {
        LOG(ERROR) << "Trx map shared memory failed.";
        return rc;
    }

    if (format == UBR_DATA_FORMAT_LEGACY_64) {
        rc = InitializeServerLegacyFormat();
    } else if (format == UBR_DATA_FORMAT_IPC_V2) {
        rc = UbrPrepareIpcV2Format() == 0 ? UBRING_OK : UBRING_ERR;
    } else {
        rc = UBRING_ERR;
    }
    if (UNLIKELY(rc != UBRING_OK)) {
        return rc;
    }

    if (UNLIKELY(UbrAddTimer() != UBRING_OK)) {
        LOG(ERROR) << "Ubr add timer failed, local_name=" << local_shm->name;
        return UBRING_ERR;
    }

    std::lock_guard<pthread_mutex_t> lock(UBRingManager::g_ubr_trx_mgr_mtx);
    if (ATOMIC_LOAD(_trx->device_fault)) {
        return UBRING_ERR;
    }
    ((UbrDataStatusQMsg *)(_trx->ubr_tx.local_data_status_q.addr))->timeout =
        FLAGS_ub_connect_timeout_s;
    ((UbrDataStatusQMsg *)(_trx->ubr_rx.remote_data_status_q.addr))->timeout =
        FLAGS_ub_connect_timeout_s;

    reinterpret_cast<UbrEventQMsg*>(_trx->ubr_tx.remote_rx_event_q.addr)
        ->StoreFlag(UBR_STATE_CONNECTED);
    reinterpret_cast<UbrEventQMsg*>(_trx->ubr_rx.local_rx_event_q.addr)
        ->StoreFlag(UBR_STATE_CONNECTED);
    _trx->ubr_tx.trx_state.store(UBR_STATE_CONNECTED, butil::memory_order_relaxed);
    _trx->ubr_rx.trx_state.store(UBR_STATE_CONNECTED, butil::memory_order_relaxed);
    _trx->data_format = format;
    ATOMIC_STORE(_trx->initializing, false);
    return UBRING_OK;
}

int UBRing::UbrPrepareIpcV2Format()
{
    if (_trx == nullptr || _trx->data_format != UBR_DATA_FORMAT_NONE) {
        LOG(ERROR) << "Prepare IPC_V2 format failed, invalid transaction state.";
        return -1;
    }
    if (_trx->ubr_rx.local_data_q.addr == nullptr ||
        _trx->ubr_tx.remote_data_q.addr == nullptr ||
        _trx->ubr_tx.local_data_status_q.addr == nullptr ||
        _trx->ubr_rx.remote_data_status_q.addr == nullptr) {
        LOG(ERROR) << "Prepare IPC_V2 format failed, queue is not mapped.";
        return -1;
    }

    UbrDataStatusQMsg* local_status = reinterpret_cast<UbrDataStatusQMsg*>(
        _trx->ubr_tx.local_data_status_q.addr);
    UbrDataStatusQMsg* remote_status = reinterpret_cast<UbrDataStatusQMsg*>(
        _trx->ubr_rx.remote_data_status_q.addr);
    IpcV2QueueView tx_queue;
    IpcV2QueueView rx_queue;
    if (!MapIpcV2Queue(_trx->ubr_tx.remote_data_q.addr,
                       _trx->ubr_tx.remote_data_q.len,
                       &local_status->tail, tx_queue) ||
        !MapIpcV2Queue(_trx->ubr_rx.local_data_q.addr,
                       _trx->ubr_rx.local_data_q.len,
                       &remote_status->tail, rx_queue)) {
        LOG(ERROR) << "Prepare IPC_V2 format failed, invalid queue layout.";
        return -1;
    }
    if (!IpcV2RxView::InitializeShared(rx_queue.slots, rx_queue.tail,
                                       rx_queue.capacity)) {
        LOG(ERROR) << "Prepare IPC_V2 receive queue failed.";
        return -1;
    }

    _trx->ubr_tx.capacity = tx_queue.capacity;
    _trx->ubr_tx.write_pos.store(0, butil::memory_order_relaxed);
    _trx->ubr_tx.ep_last_cap.store(0, butil::memory_order_relaxed);
    _trx->ubr_rx.capacity = rx_queue.capacity;
    _trx->ubr_rx.read_pos = 0;
    _trx->ubr_rx.ep_eof_pos = 0;
    _trx->ubr_rx.ipc_v2_read_offset = 0;
    _trx->data_format = UBR_DATA_FORMAT_IPC_V2;
    return 0;
}

int UBRing::UbrAllocateServerShm(SHM* remote_trx_shm, SHM* local_trx_shm,
                                 UbrDataFormat format) {
    if (UBRingManager::AcquireUbrTrxFromMgr(&_trx) != UBRING_OK) {
        return -1;
    }
    _trx->type = TCP_TRX;
    if (RegisterShmName(&_trx->remote_shm, remote_trx_shm->name) != UBRING_OK ||
        RegisterShmName(&_trx->local_shm, local_trx_shm->name) != UBRING_OK) {
        UbrTrxAbort();
        return -1;
    }
    UbrSetSleepTask(UBR_TASK_ACCEPT_MAP_FRONT);
    if (ShmRemoteMalloc(remote_trx_shm) != UBRING_OK) {
        LOG(ERROR) << "Trx apply remote shared memory failed.";
        UbrTrxAbort();
        return -1;
    }
    RecordShm(&_trx->remote_shm, *remote_trx_shm);
    if (ATOMIC_LOAD(_trx->device_fault) ||
        ShmLocalCalloc(local_trx_shm) != UBRING_OK) {
        LOG(ERROR) << "Trx apply local shared memory failed.";
        UbrTrxAbort();
        return -1;
    }
    RecordShm(&_trx->local_shm, *local_trx_shm);
    if (UbrServerTrxInit(local_trx_shm, remote_trx_shm, format) != UBRING_OK) {
        LOG(ERROR) << "Server trx init failed.";
        UbrTrxAbort();
        return -1;
    }
    return 0;
}

int UBRing::UbrAllocateLocalShm(SHM *local_trx_shm, const char *shm_name)
{
    if (UNLIKELY((UBRingManager::AcquireUbrTrxFromMgr(&(_trx))) != UBRING_OK)) {
        LOG(ERROR) << "Acquire ubrtrx failed, local_name=" << shm_name;
        return -1;
    }

    _trx->type = TCP_TRX;
    RETURN_CODE rc = ApplyAndMapLocalShm(local_trx_shm, shm_name);
    if (UNLIKELY(rc != UBRING_OK)) {
        LOG(ERROR) << "Trx apply or map local shared memory failed, local_name=" << shm_name;
        UbrTrxAbort();
        return -1;
    }
    return 0;
}

int UBRing::UbrMapRemoteShm(SHM *local_trx_shm, const char *local_name,
                          uint64_t remote_shm_len, UbrDataFormat format)
{
    RETURN_CODE rc = UbrMapRemoteShmAddTimer(
        local_trx_shm, local_name, remote_shm_len, format);
    if (UNLIKELY(rc != UBRING_OK)) {
        LOG(ERROR) << "Connect Trx failed, local shm name=" << local_trx_shm->name;
        return -1;
    }
    return 0;
}

void UBRing::InitializeClientLegacyFormat()
{
    // The local and remote Legacy initialization has already set the RX and
    // TX capacities. Only prewrite the queues here.
    PrewriteUbrRx(&_trx->ubr_rx);
    PrewriteUbrTx(&_trx->ubr_tx);
}

RETURN_CODE UBRing::InitializeClientLocalLegacyFormat()
{
    _trx->ubr_rx.capacity =
        (uint32_t)(_trx->ubr_rx.local_data_q.len / UBR_MSG_LEN);
    RETURN_CODE rc = UBRingManager::GetUbrDealMsgMaxCnt(
        _trx->ubr_rx.capacity, &_trx->ubr_rx.deal_msg_max_cnt);
    if (UNLIKELY(rc != UBRING_OK)) {
        LOG(ERROR) << "Get ubring deal msg max cnt.";
        return rc;
    }
    return UBRING_OK;
}

void UBRing::InitializeClientRemoteLegacyFormat()
{
    _trx->ubr_tx.capacity =
        (uint32_t)(_trx->ubr_tx.remote_data_q.len / UBR_MSG_LEN);
}

RETURN_CODE UBRing::ActivateClientFormat()
{
    std::lock_guard<pthread_mutex_t> lock(UBRingManager::g_ubr_trx_mgr_mtx);
    if (ATOMIC_LOAD(_trx->device_fault)) {
        return UBRING_ERR;
    }
    // Only publish the connected states here. UbrMapRemoteShmAddTimer has
    // already started the timers; preserve that legacy ordering.
    reinterpret_cast<UbrEventQMsg*>(_trx->ubr_rx.remote_tx_event_q.addr)
        ->StoreFlag(UBR_STATE_CONNECTED);
    reinterpret_cast<UbrEventQMsg*>(_trx->ubr_rx.local_rx_event_q.addr)
        ->StoreFlag(UBR_STATE_CONNECTED);
    _trx->ubr_tx.trx_state.store(UBR_STATE_CONNECTED, butil::memory_order_relaxed);
    _trx->ubr_rx.trx_state.store(UBR_STATE_CONNECTED, butil::memory_order_relaxed);
    ATOMIC_STORE(_trx->initializing, false);
    return UBRING_OK;
}

RETURN_CODE UBRing::UbrMapRemoteShmAddTimer(SHM *local_trx_shm, const char *local_name,
                                        uint64_t remote_shm_len,
                                        UbrDataFormat format)
{
    uint64_t start_time = GetCurNanoSeconds();

    // Use the base Hello length, not a tail initialized for a particular format.
    // Bound the conversion and the current Legacy capacity before mapping.
    // ShmRemoteMalloc additionally checks the minimum size and allocation unit.
    if (remote_shm_len > std::numeric_limits<size_t>::max() ||
        remote_shm_len / UBR_MSG_LEN > std::numeric_limits<uint32_t>::max()) {
        LOG(ERROR) << "Remote shared memory length is too large: " << remote_shm_len;
        return SHM_ERR_INPUT_INVALID;
    }
    SHM remote_trx_shm = {nullptr, static_cast<size_t>(remote_shm_len),
                         0, {0}, local_trx_shm->fd};
    int result = snprintf(remote_trx_shm.name,
        SHM_MAX_NAME_BUFF_LEN,
        "%s_%s_%s",
        SHM_NAME_PREFIX,
        local_name,
        SERVER_SHM_NAME_SUFFIX);
    if (UNLIKELY(result < 0 || result >= SHM_MAX_NAME_BUFF_LEN)) {
        LOG(ERROR) << "Copy server shared memory name failed, local_name="
                   << local_name << ", ret=" << result;
        return UBRING_ERR;
    }
    UbrSetSleepTask(UBR_TASK_CONNECT_MAP_FRONT);
    RETURN_CODE rc = ApplyAndMapRemoteShm(&remote_trx_shm);
    if (UNLIKELY(rc != UBRING_OK)) {
        LOG(ERROR) << "Connect Trx map shared memory failed, remote shm=" << remote_trx_shm.name;
        return rc;
    }
    if (ATOMIC_LOAD(_trx->device_fault)) {
        return UBRING_ERR;
    }
    if (format == UBR_DATA_FORMAT_LEGACY_64) {
        InitializeClientRemoteLegacyFormat();
        rc = InitializeClientLocalLegacyFormat();
        if (LIKELY(rc == UBRING_OK)) {
            InitializeClientLegacyFormat();
        }
    } else if (format == UBR_DATA_FORMAT_IPC_V2) {
        rc = UbrPrepareIpcV2Format() == 0 ? UBRING_OK : UBRING_ERR;
    } else {
        rc = UBRING_ERR;
    }
    if (UNLIKELY(rc != UBRING_OK)) {
        LOG(ERROR) << "Initialize client data format failed, local_name="
                   << local_name << ", format=" << format;
        return rc;
    }

    if (UNLIKELY(UbrAddTimer() != UBRING_OK)) {
        LOG(ERROR) << "Ubr add timer failed, local_name=" << local_name;
        return UBRING_ERR;
    }

    UbrSetSleepTask(UBR_TASK_CONNECT_MAP_AFTER);

    uint32_t timeout = ((UbrDataStatusQMsg *)(_trx->ubr_tx.local_data_status_q.addr))->timeout;
    if (HasTimedOut(start_time, timeout) != UBRING_OK) {
        LOG(ERROR) << "Local shm " << local_trx_shm->name << " wait for connect remote map timeout.";
        DeleteTimerSafe(_trx->heartbeat_timer);
        DeleteTimerSafe(_trx->close_timer);
        _trx->heartbeat_timer = {};
        _trx->close_timer = {};
        return UBRING_ERR_TIMEOUT;
    }

    _trx->data_format = format;
    return ActivateClientFormat();
}

RETURN_CODE UBRing::ApplyAndMapLocalShm(SHM *local_trx_shm, const char *local_name)
{
    if (UNLIKELY(_trx == nullptr || local_trx_shm == nullptr)) {
        LOG(ERROR) << "Trx map Shared memory failed, trx is null, local_name=" << local_name;
        return UBRING_ERR;
    }
    int result = snprintf(local_trx_shm->name,
        SHM_MAX_NAME_BUFF_LEN,
        "%s_%s_%s",
        SHM_NAME_PREFIX,
        local_name,
        CLIENT_SHM_NAME_SUFFIX);
    if (UNLIKELY(result < 0 || result >= SHM_MAX_NAME_BUFF_LEN)) {
        LOG(ERROR) << "Copy client localTrx shared memory name failed, local_name=" << local_name << ", ret=" << result;
        return UBRING_ERR;
    }

    if (RegisterShmName(&_trx->local_shm, local_trx_shm->name) != UBRING_OK) {
        return UBRING_ERR;
    }
    RETURN_CODE rc = ShmLocalCalloc(local_trx_shm);
    if (UNLIKELY(rc != UBRING_OK)) {
        LOG(ERROR) << "Trx apply local shared memory failed, local shm name=" << local_trx_shm->name << ", rc=" << rc;
        if (rc == SHM_ERR_EXIST || rc == SHM_ERR_NOT_FOUND) {
            rc = UBR_ERR_ADDR_IN_USE;
        }
        return rc;
    }
    RecordShm(&_trx->local_shm, *local_trx_shm);
    if (ATOMIC_LOAD(_trx->device_fault)) {
        return UBRING_ERR;
    }
    rc = UbrTrxMapLocalShm(local_trx_shm);
    if (UNLIKELY(rc != UBRING_OK)) {
        LOG(ERROR) << "Trx map local shared memory failed, local shm name=" << local_trx_shm->name;
        return rc;
    }
    ((UbrDataStatusQMsg *)_trx->ubr_tx.local_data_status_q.addr)->timeout =
        FLAGS_ub_connect_timeout_s;
    return UBRING_OK;
}

RETURN_CODE UBRing::ApplyAndMapRemoteShm(SHM *remote_trx_shm)
{
    if (RegisterShmName(&_trx->remote_shm, remote_trx_shm->name) != UBRING_OK) {
        return UBRING_ERR;
    }
    RETURN_CODE rc = ShmRemoteMalloc(remote_trx_shm);
    if (UNLIKELY(rc != UBRING_OK)) {
        LOG(ERROR) << "Trx apply remote shared memory failed.";
        return rc;
    }
    RecordShm(&_trx->remote_shm, *remote_trx_shm);
    rc = UbrTrxMapRemoteShm(remote_trx_shm);
    if (UNLIKELY(rc != UBRING_OK)) {
        LOG(ERROR) << "Trx map shared memory failed.";
        return rc;
    }
    return UBRING_OK;
}

RETURN_CODE UBRing::WritevHasEnoughSpace(size_t buf_len)
{
    UbrDataStatusQMsg *data_status_msg = (UbrDataStatusQMsg *)_trx->ubr_tx.local_data_status_q.addr;
    uint32_t cap = _trx->ubr_tx.capacity;
    const uint32_t write_pos = _trx->ubr_tx.write_pos.load(butil::memory_order_relaxed);
    const uint32_t tail = data_status_msg->LoadTail();
    const uint32_t remain_chunk_num = AvailableSlots(cap, write_pos, tail);
    uint32_t need_msg_chunk_num = CalcUbrMsgChunkCnt((uint32_t)buf_len);
    if (need_msg_chunk_num >= cap) {
        LOG(ERROR) << "Ubr write failed, payload length=" << buf_len
                   << " needs " << need_msg_chunk_num << " chunks, capacity=" << cap << ".";
        errno = EMSGSIZE;
        return UBRING_ERR;
    }
    if (remain_chunk_num < need_msg_chunk_num) {
        return UBRING_RETRY;
    }
    return UBRING_OK;
}

RETURN_CODE UBRing::UbrClearResourceCheck(UbrTrx* trx, UbrCloseType close_type)
{
    if (UNLIKELY(trx == nullptr)) {
        LOG(ERROR) << "Trx close failed, trx is null.";
        return UBRING_ERR;
    }

    {
        std::lock_guard<pthread_mutex_t> lock(UBRingManager::g_ubr_trx_mgr_mtx);
        if (ATOMIC_LOAD(trx->initializing)) {
            ATOMIC_STORE(trx->device_fault, true);
            return UBRING_REENTRY;
        }
        int expected = UBR_CLOSE_FIRST;
        if (!ATOMIC_COMPARE_EXCHANGE_STRONG(
                trx->close_state, expected, UBR_CLOSE_SECOND)) {
            return UBRING_REENTRY;
        }
        // ReleaseTrx uses the same lock, so it cannot race this reference.
        ATOMIC_ADD(trx->ref_count, 1);
    }

    UbrEventQMsg* local_tx_event_q = (UbrEventQMsg *)trx->ubr_tx.local_tx_event_q.addr;
    if (local_tx_event_q->LoadFlag() == UBR_STATE_CONNECTED) {
        local_tx_event_q->StoreFlag(UBR_STATE_CLOSING);
    }

    DeleteTimerSafe(trx->close_timer);
    DeleteTimerSafe(trx->heartbeat_timer);
    trx->close_timer = {};
    trx->heartbeat_timer = {};

    if (local_tx_event_q->LoadFlag() == UBR_STATE_CLOSING) {
        local_tx_event_q->StoreFlag(UBR_STATE_CLOSED);
    }
    if (trx->ubr_rx.local_rx_event_q.addr != nullptr) {
        reinterpret_cast<UbrEventQMsg*>(trx->ubr_rx.local_rx_event_q.addr)
            ->StoreFlag(UBR_STATE_CLOSED);
    }
    trx->ubr_tx.trx_state.store(UBR_STATE_CLOSED, butil::memory_order_relaxed);
    trx->ubr_rx.trx_state.store(UBR_STATE_CLOSED, butil::memory_order_relaxed);

    return UBRING_OK;
}

RETURN_CODE UBRing::ClearTrxResource(UbrTrx* trx, UbrCloseType close_type)
{
    RETURN_CODE rc = UbrClearResourceCheck(trx, close_type);
    if (rc != UBRING_OK) {
        return rc;
    }

    if (close_type == UBR_SEND_CLOSE) {
        UnlinkLocalShm(trx);
    }
    // The close claim prevents a pending handshake from binding an owner.
    const SocketId owner_sid = trx->owner_sid;
    const uint64_t owner_fd_version = trx->owner_fd_version;
    rc = UbrAddAsynClearTimer(trx);
    // Health checks can revive a SocketId before the old ring finishes closing.
    // Address pins the live socket while we verify its TCP connection.
    SocketUniquePtr owner;
    if (close_type != UBR_SEND_CLOSE && owner_sid != INVALID_SOCKET_ID &&
        Socket::Address(owner_sid, &owner) == 0 &&
        owner->HasFileDescriptorVersion(owner_fd_version)) {
        owner->SetFailed();
    }
    return rc;
}

RETURN_CODE UBRing::UbrTrxCloseCheck(UbrTrx *trx)
{
    if (UNLIKELY(trx == nullptr)) {
        LOG(ERROR) << "Trx close failed, client trx is null.";
        return UBRING_ERR;
    }
    int expected = MAX_CLOSE_COUNT;
    if (!ATOMIC_COMPARE_EXCHANGE_STRONG(trx->close_cnt, expected, MAX_CLOSE_COUNT - 1)) {
        LOG(INFO) << "Trx close skipped, already closing, trx local name=" << trx->local_shm.name;
        return UBRING_REENTRY;
    }

    if (UNLIKELY(trx->ubr_tx.local_tx_event_q.addr == nullptr)) {
        LOG(ERROR) << "Trx close failed, local_tx_event_q addr is NULL, trx local name=" << trx->local_shm.name;
        return UBRING_ERR;
    }
    return UBRING_OK;
}

ssize_t UBRing::StartReadv(UbrTrx *trx, const struct iovec *iov, int iovcnt, size_t remain_buf_len)
{
    ssize_t total_recv_len = 0;
    int iov_index = 0;
    size_t iov_pos = 0;
    UbrMsgFormat *data_msg = (UbrMsgFormat *)trx->ubr_rx.local_data_q.addr;
    bool not_eof_encountered = true;
    while (not_eof_encountered && remain_buf_len > 0) {
        if (UNLIKELY(CheckTrxRecvPreCheck(trx) != UBRING_OK)) {
            return UBRING_ERR;
        }
        UbrMsgFormat *current_chunk = &data_msg[trx->ubr_rx.read_pos];
        uint8_t flag = current_chunk->header[UBR_MSG_FLAG_INDEX];
        if (flag == UBR_MSG_CHUNK_NONE) {
            if (total_recv_len > 0) {
                break;
            }
            errno = EAGAIN;
            return -1;
        }
        if (flag == UBR_MSG_CHUNK_EOF) {
            not_eof_encountered = false;
        }
        uint8_t chunk_msg_len = current_chunk->header[UBR_MSG_LEN_INDEX];
        uint8_t cur_index = current_chunk->header[UBR_MSG_CUR_INDEX];
        if (UNLIKELY(!IsRecvChunkHeaderValid(chunk_msg_len, cur_index))) {
            LOG(ERROR) << "Trx readv failed, invalid chunk header msg_len="
                       << (uint32_t)chunk_msg_len << " cur_index=" << (uint32_t)cur_index;
            errno = EBADMSG;
            return UBRING_ERR;
        }
        uint8_t recv_len =
            remain_buf_len > (size_t)(chunk_msg_len - cur_index) ? (chunk_msg_len - cur_index) : (uint8_t)remain_buf_len;
        while (iov_index < iovcnt && recv_len > 0) {
            size_t copy_len =
                recv_len > (iov[iov_index].iov_len - iov_pos) ? iov[iov_index].iov_len - iov_pos : (size_t)recv_len;
            memcpy((uint8_t *)iov[iov_index].iov_base + iov_pos, current_chunk->payload.inner + cur_index, copy_len);
            recv_len -= (uint8_t)copy_len;
            iov_pos += copy_len;
            cur_index += (uint8_t)copy_len;
            if (iov_pos == iov[iov_index].iov_len) {
                iov_index++;
                iov_pos = 0;
            }
            remain_buf_len -= copy_len;
            total_recv_len += (ssize_t)copy_len;
        }
        current_chunk->header[UBR_MSG_CUR_INDEX] = cur_index;
        if (current_chunk->header[UBR_MSG_CUR_INDEX] == chunk_msg_len) {
            current_chunk->header[UBR_MSG_FLAG_INDEX] = UBR_MSG_CHUNK_NONE;
            UpdateDataQTail(trx);
            trx->ubr_rx.read_pos = (trx->ubr_rx.read_pos + 1) % trx->ubr_rx.capacity;
        }
    }
    return total_recv_len;
}
}  // namespace ubring
}  // namespace brpc
