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

#ifndef BRPC_SHM_UBS_H
#define BRPC_SHM_UBS_H
#include "brpc/ubshm/ubs_mem/ubs_mem_def.h"
namespace brpc {
namespace ubring {
DECLARE_int32(ub_flying_io_timeout_s);

typedef enum TagUbsLogLevel {
    UBSM_LOG_DEBUG_LEVEL = 0,
    UBSM_LOG_INFO_LEVEL = 1,
    UBSM_LOG_WARN_LEVEL = 2,
    UBSM_LOG_ERROR_LEVEL = 3,
    UBSM_LOG_CLOSED_LEVEL = 4
} UbsLogLevel;

// ubsm SDK entry points used to map a segment. Kept in a struct so unit tests
// can substitute them when the SDK is unavailable.
typedef struct {
    int (*lookup)(const char *name, ubsmem_shmem_info_t *shm_info);
    int (*map)(void *addr, size_t length, int prot, int flags,
               const char *name, off_t offset, void **local_ptr);
} UbsShmMapOps;

RETURN_CODE UbsShmLocalMalloc(SHM *shm);
RETURN_CODE UbsShmMunmap(SHM *shm);
RETURN_CODE UbsShmFree(SHM *shm);
RETURN_CODE UbsShmLocalFree(SHM *shm);
RETURN_CODE UbsShmRemoteMalloc(SHM *shm);
RETURN_CODE UbsShmRemoteFree(SHM *shm);
// Map a segment after checking the declared length against the actual object
// size. The ops variants allow unit tests to provide fake SDK entry points.
RETURN_CODE UbsShmRemoteMallocWithOps(SHM *shm, const UbsShmMapOps *ops);
RETURN_CODE UbsShmLocalMmapWithOps(SHM *shm, int prot, const UbsShmMapOps *ops);
// Reject a segment whose declared length exceeds the actual object size.
RETURN_CODE CheckUbsShmSize(const SHM *shm, size_t actual_len);
RETURN_CODE UbsShmInit(void);
RETURN_CODE UbsShmFini(void);
RETURN_CODE UbsShmLocalMmap(SHM *shm, int prot);
void UbsMemLoggerPrint(int level, const char *msg);

void *UbsShmCallback(void* args);
RETURN_CODE UbsShmAddTimer(ShmList *shm_list);
RETURN_CODE InitShmTimer(ShmList **shm_list);
RETURN_CODE DestroyShmTimer(ShmList *shm_list);
RETURN_CODE AddShmToList(ShmList *shm_list, SHM *shm);
RETURN_CODE IsExistInShmList(ShmList *shm_list, const SHM *shm);
}
}
#endif //BRPC_SHM_UBS_H
