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

#ifndef BRPC_UBR_TRX_H
#define BRPC_UBR_TRX_H
#include <stdint.h>
#include <stdlib.h>
#include <sys/uio.h>
#include "butil/atomicops.h"
#include "brpc/socket_id.h"
#include "brpc/ubshm/shm/shm_def.h"
#include "brpc/ubshm/common/common.h"
#include "brpc/ubshm/common/thread_lock.h"
#include "brpc/ubshm/timer/timer_mgr.h"
#include "brpc/ubshm/ubr_data_format.h"
#include "brpc/ubshm/ubr_msg.h"

/* +----------------------------------------------------------------------------+
   │                                 UbrTrx shm                                 │
   +-------------+-------------+-------------+---------------+------------------+
   │  TxEventQ   │  RxEventQ   │ DataStatusQ │ zero(44Bytes) |     DataQ        │
   +-------------+-------------+-------------+---------------+------------------+ */

#define UBR_EVENTQ_LEN sizeof(UbrEventQMsg)
#define UBR_DATASTATUSQ_LEN sizeof(UbrDataStatusQMsg)

#define TX_EVENTQ_ADDR_OFFSET 0
#define RX_EVENTQ_ADDR_OFFSET UBR_EVENTQ_LEN
#define DATASTATUSQ_ADDR_OFFSET ((UBR_EVENTQ_LEN) << 1)
#define DATAQ_ADDR_OFFSET (DATASTATUSQ_ADDR_OFFSET + UBR_DATASTATUSQ_LEN)
#define MB_TO_BYTE (1024 * 1024)
#define MAX_CLOSE_COUNT 2

#define SHM_NAME_PREFIX "UBRING"
#define SERVER_SHM_NAME_SUFFIX "S"
#define CLIENT_SHM_NAME_SUFFIX "C"

namespace brpc {
namespace ubring {
extern RETURN_CODE(*g_before_tcp_close)(int);
extern RETURN_CODE(*g_after_tcp_close)(int);

typedef enum {
    UBR_STATE_NONE,
    UBR_STATE_CONNECTED,
    UBR_STATE_CLOSING,
    UBR_STATE_CLOSED
} EventQState;

typedef enum {
    UBR_SEND_CLOSE,
    UBR_CALL_BACK_CLOSE,
    UBR_PASSIVE_CLOSE
} UbrCloseType;

typedef enum {
    UBR_CLOSE_FIRST,
    UBR_CLOSE_SECOND,
    UBR_CLOSE_END
} UbrCloseCount;

typedef enum {
    UDP_TRX,
    TCP_TRX,
    UBR_TRX
} UbrTrxType;

typedef enum {
    UBR_TASK_CONNECT_MAP_FRONT,
    UBR_TASK_CONNECT_MAP_AFTER,
    UBR_TASK_ACCEPT_MAP_FRONT,
    UBR_TASK_ACCEPT_MAP_AFTER,
    UBR_TASK_CLOSE,
    UBR_TASK_STEP_NUM
} UbrTaskStep;

typedef struct TagUbrDataStatusQMsg {
    uint32_t tail;
    uint32_t timeout;
    uint8_t heart_beat;

    uint32_t LoadTail() const {
        return __atomic_load_n(&tail, __ATOMIC_ACQUIRE);
    }

    void StoreTail(uint32_t pos) {
        __atomic_store_n(&tail, pos, __ATOMIC_RELEASE);
    }
} UbrDataStatusQMsg;

typedef struct TagUbrEventQMsg {
    uint64_t io_id;
    EventQState flag;

    EventQState LoadFlag() const {
        return __atomic_load_n(&flag, __ATOMIC_ACQUIRE);
    }

    void StoreFlag(EventQState state) {
        __atomic_store_n(&flag, state, __ATOMIC_RELEASE);
    }
} UbrEventQMsg;

typedef struct TagUbrAddrInfo {
    uint8_t *addr;
    size_t len;
} UbrAddrInfo;

typedef struct TagUbrTx {
    UbrAddrInfo remote_data_q;
    UbrAddrInfo remote_rx_event_q;
    UbrAddrInfo local_data_status_q;
    UbrAddrInfo local_tx_event_q;
    uint64_t out_io_id;
    butil::atomic<uint32_t> write_pos{0};
    uint32_t capacity;
    UbrMsgFormat local_msg_space;
    uint32_t hb_retry_cnt;
    butil::atomic<uint32_t> ep_last_cap{0};
    butil::atomic<EventQState> trx_state{UBR_STATE_NONE};
} UbrTx;

typedef struct TagUbrRx {
    UbrAddrInfo local_data_q;
    UbrAddrInfo local_rx_event_q;
    UbrAddrInfo remote_data_status_q;
    UbrAddrInfo remote_tx_event_q;
    uint64_t in_io_id;
    uint32_t read_pos;
    uint32_t capacity;
    uint32_t deal_msg_num;
    uint32_t deal_msg_max_cnt;
    uint32_t ep_eof_pos;
    uint32_t ipc_v2_read_offset;
    butil::atomic<EventQState> trx_state{UBR_STATE_NONE};
} UbrRx;

enum UbrShmNameState {
    UBR_SHM_NAME_OWNED,
    UBR_SHM_NAME_RELEASING,
    UBR_SHM_NAME_RELEASED  // Unlinked or owned by the SHM retry queue.
};

typedef struct TagUbrTrx {
    UbrTx ubr_tx;
    UbrRx ubr_rx;
    uint64_t ubr_id;
    // Bound when the handshake commits, under the transaction manager lock.
    SocketId owner_sid = INVALID_SOCKET_ID;
    uint64_t owner_fd_version = 0;
    uint32_t trx_mgr_index;
    UbrTrxType type;
    UbrDataFormat data_format;
    SHM local_shm;
    SHM remote_shm;
    TimerId close_timer;
    TimerId heartbeat_timer;
    TimerId cleanup_timer;
    struct TagUbrTrx* cleanup_next;
    int64_t cleanup_deadline_us;
    // The ring, cleanup callback and device-event callback hold references.
    butil::atomic<int> ref_count{0};
    // SDK events defer cleanup until queue initialization has completed.
    butil::atomic<bool> initializing{false};
    butil::atomic<bool> device_fault{false};
    butil::atomic<int> local_name_state{UBR_SHM_NAME_OWNED};
    bool local_shm_released;
    bool remote_shm_released;
    butil::atomic<int> close_cnt{0};
    butil::atomic<int> close_state{UBR_CLOSE_FIRST};
    butil::atomic<int> active_io{0};
} UbrTrx;

typedef struct TagFileLock {
    int lock_fd;
    char* lock_path;
} FileLock;

typedef struct TagUbrLinkLock {
    int file_lock_num;
    FileLock* file_lock;
} UbrLinkLock;

}
}
#endif //BRPC_UBR_TRX_H
