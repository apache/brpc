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

#if BRPC_WITH_RDMA

#include <dlfcn.h>                                // dlopen
#include <pthread.h>
#include <stdlib.h>
#include <memory>
#include <utility>
#include <vector>
#include <gflags/gflags.h>
#include "bthread/bthread.h"
#include "butil/containers/flat_map.h"            // butil::FlatMap
#include "butil/debug/leak_annotations.h"
#include "butil/errno.h"
#include "butil/fd_guard.h"
#include "butil/fd_utility.h"                     // butil::make_non_blocking
#include "butil/logging.h"
#include "butil/scoped_lock.h"
#include "brpc/socket.h"
#include "brpc/rdma/block_pool.h"
#include "brpc/rdma/rdma_endpoint.h"
#include "brpc/rdma/rdma_helper.h"
#include "brpc/rdma/srq_receive_pool.h"
#include "brpc/rdma/srq_worker.h"


namespace butil {
namespace iobuf {
// declared in iobuf.cpp
extern void* (*blockmem_allocate)(size_t);
extern void  (*blockmem_deallocate)(void*);
}
}

namespace brpc {
namespace rdma {

void* g_handle_ibverbs = nullptr;
bool g_skip_rdma_init = false;

ibv_device** (*IbvGetDeviceList)(int*) = nullptr;
void (*IbvFreeDeviceList)(ibv_device**) = nullptr;
ibv_context* (*IbvOpenDevice)(ibv_device*) = nullptr;
int (*IbvCloseDevice)(ibv_context*) = nullptr;
const char* (*IbvGetDeviceName)(ibv_device*) = nullptr;
int (*IbvForkInit)(void) = nullptr;
int (*IbvQueryDevice)(ibv_context*, ibv_device_attr*) = nullptr;
int (*IbvQueryPort)(ibv_context*, uint8_t, ibv_port_attr*) = nullptr;
int (*IbvQueryGid)(ibv_context*, uint8_t, int, ibv_gid*) = nullptr;
ibv_pd* (*IbvAllocPd)(ibv_context*) = nullptr;
int (*IbvDeallocPd)(ibv_pd*) = nullptr;
ibv_cq* (*IbvCreateCq)(ibv_context*, int, void*, ibv_comp_channel*, int) = nullptr;
int (*IbvDestroyCq)(ibv_cq*) = nullptr;
ibv_srq* (*IbvCreateSrq)(ibv_pd*, ibv_srq_init_attr*) = nullptr;
int (*IbvDestroySrq)(ibv_srq*) = nullptr;
ibv_qp* (*IbvCreateQp)(ibv_pd*, ibv_qp_init_attr*) = nullptr;
int (*IbvModifyQp)(ibv_qp*, ibv_qp_attr*, ibv_qp_attr_mask) = nullptr;
int (*IbvQueryQp)(ibv_qp*, ibv_qp_attr*, ibv_qp_attr_mask, ibv_qp_init_attr*) = nullptr;
int (*IbvDestroyQp)(ibv_qp*) = nullptr;
ibv_comp_channel* (*IbvCreateCompChannel)(ibv_context*) = nullptr;
int (*IbvDestroyCompChannel)(ibv_comp_channel*) = nullptr;
ibv_mr* (*IbvRegMr)(ibv_pd*, void*, size_t, int) = nullptr;
int (*IbvDeregMr)(ibv_mr*) = nullptr;
int (*IbvGetCqEvent)(ibv_comp_channel*, ibv_cq**, void**) = nullptr;
void (*IbvAckCqEvents)(ibv_cq*, unsigned int) = nullptr;
int (*IbvGetAsyncEvent)(ibv_context*, ibv_async_event*) = nullptr;
void (*IbvAckAsyncEvent)(ibv_async_event*) = nullptr;
const char* (*IbvEventTypeStr)(ibv_event_type) = nullptr;
int (*IbvQueryEce)(ibv_qp*, ibv_ece*) = nullptr;
int (*IbvSetEce)(ibv_qp*, ibv_ece*) = nullptr;

// NOTE:
// ibv_post_send, ibv_post_recv, ibv_poll_cq, ibv_req_notify_cq are all inline function
// defined in infiniband/verbs.h.

static int g_gid_tbl_len = 0;
static uint8_t g_gid_index = 0;
static ibv_gid g_gid;
static uint16_t g_lid;
static uint32_t g_active_mtu = IBV_MTU_1024;
static int g_max_sge = 0;
static uint32_t g_vendor_id = 0;
static bool g_srq_available = false;
static uint8_t g_port_num = 1;

static butil::atomic<uint32_t> g_comp_vector_index(0);

butil::atomic<bool> g_rdma_available(false);

DEFINE_int32(rdma_max_sge, 0, "Max SGE num in a WR");
DEFINE_string(rdma_device, "", "The name of the HCA device used "
                               "(Empty means using the first active device)");
DEFINE_int32(rdma_port, 1, "The port number to use. For RoCE, it is always 1.");
DEFINE_int32(rdma_gid_index, -1, "The GID index to use. -1 means using the last one.");
DECLARE_bool(rdma_connect_srq);

static ibv_device** g_devices = nullptr;
static ibv_context* g_context = nullptr;
static SocketId g_async_socket;
static ibv_pd* g_pd = nullptr;
static std::vector<ibv_mr*>* g_mrs = nullptr; // mr registered by brpc

enum class RegistrationKind { LEGACY_LOCAL, LOCAL, REMOTE_READ };
static butil::IOBuf::MemoryRegistration RegisterUserMemory(
        void* buf, size_t len, RegistrationKind kind, int* error);
static int FinishDeregisterMemory(void* buf, ibv_mr* mr, bool restore_on_error);

// A null entry reserves the base while IbvRegMr/IbvDeregMr is in flight, or
// permanently pins the address after an unrecoverable IbvDeregMr failure.
// Any entry keeps g_pd and this map alive across GlobalRelease().
static butil::FlatMap<void*, ibv_mr*>* g_user_mrs = nullptr;
static pthread_mutex_t g_user_mrs_lock = PTHREAD_MUTEX_INITIALIZER;

#if defined(UNIT_TEST)
void SetUserMrsForTest(butil::FlatMap<void*, ibv_mr*>* registrations) {
    BAIDU_SCOPED_LOCK(g_user_mrs_lock);
    g_user_mrs = registrations;
}

int SetRdmaMaxSgeForTest(int max_sge) {
    return std::exchange(g_max_sge, max_sge);
}
#endif

// Store the original IOBuf memalloc and memdealloc functions
static void* (*g_mem_alloc)(size_t) = nullptr;
static void (*g_mem_dealloc)(void*) = nullptr;

namespace {
struct IbvDeviceDeleter {
    void operator()(ibv_device** device_list) {
      IbvFreeDeviceList(device_list);
    }
};

struct IbvContextDeleter {
    void operator() (ibv_context* context) {
        IbvCloseDevice(context);
    }
};
}  // namespace

static void GlobalRelease() {
    g_rdma_available.store(false, butil::memory_order_release);
    usleep(100000);  // to avoid unload library too early

    // We do not set `g_async_socket' to failed explicitly to avoid
    // close async_fd twice.

    RdmaEndpoint::GlobalRelease();

    SrqReceivePool::RetryDeregistrations();
    if (SrqWorkerCount() != 0 || SrqReceivePool::RegisteredBytes() != 0) {
        // Business-owned IOBufs and quarantined DMA references may outlive
        // workers. Keep their PD, context and registered memory valid.
        LOG(WARNING) << "Retaining RDMA context for outstanding SRQ references";
        return;
    }

    {
        BAIDU_SCOPED_LOCK(g_user_mrs_lock);
        if (g_user_mrs != nullptr) {
            if (!g_user_mrs->empty()) {
                // A live buffer or its retry still owns the registration.
                LOG(WARNING) << "Retaining RDMA context for outstanding user memory";
                return;
            }
            delete g_user_mrs;
            g_user_mrs = nullptr;
        }
    }

    if (g_mrs) {
        for (size_t i = 0; i < g_mrs->size(); ++i) {
            IbvDeregMr((*g_mrs)[i]);
        }
        delete g_mrs;
        g_mrs = nullptr;
    }

    if (g_pd) {
        IbvDeallocPd(g_pd);
        g_pd = nullptr;
    }

    if (g_context) {
        IbvCloseDevice(g_context);
        g_context = nullptr;
    }

    if (g_devices) {
        IbvFreeDeviceList(g_devices);
        g_devices = nullptr;
    }
}

void* UserExtendBlockPool(void* region_base, size_t region_size,
                          int block_type) {
    return ExtendBlockPoolByUser(region_base, region_size, block_type);
}

void* UserExtendBlockPool(void* region_base, size_t region_size,
                          int block_type,
                          const ExtendBlockPoolOptions& options) {
    return ExtendBlockPoolByUser(region_base, region_size, block_type, options);
}

template <bool remote_read>
static bool RegisterPoolRegion(void* buf, size_t size, butil::IOBuf::MemoryRegistration* keys) {
    // Pool extensions are serialized. Reserve the slot before registration so
    // push_back cannot throw and unwind through the region's failure deleter.
    g_mrs->reserve(g_mrs->size() + 1);
    int access = IBV_ACCESS_LOCAL_WRITE;
    if (remote_read) {
        access |= IBV_ACCESS_REMOTE_READ;
    }
    errno = 0;
    ibv_mr* mr = IbvRegMr(g_pd, buf, size, access | IBV_ACCESS_RELAXED_ORDERING);
    if (mr == nullptr) {
        const int first_error = errno;
        LOG(WARNING) << "Retrying pool registration without relaxed ordering: "
                     << (first_error != 0 ? berror(first_error) : "provider did not set errno");
        errno = 0;
        mr = IbvRegMr(g_pd, buf, size, access);
        if (mr == nullptr) {
            const int saved_errno = errno != 0 ? errno : EIO;
            LOG(ERROR) << "Fail to register pool memory: " << berror(saved_errno);
            errno = saved_errno;
            return false;
        }
    }
    g_mrs->push_back(mr);
    *keys = {mr->lkey, remote_read ? mr->rkey : 0};
    return true;
}

#if defined(UNIT_TEST)
bool RegisterPoolRegionForTest(void* buf, size_t size, butil::IOBuf::MemoryRegistration* keys) {
    std::vector<ibv_mr*> mrs;
    auto* saved_mrs = std::exchange(g_mrs, &mrs);
    const bool ok = RegisterPoolRegion<false>(buf, size, keys);
    g_mrs = saved_mrs;
    return ok;
}
#endif

static void* BlockAllocate(size_t len) {
    if (len == 0) {
        errno = EINVAL;
        return nullptr;
    }
    void* ptr = AllocBlock(len);
    if (!ptr) {
        LOG(ERROR) << "Fail to get block from memory pool";
    }

    return ptr;
}

template <bool remote_read>
static butil::IOBuf::Block* CreateAppenderBlock(size_t block_size) {
    if (block_size <= GetBlockSize(2)) {
        return butil::iobuf::create_block(block_size);
    }
    // The fixed payload needs a dedicated MR when its block cannot fit in
    // the pool. Keep its keys and its release callback on the IOBuf block.
    const size_t payload_size = block_size - sizeof(butil::IOBuf::Block);
    void* data = malloc(payload_size);
    if (data == nullptr) {
        return nullptr;
    }
    int error;
    RegistrationKind kind = remote_read ? RegistrationKind::REMOTE_READ : RegistrationKind::LOCAL;
    butil::IOBuf::MemoryRegistration keys = RegisterUserMemory(data, payload_size, kind, &error);
    if (error != 0) {
        free(data);
        errno = error;
        return nullptr;
    }
    uint16_t flags = butil::IOBUF_BLOCK_FLAGS_LKEY | butil::IOBUF_BLOCK_FLAGS_RDMA_RESERVED;
    if (remote_read) {
        flags |= butil::IOBUF_BLOCK_FLAGS_RKEY;
    }
    butil::IOBuf::Block* block = butil::iobuf::create_user_block(
            data, payload_size, ReclaimRegisteredAppenderBlock, keys, flags, 0);
    if (block == nullptr) {
        ReclaimRegisteredAppenderBlock(data);
        errno = ENOMEM;
    }
    return block;
}

void BlockDeallocate(void* buf) {
    if (buf == nullptr) {
        errno = EINVAL;
        return;
    }
    int saved_errno = errno;
    if (DeallocBlock(buf) != 0 && errno == ERANGE) {
        // An IOBuf allocated before RDMA initialization can outlive the hook change.
        g_mem_dealloc(buf);
        errno = saved_errno;
    }
}

static void FindRdmaLid() {
    ibv_port_attr attr;
    if (IbvQueryPort(g_context, g_port_num, &attr) != 0) {
        return;
    }
    g_lid = attr.lid;
    LOG(INFO) << "RDMA LID changes to: " << g_lid;
    return;
}

static bool FindRdmaGid(ibv_context* context) {
    bool found = false;
    for (int i = g_gid_tbl_len - 1; i >= 0; --i) {
        ibv_gid gid;
        if (IbvQueryGid(context, g_port_num, i, &gid) != 0) {
            continue;
        }
        if (gid.global.interface_id == 0) {
            continue;
        }
        if (FLAGS_rdma_gid_index == i) {
            g_gid = gid;
            g_gid_index = i;
            return true;
        }
        // For infiniband, there is only one GID for each port.
        // For RoCE, there are 2 GIDs for each MAC and 2 GIDs for each IP.
        // Generally, the last GID is a RoCEv2-type GID generated by IP.
        if (!found) {
            g_gid = gid;
            g_gid_index = i;
            found = true;
        }
    }
    if (FLAGS_rdma_gid_index >= 0 && g_gid_index != FLAGS_rdma_gid_index) {
        found = false;
    }
    return found;
}

static void OnRdmaAsyncEvent(Socket* m) {
    int progress = Socket::PROGRESS_INIT;
    do {
        // One edge may cover many events. Drain the fd before resetting the
        // Socket event counter, otherwise QP destruction can wait forever for
        // a LAST_WQE event left unread on an already-readable fd.
        ibv_async_event event;
        while (IbvGetAsyncEvent(g_context, &event) == 0) {
            if (event.event_type != IBV_EVENT_QP_LAST_WQE_REACHED &&
                event.event_type != IBV_EVENT_SRQ_LIMIT_REACHED) {
                LOG(WARNING) << "rdma async event: "
                             << IbvEventTypeStr(event.event_type);
            }
            if (DispatchRdmaAsyncEvent(&event)) {
                continue;
            }
            switch (event.event_type) {
            case IBV_EVENT_LID_CHANGE:
                FindRdmaLid();
                break;
            case IBV_EVENT_GID_CHANGE:
                FindRdmaGid(g_context);
                break;
            case IBV_EVENT_DEVICE_FATAL:
                GlobalDisableRdma();
                break;
            default:
                break;
            }
            IbvAckAsyncEvent(&event);
        }
    } while (m->MoreReadEvents(&progress));
}

#define LoadSymbol(handle, func, symbol)                 \
    *(void**)(&func) = dlsym(handle, symbol);            \
    if (!func) {                                         \
        LOG(ERROR) << "Fail to find symbol: " << symbol; \
        return -1;                                       \
    }

// Soft-load an OPTIONAL symbol: if the symbol is missing (e.g. the
// installed libibverbs predates rdma-core v35 which introduced the ECE
// APIs), leave the function pointer nullptr and continue instead of failing
// the whole RDMA initialization. Callers MUST null-check before use.
#define LoadSymbolOptional(handle, func, symbol) \
    *(void**)(&func) = dlsym(handle, symbol);    \
    LOG_IF(WARNING, func == nullptr)                \
        << "Optional symbol not found (feature disabled): " << symbol;

static int ReadRdmaDynamicLib() {
    const static char* const kRdmaLibs[] = {
        "libibverbs.so",
        "libibverbs.so.1"
    };
    for (const char* lib : kRdmaLibs) {
        dlerror();  // Clear existing error
        g_handle_ibverbs = dlopen(lib, RTLD_LAZY);
        if (g_handle_ibverbs) {
            LOG(INFO) << "Successfully loaded " << lib;
            break;
        }
        LOG(WARNING) << "Failed to load " << lib << ": " << dlerror();
    }
    if (!g_handle_ibverbs) {
        LOG(ERROR) << "Failed to load any of the RDMA libraries";
        return -1;
    }

    LoadSymbol(g_handle_ibverbs, IbvGetDeviceList, "ibv_get_device_list");
    LoadSymbol(g_handle_ibverbs, IbvFreeDeviceList, "ibv_free_device_list");
    LoadSymbol(g_handle_ibverbs, IbvOpenDevice, "ibv_open_device");
    LoadSymbol(g_handle_ibverbs, IbvCloseDevice, "ibv_close_device");
    LoadSymbol(g_handle_ibverbs, IbvGetDeviceName, "ibv_get_device_name");
    LoadSymbol(g_handle_ibverbs, IbvForkInit, "ibv_fork_init");
    LoadSymbol(g_handle_ibverbs, IbvQueryDevice, "ibv_query_device");
    LoadSymbol(g_handle_ibverbs, IbvQueryPort, "ibv_query_port");
    LoadSymbol(g_handle_ibverbs, IbvQueryGid, "ibv_query_gid");
    LoadSymbol(g_handle_ibverbs, IbvAllocPd, "ibv_alloc_pd");
    LoadSymbol(g_handle_ibverbs, IbvDeallocPd, "ibv_dealloc_pd");
    LoadSymbol(g_handle_ibverbs, IbvCreateCq, "ibv_create_cq");
    LoadSymbol(g_handle_ibverbs, IbvDestroyCq, "ibv_destroy_cq");
    LoadSymbol(g_handle_ibverbs, IbvCreateSrq, "ibv_create_srq");
    LoadSymbol(g_handle_ibverbs, IbvDestroySrq, "ibv_destroy_srq");
    LoadSymbol(g_handle_ibverbs, IbvCreateQp, "ibv_create_qp");
    LoadSymbol(g_handle_ibverbs, IbvModifyQp, "ibv_modify_qp");
    LoadSymbol(g_handle_ibverbs, IbvQueryQp, "ibv_query_qp");
    LoadSymbol(g_handle_ibverbs, IbvDestroyQp, "ibv_destroy_qp");
    LoadSymbol(g_handle_ibverbs, IbvCreateCompChannel, "ibv_create_comp_channel");
    LoadSymbol(g_handle_ibverbs, IbvDestroyCompChannel, "ibv_destroy_comp_channel");
    LoadSymbol(g_handle_ibverbs, IbvRegMr, "ibv_reg_mr");
    LoadSymbol(g_handle_ibverbs, IbvDeregMr, "ibv_dereg_mr");
    LoadSymbol(g_handle_ibverbs, IbvGetCqEvent, "ibv_get_cq_event");
    LoadSymbol(g_handle_ibverbs, IbvAckCqEvents, "ibv_ack_cq_events");
    LoadSymbol(g_handle_ibverbs, IbvGetAsyncEvent, "ibv_get_async_event");
    LoadSymbol(g_handle_ibverbs, IbvAckAsyncEvent, "ibv_ack_async_event");
    LoadSymbol(g_handle_ibverbs, IbvEventTypeStr, "ibv_event_type_str");
    // ECE APIs were introduced in symbol version IBVERBS_1.10.
    // Load them optionally so that running against an older
    // libibverbs keeps RDMA working (ECE simply stays disabled)
    // instead of failing the whole initialization.
    LoadSymbolOptional(g_handle_ibverbs, IbvQueryEce, "ibv_query_ece");
    LoadSymbolOptional(g_handle_ibverbs, IbvSetEce, "ibv_set_ece");

    return 0;
}

static inline void ExitWithError() {
    GlobalRelease(); 
    exit(1);
}

/**
 * @brief Open the RDMA device specified by FLAGS_rdma_device or the first
 * available device if FLAGS_rdma_device is empty. Also, number of available
 * devices are written to `*num_available_devices`
 *
 * @param num_total Total number returned by ibv_open_devices
 * @param num_available_devices Location to write num available
 * @return ibv_context* nullptr if no device available or device_name not match
 */
static ibv_context* OpenDevice(int num_total, int* num_available_devices) {
    *num_available_devices = 0;
    ibv_context* ret_context = nullptr;
    for (int i = 0; i < num_total; ++i) {
        std::unique_ptr<ibv_context, IbvContextDeleter> context{
            IbvOpenDevice(g_devices[i]), IbvContextDeleter()};
        const char* dev_name = IbvGetDeviceName(g_devices[i]);
        if (!context) {
            PLOG(ERROR) << "Fail to open rdma device " << dev_name;
            continue;
        }
        ibv_port_attr attr;
        errno = IbvQueryPort(context.get(), uint8_t(FLAGS_rdma_port), &attr);
        if (errno != 0) {
            PLOG(WARNING) << "Fail to query port " << FLAGS_rdma_port << " on "
                          << dev_name;
            continue;
        }
        if (attr.state != IBV_PORT_ACTIVE) {
            LOG(WARNING) << "Device " << dev_name << " port not active";
            continue;
        }

        ++*num_available_devices;
        if (ret_context) {
            continue;
        }
        if (!FLAGS_rdma_device.empty()) {
            // Use provided device_name
            if (FLAGS_rdma_device == dev_name) {
                ret_context = context.release();
                g_gid_tbl_len = attr.gid_tbl_len;
                g_lid = attr.lid;
                g_active_mtu = attr.active_mtu;
            } else {
                LOG(INFO) << "Device name not match: " << context->device->name
                          << " vs " << FLAGS_rdma_device;
            }
        } else {
            // Fallback to first available device
            ret_context = context.release();
            g_gid_tbl_len = attr.gid_tbl_len;
            g_lid = attr.lid;
            g_active_mtu = attr.active_mtu;
        }
    }
    return ret_context;
}

static void GlobalRdmaInitializeOrDieImpl() {
    if (BAIDU_UNLIKELY(g_skip_rdma_init)) {
        // Just for UT
        return;
    }

    if (ReadRdmaDynamicLib() < 0) { 
        LOG(ERROR) << "Fail to load rdma dynamic lib";
        ExitWithError();
    }

    // ibv_fork_init is very important. If we don't call this API,
    // we may get some very, very strange problems if the program
    // calls fork().
    if (IbvForkInit()) {
        PLOG(ERROR) << "Fail to ibv_fork_init";
        ExitWithError();
    }

    int num = 0;
    g_devices = IbvGetDeviceList(&num);
    if (num == 0) {
        LOG(ERROR) << "Fail to find rdma device";
        ExitWithError();
    }

    // Find the first active port
    g_port_num = FLAGS_rdma_port;
    int available_devices;
    g_context = OpenDevice(num, &available_devices);

    if (!g_context) {
        LOG(ERROR) << "Fail to find available RDMA device " << FLAGS_rdma_device;
        ExitWithError();
    }
    if (available_devices > 1 && FLAGS_rdma_device.size() == 0) {
        LOG(INFO) << "This server has more than one available RDMA device. Only "
                  << "the first one (" << g_context->device->name
                  << ") will be used. If you want to use other device, please "
                  << "specify it with --rdma_device.";
    } else {
        LOG(INFO) << "RDMA device: " << g_context->device->name;
    }
    LOG(INFO) << "RDMA LID: " << g_lid;
    LOG(INFO) << "RDMA Active MTU: " << g_active_mtu;
    if (!FindRdmaGid(g_context)) {
        LOG(ERROR) << "Fail to find available RDMA GID";
        ExitWithError();
    } else {
        LOG(INFO) << "RDMA GID Index: " << (int)g_gid_index;
    }

    // Create protection domain
    g_pd = IbvAllocPd(g_context);
    if (!g_pd) {
        PLOG(ERROR) << "Fail to allocate protection domain";
        ExitWithError();
    }

    auto user_mrs = new butil::FlatMap<void*, ibv_mr*>();
    if (user_mrs->init(65536) < 0) {
        PLOG(WARNING) << "Fail to initialize g_user_mrs";
        delete user_mrs;
        ExitWithError();
    }
    {
        BAIDU_SCOPED_LOCK(g_user_mrs_lock);
        g_user_mrs = user_mrs;
    }
    g_mrs = new std::vector<ibv_mr*>;

    ibv_device_attr attr;
    if (IbvQueryDevice(g_context, &attr) != 0) {
        PLOG(ERROR) << "Fail to get the device information";
        ExitWithError();
    }
    // Too large sge consumes too much memory for QP
    if (FLAGS_rdma_max_sge > 0) {
        g_max_sge = attr.max_sge < FLAGS_rdma_max_sge ?
                    attr.max_sge : FLAGS_rdma_max_sge;
    } else {
        g_max_sge = attr.max_sge;
    }
    g_vendor_id = attr.vendor_id;
    g_srq_available = ValidateSrqOptions() && ValidateSrqDevice(attr);
    if (FLAGS_rdma_connect_srq && FLAGS_rdma_use_polling) {
        LOG(WARNING) << "rdma_connect_srq is enabled in polling mode. "
                        "Outgoing RDMA connections will request a dedicated RQ.";
    }

    // Initialize RDMA memory pool (block_pool)
    butil::SetDefaultBlockSize(GetRdmaBlockSize());
    if (!InitBlockPool(RegisterPoolRegion<false>, butil::IOBuf::RdmaAccess::LOCAL_ONLY)) {
        PLOG(ERROR) << "Fail to initialize RDMA memory pool";
        ExitWithError();
    }

    if (RdmaEndpoint::GlobalInitialize() < 0) {
        PLOG(ERROR) << "Fail to initialize RDMA endpoint";
        ExitWithError();
    }

    atexit(GlobalRelease);

    SocketOptions opt;
    opt.fd = g_context->async_fd;
    butil::make_close_on_exec(opt.fd);
    if (butil::make_non_blocking(opt.fd) < 0) {
        PLOG(WARNING) << "Fail to set async_fd to nonblocking";
        ExitWithError();
    }
    opt.on_edge_triggered_events = OnRdmaAsyncEvent;
    if (Socket::Create(opt, &g_async_socket) < 0) {
        LOG(WARNING) << "Fail to create socket to get async event of RDMA";
        ExitWithError();
    }

    g_mem_alloc = butil::iobuf::blockmem_allocate;
    g_mem_dealloc = butil::iobuf::blockmem_deallocate;
    butil::iobuf::blockmem_allocate = BlockAllocate;
    butil::iobuf::blockmem_deallocate = BlockDeallocate;
    butil::iobuf::create_appender_block = CreateAppenderBlock<false>;
    g_rdma_available.store(true, butil::memory_order_release);
}

static pthread_once_t initialize_rdma_once = PTHREAD_ONCE_INIT;

void GlobalRdmaInitializeOrDie() {
    if (pthread_once(&initialize_rdma_once,
                     GlobalRdmaInitializeOrDieImpl) != 0) {
        LOG(FATAL) << "Fail to pthread_once GlobalRdmaInitializeOrDie";
        exit(1);
    }
}

static butil::IOBuf::MemoryRegistration RegisterUserMemory(
        void* buf, size_t len, RegistrationKind kind, int* error) {
    if (buf == nullptr || len == 0 || len - 1 > UINTPTR_MAX - reinterpret_cast<uintptr_t>(buf)) {
        *error = errno = EINVAL;
        return {};
    }
    // Reserve the base before registering. A duplicate (including a pending
    // deregistration) must never create a second MR that needs rolling back.
    {
        BAIDU_SCOPED_LOCK(g_user_mrs_lock);
        if (!IsRdmaAvailable() || g_user_mrs == nullptr) {
            *error = errno = ENODEV;
            return {};
        }
        if (g_user_mrs->seek(buf) != nullptr) {
            *error = errno = EEXIST;
            return {};
        }
        if (g_user_mrs->insert(buf, nullptr) == nullptr) {
            *error = errno = ENOMEM;
            return {};
        }
    }
    int access = IBV_ACCESS_LOCAL_WRITE;
    if (kind == RegistrationKind::REMOTE_READ) {
        access |= IBV_ACCESS_REMOTE_READ;
    }
    errno = 0;
    ibv_mr* mr = IbvRegMr(g_pd, buf, len, access | IBV_ACCESS_RELAXED_ORDERING);
    if (mr == nullptr) {
        const int first_error = errno;
        LOG(WARNING) << "Retrying memory registration without relaxed ordering: "
                     << (first_error != 0 ? berror(first_error) : "provider did not set errno");
        errno = 0;
        mr = IbvRegMr(g_pd, buf, len, access);
        if (mr == nullptr) {
            int saved_errno = errno != 0 ? errno : EIO;
            LOG(ERROR) << "Fail to register memory: " << berror(saved_errno);
            // Only a failed rollback can leave the legacy caller owning a new MR.
            if (kind == RegistrationKind::LEGACY_LOCAL && saved_errno == EBUSY) {
                saved_errno = EAGAIN;
            }
            BAIDU_SCOPED_LOCK(g_user_mrs_lock);
            g_user_mrs->erase(buf);
            *error = errno = saved_errno;
            return {};
        }
    }
    // The legacy 2-arg API uses 0 as its error sentinel (and meta=0/GetLKey()=0
    // mean unregistered), so it cannot represent a valid zero lkey.
    if (kind == RegistrationKind::LEGACY_LOCAL && mr->lkey == 0) {
        const int rc = FinishDeregisterMemory(buf, mr, /*restore_on_error=*/true);
        *error = errno = rc == 0 ? EINVAL : EBUSY;
        return {};
    }
    BAIDU_SCOPED_LOCK(g_user_mrs_lock);
    *g_user_mrs->seek(buf) = mr;
    *error = 0;
    return {mr->lkey, kind == RegistrationKind::REMOTE_READ ? mr->rkey : 0};
}

uint32_t RegisterMemoryForRdma(void* buf, size_t len) {
    int error;
    return RegisterUserMemory(buf, len, RegistrationKind::LEGACY_LOCAL, &error).lkey;
}

int RegisterLocalMemoryForRdma(void* buf, size_t len, uint32_t* lkey) {
    if (lkey == nullptr) {
        errno = EINVAL;
        return EINVAL;
    }
    int error = 0;
    butil::IOBuf::MemoryRegistration keys =
        RegisterUserMemory(buf, len, RegistrationKind::LOCAL, &error);
    if (error == 0) {
        *lkey = keys.lkey;
    }
    return error;
}

butil::IOBuf::MemoryRegistration RegisterMemoryForRdma(void* buf, size_t len, int* error) {
    if (error == nullptr) {
        errno = EINVAL;
        return {};
    }
    return RegisterUserMemory(buf, len, RegistrationKind::REMOTE_READ, error);
}

static int ClaimRegisteredMemory(void* buf, ibv_mr** mr_out) {
    BAIDU_SCOPED_LOCK(g_user_mrs_lock);
    if (g_user_mrs == nullptr) {
        return ENODEV;
    }
    ibv_mr** entry = g_user_mrs->seek(buf);
    if (entry == nullptr) {
        return ENOENT;
    }
    if (*entry == nullptr) {
        return EBUSY;
    }
    *mr_out = *entry;
    *entry = nullptr;
    return 0;
}

static int FinishDeregisterMemory(void* buf, ibv_mr* mr, bool restore_on_error) {
    errno = 0;
    int rc = IbvDeregMr(mr);
    // The reservation keeps the map alive until we erase it. Look the entry
    // up again because other registrations may have resized the map.
    if (rc == 0) {
        BAIDU_SCOPED_LOCK(g_user_mrs_lock);
        g_user_mrs->erase(buf);
        return 0;
    }
    int error = rc > 0 ? rc : (errno != 0 ? errno : EIO);
    if (restore_on_error) {
        BAIDU_SCOPED_LOCK(g_user_mrs_lock);
        *g_user_mrs->seek(buf) = mr;
    }
    errno = error;
    PLOG(ERROR) << "Failed to deregister RDMA memory at " << buf
                << (restore_on_error ? "; retaining MR for retry"
                                     : "; keeping virtual address pinned");
    return error;
}

int TryDeregisterMemoryForRdma(void* buf) {
    ibv_mr* mr = nullptr;
    int err = ClaimRegisteredMemory(buf, &mr);
    if (err != 0) {
        return err;
    }
    return FinishDeregisterMemory(buf, mr, /*restore_on_error=*/true);
}

void DeregisterMemoryForRdma(void* buf) {
    TryDeregisterMemoryForRdma(buf);
}

namespace {

struct AsyncReclaimTask {
    void* base{nullptr};
    ibv_mr* mr{nullptr};
    std::function<void(void*)> free_memory;

