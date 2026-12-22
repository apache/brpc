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

#include <mutex>
#include <new>
#include <gflags/gflags.h>
#include "brpc/ubshm/ub_ring.h"
#include "brpc/ubshm/ub_ring_manager.h"
#include "butil/logging.h"
#include "butil/scoped_lock.h"
#include "butil/time.h"

namespace brpc {
namespace ubring {
DEFINE_int32(ubr_max_managed_num, 1024, "maximum number of managed ubring");
DEFINE_int32(tail_update_after_read, 8, "Position of the tail update after the read");

UbrMgr UBRingManager::g_ubr_mgr;
UbrLinkInfoMgr UBRingManager::g_link_info_mgr;
pthread_mutex_t UBRingManager::g_ubr_trx_mgr_mtx = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t UBRingManager::g_ubr_listener_mgr_mtx = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t UBRingManager::g_link_info_mgr_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_ubr_trx_idle = PTHREAD_COND_INITIALIZER;
static bool g_ubr_mgr_draining = false;

namespace {
pthread_mutex_t g_cleanup_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_cleanup_ready = PTHREAD_COND_INITIALIZER;
pthread_t g_cleanup_thread;
UbrTrx* g_cleanup_head = nullptr;
UbrTrx* g_cleanup_tail = nullptr;
bool g_cleanup_stop = false;

void* RunDeferredCleanup(void*) {
    std::unique_lock<pthread_mutex_t> lock(g_cleanup_mutex);
    while (!g_cleanup_stop) {
        UbrTrx* trx = g_cleanup_head;
        if (trx == nullptr) {
            pthread_cond_wait(&g_cleanup_ready, &g_cleanup_mutex);
            continue;
        }
        const int64_t remaining =
            trx->cleanup_deadline_us - butil::monotonic_time_us();
        if (remaining > 0) {
            const timespec deadline = butil::microseconds_from_now(remaining);
            pthread_cond_timedwait(&g_cleanup_ready, &g_cleanup_mutex,
                                   &deadline);
            continue;
        }
        g_cleanup_head = trx->cleanup_next;
        if (!g_cleanup_head) {
            g_cleanup_tail = nullptr;
        }
        trx->cleanup_next = nullptr;
        lock.unlock();
        UBRing::UbrAsynClearCallback(trx);
        lock.lock();
    }
    return nullptr;
}
}  // namespace

void UBRingManager::ScheduleCleanup(UbrTrx* trx, int64_t delay_us) {
    // The caller transfers its cleanup reference to the queue. The link is
    // part of the transaction slot so queuing needs neither memory nor an fd.
    LOCK_GUARD(g_cleanup_mutex);
    trx->cleanup_deadline_us = butil::monotonic_time_us() + delay_us;
    if (g_cleanup_tail &&
        g_cleanup_tail->cleanup_deadline_us <= trx->cleanup_deadline_us) {
        trx->cleanup_next = nullptr;
        g_cleanup_tail->cleanup_next = trx;
        g_cleanup_tail = trx;
        return;
    }
    if (!g_cleanup_head) {
        g_cleanup_tail = trx;
    }
    UbrTrx** position = &g_cleanup_head;
    while (*position != nullptr &&
           (*position)->cleanup_deadline_us <= trx->cleanup_deadline_us) {
        position = &(*position)->cleanup_next;
    }
    trx->cleanup_next = *position;
    *position = trx;
    if (position == &g_cleanup_head) {
        pthread_cond_signal(&g_cleanup_ready);
    }
}

uint64_t g_ubr_trx_num = 0;
uint64_t g_ub_event_cnt = 0;
uint64_t g_ubr_listener_num = 0;

RETURN_CODE UBRingManager::GetUbrDealMsgMaxCnt(const uint32_t capacity, uint32_t *deal_msg_max_cnt) {
    if (UNLIKELY(deal_msg_max_cnt == nullptr)) {
        LOG(ERROR) << "Get update factor failed, deal_msg_max_cnt is null.";
        return UBRING_ERR;
    }
    if (UNLIKELY(FLAGS_tail_update_after_read == 0)) {
        LOG(ERROR) << "Get update factor failed, factor is 0.";
        return UBRING_ERR;
    }
    *deal_msg_max_cnt = capacity / FLAGS_tail_update_after_read;
    return UBRING_OK;
}

RETURN_CODE UBRingManager::UbrMgrDefault()
{
    g_ubr_mgr.trx_num = 0;
    g_ubr_mgr.trx_cap = FLAGS_ubr_max_managed_num;
    g_ubr_mgr.trx_mgr_unit_status = nullptr;
    g_ubr_mgr.trx_mgr = nullptr;
    return UBRING_OK;
}

RETURN_CODE UBRingManager::UbrMgrInit() {
    LOCK_GUARD(g_ubr_trx_mgr_mtx);
    if (g_ubr_mgr.trx_mgr != nullptr) {
        return g_ubr_mgr_draining ? UBRING_ERR : UBRING_OK;
    }
    RETURN_CODE rc = UbrMgrDefault();
    if (UNLIKELY(rc != UBRING_OK)) {
        LOG(ERROR) << "Ubr manager set default values failed.";
        return rc;
    }

    g_ubr_mgr.trx_mgr = new (std::nothrow) UbrTrx[g_ubr_mgr.trx_cap];
    size_t trx_mgr_status_size = g_ubr_mgr.trx_cap * sizeof(UbrMgrUnitStatus);
    g_ubr_mgr.trx_mgr_unit_status = (UbrMgrUnitStatus *)malloc(trx_mgr_status_size);
    if (UNLIKELY(g_ubr_mgr.trx_mgr == nullptr ||
                 g_ubr_mgr.trx_mgr_unit_status == nullptr)) {
        LOG(ERROR) << "Ubr manager memory allocation failed.";
        delete[] g_ubr_mgr.trx_mgr;
        g_ubr_mgr.trx_mgr = nullptr;
        FREE_PTR(g_ubr_mgr.trx_mgr_unit_status);
        g_ubr_mgr.trx_cap = 0;
        return UBRING_ERR;
    }

    g_cleanup_stop = false;
    const int thread_error = pthread_create(
        &g_cleanup_thread, nullptr, RunDeferredCleanup, nullptr);
    if (thread_error != 0) {
        LOG(ERROR) << "Failed to start UBSHM cleanup worker, error="
                   << thread_error;
        delete[] g_ubr_mgr.trx_mgr;
        g_ubr_mgr.trx_mgr = nullptr;
        FREE_PTR(g_ubr_mgr.trx_mgr_unit_status);
        g_ubr_mgr.trx_cap = 0;
        return UBRING_ERR;
    }
    memset(g_ubr_mgr.trx_mgr_unit_status, UBR_MGR_UNIT_FREE, trx_mgr_status_size);
    LinkInfoInit();
    return UBRING_OK;
}

bool UBRingManager::UbrMgrFini(bool wait_for_transactions) {
    LOCK_GUARD(g_ubr_trx_mgr_mtx);
    if (!wait_for_transactions &&
        (g_ubr_mgr_draining || g_ubr_mgr.trx_num != 0)) {
        return false;
    }
    if (g_ubr_mgr_draining) {
        while (g_ubr_mgr_draining) {
            pthread_cond_wait(&g_ubr_trx_idle, &g_ubr_trx_mgr_mtx);
        }
        return true;
    }
    if (g_ubr_mgr.trx_mgr == nullptr) {
        return true;
    }
    g_ubr_mgr_draining = true;
    // Connections and cleanup callbacks retain transaction slots.
    while (g_ubr_mgr.trx_num != 0) {
        pthread_cond_wait(&g_ubr_trx_idle, &g_ubr_trx_mgr_mtx);
    }
    {
        LOCK_GUARD(g_cleanup_mutex);
        g_cleanup_stop = true;
        pthread_cond_signal(&g_cleanup_ready);
    }
    pthread_join(g_cleanup_thread, nullptr);
    delete[] g_ubr_mgr.trx_mgr;
    g_ubr_mgr.trx_mgr = nullptr;
    FREE_PTR(g_ubr_mgr.trx_mgr_unit_status);
    g_ubr_mgr.trx_cap = 0;
    {
        LOCK_GUARD(g_ubr_listener_mgr_mtx);
    }
    LinkInfoFini();
    g_ubr_mgr_draining = false;
    pthread_cond_broadcast(&g_ubr_trx_idle);
    return true;
}

RETURN_CODE UBRingManager::AcquireUbrTrxFromMgr(UbrTrx **trx) {
    if (UNLIKELY(trx == nullptr)) {
        LOG(ERROR) << "Acquire trx failed, trx is null.";
        return UBRING_ERR;
    }

    LOCK_GUARD(g_ubr_trx_mgr_mtx);
    if (UNLIKELY(g_ubr_mgr.trx_mgr == nullptr || g_ubr_mgr_draining)) {
        LOG(ERROR) << "UBSHM transaction manager is unavailable.";
        return UBRING_ERR;
    }

    if (g_ubr_mgr.trx_num >= g_ubr_mgr.trx_cap) {
        LOG(ERROR) << "Acquire trx failed, trx number is full.";
        return UBRING_ERR;
    }

    for (uint32_t i = 0; i < g_ubr_mgr.trx_cap; ++i) {
        if (g_ubr_mgr.trx_mgr_unit_status[i] == UBR_MGR_UNIT_FREE) {
            *trx = new (&g_ubr_mgr.trx_mgr[i]) UbrTrx{};
            g_ubr_mgr.trx_mgr_unit_status[i] = UBR_MGR_UNIT_USED;
            (*trx)->trx_mgr_index = i;
            (*trx)->ubr_id = g_ubr_trx_num;
            (*trx)->ref_count = 1;
            (*trx)->initializing = true;
            (*trx)->close_state = UBR_CLOSE_FIRST;
            (*trx)->close_cnt = MAX_CLOSE_COUNT;
            ++g_ubr_mgr.trx_num;
            ++g_ubr_trx_num;
            return UBRING_OK;
        }
    }
    LOG(ERROR) << "Acquire trx failed, no available space.";
    return UBRING_ERR;
}

RETURN_CODE UBRingManager::ReleaseUbrTrxFromMgr(UbrTrx *trx) {
    if (UNLIKELY(trx == nullptr)) {
        LOG(ERROR) << "Release trx failed, trx is null.";
        return UBRING_ERR;
    }

    LOCK_GUARD(g_ubr_trx_mgr_mtx);
    if (UNLIKELY(g_ubr_mgr.trx_mgr == nullptr)) {
        LOG(ERROR) << "Release trx failed, trx_mgr is null.";
        return UBRING_ERR;
    }

    uint32_t idx = trx->trx_mgr_index;
    if (g_ubr_mgr.trx_mgr_unit_status[idx] == UBR_MGR_UNIT_FREE) {
        LOG(INFO) << "Release trx already freed, name=" << trx->local_shm.name;
        return UBRING_OK;
    }

    if (g_ubr_mgr.trx_num == 0) {
        LOG(ERROR) << "Release trx failed, trx number is 0.";
        return UBRING_ERR;
    }

    if (ATOMIC_SUB(trx->ref_count, 1) != 1) {
        return UBRING_OK;
    }
    trx->local_shm.addr = nullptr;
    trx->ubr_tx.local_tx_event_q.addr = nullptr;
    trx->ubr_tx.local_data_status_q.addr = nullptr;
    trx->ubr_rx.local_rx_event_q.addr = nullptr;
    trx->ubr_rx.remote_data_status_q.addr = nullptr;
    g_ubr_mgr.trx_mgr_unit_status[idx] = UBR_MGR_UNIT_FREE;
    --g_ubr_mgr.trx_num;
    if (g_ubr_mgr.trx_num == 0) {
        pthread_cond_broadcast(&g_ubr_trx_idle);
    }
    return UBRING_OK;
}

void UBRingManager::LinkInfoInit(void) {

    size_t link_info_mgr_size = FLAGS_ubr_max_managed_num * sizeof(UbrLinkInfo);
    g_link_info_mgr.all_link_info = (UbrLinkInfo*) malloc(link_info_mgr_size);
    if (g_link_info_mgr.all_link_info == nullptr) {
        LOG(ERROR) << "all_link_info is NULL";
        LinkInfoFini();
        return;
    }

    g_link_info_mgr.link_mgr_unit_status = (UbrMgrUnitStatus*) malloc(link_info_mgr_size);
    if (g_link_info_mgr.link_mgr_unit_status == nullptr) {
        LinkInfoFini();
        return;
    }

    memset(g_link_info_mgr.all_link_info, 0, link_info_mgr_size);
    memset(g_link_info_mgr.link_mgr_unit_status, 0, link_info_mgr_size);
}

void UBRingManager::LinkInfoFini(void) {
    if (g_link_info_mgr.link_mgr_unit_status == nullptr || g_link_info_mgr.all_link_info == nullptr) {
        LOG(ERROR) << "LinkInfo is NULL";
        return;
    }
    {
        LOCK_GUARD(g_link_info_mgr_mtx);
        FREE_PTR(g_link_info_mgr.all_link_info);
        FREE_PTR(g_link_info_mgr.link_mgr_unit_status);
    }

    g_link_info_mgr.link_num = 0;
}

void UBRingManager::AcquireLinkInfoToMgr(const char *listener_name, UbrTrx *trx) {
    if (listener_name == nullptr || trx == nullptr) {
        LOG(ERROR) << "LinkInfo acquire fail.";
        return;
    }

    if (g_link_info_mgr.link_mgr_unit_status == nullptr || g_link_info_mgr.all_link_info == nullptr) {
        LOG(ERROR) << "LinkInfo is NULL.";
        return;
    }
    uint32_t ubr_index = trx->trx_mgr_index;
    char* connect_name = trx->local_shm.name;
    if (g_link_info_mgr.link_mgr_unit_status[ubr_index] == UBR_MGR_UNIT_FREE) {
        strncpy(g_link_info_mgr.all_link_info[ubr_index].connect_name,
                      connect_name, SHM_MAX_NAME_BUFF_LEN);
        strncpy(g_link_info_mgr.all_link_info[ubr_index].listener_name,
                      listener_name, SHM_MAX_NAME_BUFF_LEN);
        g_link_info_mgr.link_mgr_unit_status[ubr_index] = UBR_MGR_UNIT_USED;
        g_link_info_mgr.link_num++;
    }
}

void UBRingManager::ReleaseLinkInfoFromMgr(UbrTrx *trx) {
    if (trx == nullptr || g_link_info_mgr.link_mgr_unit_status == nullptr) {
        LOG(ERROR) << "LinkInfo release fail.";
        return;
    }

    if (g_link_info_mgr.link_mgr_unit_status[trx->trx_mgr_index] == UBR_MGR_UNIT_FREE) {
        LOG(ERROR) << "Release linkInfo failed, trx is not in manager.";
        return;
    }
    g_link_info_mgr.link_mgr_unit_status[trx->trx_mgr_index] = UBR_MGR_UNIT_FREE;
    g_link_info_mgr.link_num--;
}

int32_t UBRingManager::UbEventCallback(const char *shm_name)
{
    if (UNLIKELY(shm_name == nullptr)) {
        LOG(ERROR) << "Ub event callback failed, shm name is null.";
        return UBRING_ERR;
    }
    LOG(INFO) << "Ub event callback is processing. shm_name=" << shm_name;
    UbrTrx* trx = nullptr;
    bool already_closing = false;
    {
        LOCK_GUARD(g_ubr_trx_mgr_mtx);
        for (uint32_t i = 0; i < g_ubr_mgr.trx_cap; ++i) {
            if (g_ubr_mgr.trx_mgr_unit_status[i] == UBR_MGR_UNIT_FREE) {
                continue;
            }
            UbrTrx* candidate = &g_ubr_mgr.trx_mgr[i];
            if (strcmp(candidate->local_shm.name, shm_name) == 0 ||
                strcmp(candidate->remote_shm.name, shm_name) == 0) {
                if (ATOMIC_LOAD(candidate->close_state) != UBR_CLOSE_FIRST) {
                    already_closing = true;
                    continue;
                }
                ATOMIC_STORE(candidate->device_fault, true);
                if (ATOMIC_LOAD(candidate->initializing)) {
                    return UBRING_OK;
                }
                trx = candidate;
                ATOMIC_ADD(trx->ref_count, 1);
                ++g_ub_event_cnt;
                break;
            }
        }
    }
    if (trx == nullptr) {
        return already_closing ? UBRING_OK : UBRING_ERR;
    }
    const RETURN_CODE rc = UBRing::UbrPassiveClearTrx(trx);
    ReleaseUbrTrxFromMgr(trx);
    return rc;
}
}
}