    static void* Run(void* arg) {
        std::unique_ptr<AsyncReclaimTask> task(static_cast<AsyncReclaimTask*>(arg));
        if (FinishDeregisterMemory(task->base, task->mr, /*restore_on_error=*/false) == 0) {
            if (task->free_memory) {
                task->free_memory(task->base);
            }
        } else {
            // Pin free_memory's captured owner while the MR remains registered.
            ANNOTATE_LEAKING_OBJECT_PTR(task.get());
            (void)task.release();
        }
        return nullptr;
    }
};

}  // namespace

void ReleaseRegisteredMemory(void* base, std::function<void(void*)> free_memory) {
    ibv_mr* mr = nullptr;
    int err = ClaimRegisteredMemory(base, &mr);
    if (err != 0) {
        if (err == EBUSY && free_memory) {
            // A prior deregistration is still pending or failed; keep any owner
            // captured by free_memory alive while the MR stays pinned.
            auto* pinned = new std::function<void(void*)>(std::move(free_memory));
            ANNOTATE_LEAKING_OBJECT_PTR(pinned);
        }
        // GlobalRelease retains the registry while any MR is outstanding.
        // ENODEV and ENOENT both mean the base is unknown or already reclaimed.
        return;
    }
    auto task = new AsyncReclaimTask{base, mr, std::move(free_memory)};
    if (!IsRdmaAvailable()) {
        AsyncReclaimTask::Run(task);
        return;
    }
    bthread_t tid;
    if (bthread_start_background(&tid, nullptr, AsyncReclaimTask::Run, task) == 0) {
        return;
    }
    // The caller may be polling a CQ. Even on scheduling failure, avoid
    // running a potentially blocking verbs operation on that worker.
    pthread_t thread;
    int rc = pthread_create(&thread, nullptr, AsyncReclaimTask::Run, task);
    if (rc == 0) {
        pthread_detach(thread);
        return;
    }
    LOG(ERROR) << "Cannot schedule RDMA deregistration at " << base
               << ", keeping memory pinned: " << berror(rc);
    ANNOTATE_LEAKING_OBJECT_PTR(task);
}

void ReclaimRegisteredAppenderBlock(void* base) {
    ReleaseRegisteredMemory(base, ::free);
}

int GetRdmaMaxSge() {
    return g_max_sge;
}

uint32_t GetRdmaVendorId() {
    return g_vendor_id;
}

int GetRdmaCompVector() {
    if (!g_context || g_context->num_comp_vectors <= 0) {
        return 0;
    }
    return g_comp_vector_index.fetch_add(1, butil::memory_order_relaxed) %
        g_context->num_comp_vectors;
}

ibv_context* GetRdmaContext() {
    return g_context;
}

ibv_pd* GetRdmaPd() {
    return g_pd;
}

uint32_t GetLKey(void* buf) {
    BAIDU_SCOPED_LOCK(g_user_mrs_lock);
    if (g_user_mrs == nullptr) {
        return 0;
    }
    ibv_mr** entry = g_user_mrs->seek(buf);
    if (entry != nullptr && *entry != nullptr) {
        return (*entry)->lkey;
    }
    return 0;
}

ibv_gid GetRdmaGid() {
    return g_gid;
}

uint16_t GetRdmaLid() {
    return g_lid;
}

uint32_t GetRdmaActiveMtu() {
    return g_active_mtu;
}

uint8_t GetRdmaGidIndex() {
    return g_gid_index;
}

uint8_t GetRdmaPortNum() {
    return g_port_num;
}

bool IsRdmaAvailable() {
    return g_rdma_available.load(butil::memory_order_acquire);
}

bool IsSrqAvailable() {
    // Hardware-free handshake tests set the startup flags per test case.
    return BAIDU_UNLIKELY(g_skip_rdma_init) ? ValidateSrqOptions() : g_srq_available;
}

void GlobalDisableRdma() {
    if (g_rdma_available.exchange(false, butil::memory_order_acquire)) {
        LOG(FATAL) << "RDMA is disabled due to some unrecoverable problem";
    }
}

bool SupportedByRdma(std::string protocol) {
    if (protocol.compare("baidu_std") == 0) {
        return true;
    }
#if BRPC_WITH_FLATBUFFERS
    if (protocol.compare("fb_rpc") == 0) {
        return true;
    }
#endif // BRPC_WITH_FLATBUFFERS
    return false;
}

bool InitPollingModeWithTag(bthread_tag_t tag,
                            std::function<void(void)> callback,
                            std::function<void(void)> init_fn,
                            std::function<void(void)> release_fn) {
    if (RdmaEndpoint::PollingModeInitialize(tag, callback, init_fn,
                                            release_fn) == 0) {
        return true;
    }
    return false;
}

void ReleasePollingModeWithTag(bthread_tag_t tag) {
    RdmaEndpoint::PollingModeRelease(tag);
}

}  // namespace rdma
}  // namespace brpc

#else

#include <stdlib.h>
#include "butil/logging.h"

namespace brpc {
namespace rdma {
void GlobalRdmaInitializeOrDie() {
    LOG(ERROR) << "brpc is not compiled with rdma. To enable it, please refer to "
               << "https://github.com/apache/brpc/blob/master/docs/en/rdma.md";
    exit(1);
}
}
}

#endif  // if BRPC_WITH_RDMA
