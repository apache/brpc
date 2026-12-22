// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to You under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <gtest/gtest.h>

// GoogleTest 1.11 and earlier expose flags without getter/setter macros.
#ifndef GTEST_FLAG_GET
#define GTEST_FLAG_GET(name) ::testing::GTEST_FLAG(name)
#define GTEST_FLAG_SET(name, value) (::testing::GTEST_FLAG(name) = (value))
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <gflags/gflags.h>
#include <string>
#include <thread>
#include "butil/macros.h"
#include "butil/process_util.h"
#include "butil/sys_byteorder.h"
#include "brpc/socket.h"

#if BRPC_WITH_UBRING
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <functional>
#include <unistd.h>
#include <vector>
#include "bthread/bthread.h"
#include "bthread/countdown_event.h"
#include "bthread/unstable.h"
#include "brpc/acceptor.h"
#include "brpc/adapter_transport.h"
#include "brpc/channel.h"
#include "brpc/controller.h"
#include "brpc/input_message_base.h"
#include "brpc/input_messenger.h"
#include "brpc/policy/baidu_rpc_meta.pb.h"
#include "brpc/policy/baidu_rpc_protocol.h"
#include "brpc/policy/transport_handshake_protocol.h"
#include "brpc/server.h"
#include "brpc/ubshm_transport.h"
#include "butil/fd_guard.h"
#include "butil/memory/scope_guard.h"
#include "butil/scoped_lock.h"
#include "butil/time.h"
#include "echo.pb.h"
#include "brpc/ubshm/common/common.h"
#include "brpc/handshake/ubshm_handshake.h"
#include "brpc/ubshm/ub_endpoint.h"
#include "brpc/ubshm/shm/shm_def.h"
#include "brpc/ubshm/shm/shm_ipc.h"
#include "brpc/ubshm/shm/shm_mgr.h"
#include "brpc/ubshm/shm/shm_ubs.h"
#include "brpc/ubshm/ubs_mem/ubs_mem_def.h"
#include "brpc/ubshm/ub_ring_manager.h"
#include "brpc/ubshm/ub_ring.h"
#include "brpc/ubshm/ub_helper.h"
#include "brpc/ubshm/timer/timer_mgr.h"
#include "brpc/ubshm/ubr_msg.h"
#include "brpc/ubshm/ubr_msg_v2.h"
#include "brpc/ubshm_transport.h"

DECLARE_int32(task_group_ntags);

namespace brpc {
namespace ubring {
DECLARE_int32(ub_disconnect_timeout_s);
DECLARE_int32(ub_connect_timeout_s);
DECLARE_int32(ub_hb_timer_interval_s);
DECLARE_int32(ub_event_queue_timer_interval_us);
DECLARE_int32(ub_flying_io_timeout_s);
DECLARE_int32(ub_poller_num);
DECLARE_int32(ubr_max_managed_num);

extern ShmList* g_shm_list;
extern int (*ubsmem_finalize)();
extern int (*ubsmem_shmem_allocate)(const char*, const char*, size_t, mode_t, uint64_t);
extern int (*ubsmem_shmem_lookup)(const char*, ubsmem_shmem_info_t*);
extern int (*ubsmem_shmem_map)(void*, size_t, int, int, const char*, off_t, void**);
extern bool g_skip_ub_init;
extern decltype(&bthread_start_background) StartPollingThread;
extern int (*ubsmem_shmem_deallocate)(const char*);
extern int (*ubsmem_shmem_unmap)(void*, size_t);
}  // namespace ubring
}  // namespace brpc

namespace {
TEST(IpcV2LayoutTest, fixed_layout) {
    using brpc::ubring::IpcV2Slot;

    EXPECT_EQ(4096u, sizeof(IpcV2Slot));
    EXPECT_EQ(64u, alignof(IpcV2Slot));
    EXPECT_EQ(16u, offsetof(IpcV2Slot, payload));
    EXPECT_EQ(4080u, sizeof(((IpcV2Slot*)nullptr)->payload));
    EXPECT_EQ(0, brpc::ubring::UBR_DATA_FORMAT_NONE);
    EXPECT_EQ(1, brpc::ubring::UBR_DATA_FORMAT_LEGACY_64);
    EXPECT_EQ(2, brpc::ubring::UBR_DATA_FORMAT_IPC_V2);
}

TEST(IpcV2RingTest, fixed_writev_readv_boundaries_and_wrap) {
    using namespace brpc::ubring;
    IpcV2Slot slots[4] = {};
    uint32_t tail = 0;
    uint32_t write_pos = 0;
    uint32_t read_pos = 0;
    uint32_t read_offset = 0;
    IpcV2TxView tx(slots, &tail, 4, &write_pos);
    IpcV2RxView rx(slots, &tail, 4, &read_pos, &read_offset);
    EXPECT_EQ(IPC_V2_SLOT_UNINITIALIZED,
              __atomic_load_n(&slots[0].header.state, __ATOMIC_ACQUIRE));
    ASSERT_TRUE(IpcV2RxView::InitializeShared(slots, &tail, 4));
    EXPECT_EQ(3u, __atomic_load_n(&tail, __ATOMIC_ACQUIRE));

    std::string source(IpcV2Slot::PAYLOAD_SIZE + 19, '\0');
    for (size_t i = 0; i < source.size(); ++i) {
        source[i] = static_cast<char>((i * 29 + 7) & 0xff);
    }
    struct iovec write_iov[4] = {
        {nullptr, 0},
        {&source[0], 7},
        {&source[7], IpcV2Slot::PAYLOAD_SIZE - 3},
        {&source[IpcV2Slot::PAYLOAD_SIZE + 4], 15},
    };
    size_t written = 99;
    ASSERT_EQ(IPC_V2_RING_OK, tx.TryWritev(write_iov, 4, written));
    EXPECT_EQ(source.size(), written);
    EXPECT_EQ(2u, write_pos);
    EXPECT_EQ(IpcV2Slot::PAYLOAD_SIZE, slots[0].header.payload_len);
    EXPECT_EQ(0u, slots[0].header.flags);
    EXPECT_EQ(19u, slots[1].header.payload_len);
    EXPECT_EQ(static_cast<uint32_t>(IPC_V2_SLOT_EOF), slots[1].header.flags);

    std::string output(source.size(), '?');
    struct iovec first_read = {&output[0], 31};
    size_t read = 99;
    bool batch_end = true;
    ASSERT_EQ(IPC_V2_RING_OK, rx.TryReadv(&first_read, 1, read, batch_end));
    EXPECT_EQ(31u, read);
    EXPECT_FALSE(batch_end);
    EXPECT_EQ(0u, read_pos);
    EXPECT_EQ(31u, read_offset);
    EXPECT_EQ(3u, __atomic_load_n(&tail, __ATOMIC_ACQUIRE));
    struct iovec remaining_iov[4] = {
        {nullptr, 0},
        {&output[31], 5},
        {&output[36], IpcV2Slot::PAYLOAD_SIZE - 20},
        {&output[IpcV2Slot::PAYLOAD_SIZE + 16], 3},
    };
    ASSERT_EQ(IPC_V2_RING_OK, rx.TryReadv(remaining_iov, 4, read, batch_end));
    EXPECT_EQ(source.size() - 31, read);
    EXPECT_TRUE(batch_end);
    EXPECT_EQ(source, output);
    EXPECT_EQ(2u, read_pos);
    EXPECT_EQ(0u, read_offset);
    EXPECT_EQ(1u, __atomic_load_n(&tail, __ATOMIC_ACQUIRE));

    std::string oversized(IpcV2Slot::PAYLOAD_SIZE * 4, 'x');
    struct iovec oversized_iov = {&oversized[0], oversized.size()};
    EXPECT_EQ(IPC_V2_RING_TOO_LARGE,
              tx.TryWritev(&oversized_iov, 1, written));
    EXPECT_EQ(0u, written);

    char values[4] = {'a', 'b', 'c', 'd'};
    for (int i = 0; i < 3; ++i) {
        struct iovec item = {&values[i], 1};
        ASSERT_EQ(IPC_V2_RING_OK, tx.TryWritev(&item, 1, written));
    }
    struct iovec fourth = {&values[3], 1};
    EXPECT_EQ(IPC_V2_RING_RETRY, tx.TryWritev(&fourth, 1, written));
    EXPECT_EQ(0u, written);
    char result[4] = {};
    struct iovec one = {&result[0], 1};
    ASSERT_EQ(IPC_V2_RING_OK, rx.TryReadv(&one, 1, read, batch_end));
    ASSERT_TRUE(batch_end);
    ASSERT_EQ(IPC_V2_RING_OK, tx.TryWritev(&fourth, 1, written));
    for (int i = 1; i < 4; ++i) {
        struct iovec destination = {&result[i], 1};
        ASSERT_EQ(IPC_V2_RING_OK,
                  rx.TryReadv(&destination, 1, read, batch_end));
        ASSERT_TRUE(batch_end);
    }
    EXPECT_EQ(0, memcmp(values, result, sizeof(values)));
}

TEST(IpcV2RingTest, rejects_invalid_iovec_without_publication) {
    using namespace brpc::ubring;
    IpcV2Slot slots[2] = {};
    uint32_t tail = 0;
    uint32_t write_pos = 0;
    uint32_t read_pos = 0;
    uint32_t read_offset = 0;
    IpcV2TxView tx(slots, &tail, 2, &write_pos);
    IpcV2RxView rx(slots, &tail, 2, &read_pos, &read_offset);
    size_t bytes = 99;
    bool batch_end = true;
    char value = 'x';
    struct iovec one_byte = {&value, 1};
    EXPECT_EQ(IPC_V2_RING_INVALID, tx.TryWritev(&one_byte, 1, bytes));
    EXPECT_EQ(IPC_V2_RING_INVALID,
              rx.TryReadv(&one_byte, 1, bytes, batch_end));
    ASSERT_TRUE(IpcV2RxView::InitializeShared(slots, &tail, 2));
    EXPECT_EQ(IPC_V2_RING_INVALID, tx.TryWritev(nullptr, 1, bytes));
    EXPECT_EQ(IPC_V2_RING_INVALID, tx.TryWritev(nullptr, -1, bytes));
    EXPECT_EQ(IPC_V2_RING_INVALID,
              rx.TryReadv(nullptr, 1, bytes, batch_end));
    struct iovec null_data = {nullptr, 1};
    EXPECT_EQ(IPC_V2_RING_INVALID, tx.TryWritev(&null_data, 1, bytes));
    EXPECT_EQ(IPC_V2_RING_OK, tx.TryWritev(nullptr, 0, bytes));
    EXPECT_EQ(0u, bytes);
    EXPECT_EQ(IPC_V2_RING_OK, rx.TryReadv(nullptr, 0, bytes, batch_end));
    EXPECT_EQ(0u, bytes);
    EXPECT_FALSE(batch_end);
    EXPECT_EQ(IPC_V2_SLOT_EMPTY,
              __atomic_load_n(&slots[0].header.state, __ATOMIC_ACQUIRE));
}

TEST(IpcV2RingTest, concurrent_writev_readv) {
    using namespace brpc::ubring;
    IpcV2Slot slots[8] = {};
    uint32_t tail = 0;
    uint32_t write_pos = 0;
    uint32_t read_pos = 0;
    uint32_t read_offset = 0;
    ASSERT_TRUE(IpcV2RxView::InitializeShared(slots, &tail, 8));
    IpcV2TxView tx(slots, &tail, 8, &write_pos);
    IpcV2RxView rx(slots, &tail, 8, &read_pos, &read_offset);
    const uint32_t rounds = 200;
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::seconds(10);
    std::atomic<bool> stop(false);
    std::string producer_error;
    std::string consumer_error;
    const auto message_size = [](uint32_t sequence) {
        return 1 + (sequence * 53) % (IpcV2Slot::PAYLOAD_SIZE * 2);
    };
    const auto fill = [](uint32_t sequence, char* data, size_t length) {
        for (size_t i = 0; i < length; ++i) {
            data[i] = static_cast<char>((sequence * 11 + i * 37) & 0xff);
        }
    };
    std::thread producer([&] {
        std::string input(IpcV2Slot::PAYLOAD_SIZE * 2, '\0');
        for (uint32_t sequence = 0; sequence < rounds; ++sequence) {
            const size_t length = message_size(sequence);
            fill(sequence, &input[0], length);
            const size_t first = length < 3 ? length : 3;
            struct iovec parts[3] = {
                {&input[0], first},
                {nullptr, 0},
                {&input[first], length - first},
            };
            for (;;) {
                size_t written = 0;
                const IpcV2RingResult result = tx.TryWritev(parts, 3, written);
                if (result == IPC_V2_RING_OK && written == length) {
                    break;
                }
                if (result != IPC_V2_RING_RETRY ||
                    stop.load(std::memory_order_relaxed) ||
                    std::chrono::steady_clock::now() >= deadline) {
                    producer_error = "valid writev failed or timed out";
                    stop.store(true, std::memory_order_relaxed);
                    return;
                }
                std::this_thread::yield();
            }
        }
    });

    std::string output(IpcV2Slot::PAYLOAD_SIZE * 2, '\0');
    std::string expected(IpcV2Slot::PAYLOAD_SIZE * 2, '\0');
    for (uint32_t sequence = 0; sequence < rounds; ++sequence) {
        const size_t length = message_size(sequence);
        fill(sequence, &expected[0], length);
        size_t received = 0;
        bool ended = false;
        while (!ended && !stop.load(std::memory_order_relaxed)) {
            const size_t chunk = std::min(size_t(113), length - received);
            struct iovec destination = {&output[received], chunk};
            size_t read = 0;
            const IpcV2RingResult result =
                rx.TryReadv(&destination, 1, read, ended);
            if (result == IPC_V2_RING_RETRY) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    consumer_error = "consumer timed out";
                    break;
                }
                std::this_thread::yield();
                continue;
            }
            if (result != IPC_V2_RING_OK || read == 0 || read > chunk) {
                consumer_error = "valid readv failed";
                break;
            }
            received += read;
        }
        if (!consumer_error.empty() || stop.load(std::memory_order_relaxed)) {
            break;
        }
        if (received != length ||
            memcmp(output.data(), expected.data(), length) != 0) {
            consumer_error = "batch length, order or content mismatch";
            break;
        }
    }
    stop.store(true, std::memory_order_relaxed);
    producer.join();
    EXPECT_TRUE(producer_error.empty()) << producer_error;
    EXPECT_TRUE(consumer_error.empty()) << consumer_error;
}

TEST(IpcV2QueueMappingTest, reuses_existing_tail_and_preserves_neighbors) {
    using namespace brpc::ubring;
    struct alignas(64) QueueStorage {
        IpcV2Slot slots[2];
        uint8_t trailing[31];
    } storage;
    memset(&storage, 0xa5, sizeof(storage));
    UbrDataStatusQMsg status = {};
    status.tail = 99;
    status.timeout = 12345;
    status.heart_beat = 7;

    IpcV2QueueView queue;
    ASSERT_TRUE(InitializeIpcV2ReceiveQueue(
        reinterpret_cast<uint8_t*>(storage.slots), sizeof(storage),
        &status.tail, queue));
    EXPECT_EQ(storage.slots, queue.slots);
    EXPECT_EQ(&status.tail, queue.tail);
    EXPECT_EQ(2u, queue.capacity);
    EXPECT_EQ(1u, __atomic_load_n(&status.tail, __ATOMIC_ACQUIRE));
    EXPECT_EQ(12345u, status.timeout);
    EXPECT_EQ(7u, status.heart_beat);
    EXPECT_EQ(IPC_V2_SLOT_EMPTY,
              __atomic_load_n(&storage.slots[0].header.state,
                              __ATOMIC_ACQUIRE));
    EXPECT_EQ(IPC_V2_SLOT_EMPTY,
              __atomic_load_n(&storage.slots[1].header.state,
                              __ATOMIC_ACQUIRE));
    const uint8_t* trailing = reinterpret_cast<const uint8_t*>(&storage) +
        sizeof(storage.slots);
    for (size_t i = 0; i < sizeof(storage) - sizeof(storage.slots); ++i) {
        EXPECT_EQ(0xa5, trailing[i]);
    }
}

TEST(IpcV2QueueMappingTest, rejects_invalid_layout_without_modification) {
    using namespace brpc::ubring;
    IpcV2Slot slots[2] = {};
    uint32_t tail = 77;
    IpcV2QueueView queue;
    EXPECT_FALSE(MapIpcV2Queue(nullptr, sizeof(slots), &tail, queue));
    EXPECT_FALSE(MapIpcV2Queue(
        reinterpret_cast<uint8_t*>(slots), sizeof(IpcV2Slot), &tail, queue));
    EXPECT_FALSE(MapIpcV2Queue(
        reinterpret_cast<uint8_t*>(slots) + 1, sizeof(slots) - 1,
        &tail, queue));
    alignas(uint32_t) uint8_t tail_storage[sizeof(uint32_t) + 1] = {};
    EXPECT_FALSE(MapIpcV2Queue(
        reinterpret_cast<uint8_t*>(slots), sizeof(slots),
        reinterpret_cast<uint32_t*>(tail_storage + 1), queue));
    EXPECT_EQ(nullptr, queue.slots);
    EXPECT_EQ(nullptr, queue.tail);
    EXPECT_EQ(0u, queue.capacity);
    EXPECT_EQ(77u, tail);
}

TEST(IpcV2FormatPreparationTest, prepares_layout_without_activation) {
    using namespace brpc::ubring;
    IpcV2Slot local_slots[2] = {};
    IpcV2Slot remote_slots[3] = {};
    UbrDataStatusQMsg local_status = {};
    UbrDataStatusQMsg remote_status = {};
    local_status.tail = 91;
    local_status.timeout = 111;
    local_status.heart_beat = 3;
    remote_status.tail = 92;
    remote_status.timeout = 222;
    remote_status.heart_beat = 4;
    UbrTrx trx = {};
    trx.ubr_tx.remote_data_q.addr =
        reinterpret_cast<uint8_t*>(remote_slots);
    trx.ubr_tx.remote_data_q.len = sizeof(remote_slots);
    trx.ubr_tx.local_data_status_q.addr =
        reinterpret_cast<uint8_t*>(&local_status);
    trx.ubr_rx.local_data_q.addr = reinterpret_cast<uint8_t*>(local_slots);
    trx.ubr_rx.local_data_q.len = sizeof(local_slots);
    trx.ubr_rx.remote_data_status_q.addr =
        reinterpret_cast<uint8_t*>(&remote_status);

    UBRing ring;
    ring.SetTrxForTest(&trx);
    ASSERT_EQ(0, ring.UbrPrepareIpcV2Format());
    EXPECT_EQ(UBR_DATA_FORMAT_IPC_V2, ring.data_format());
    EXPECT_EQ(3u, trx.ubr_tx.capacity);
    EXPECT_EQ(0u, trx.ubr_tx.write_pos.load());
    EXPECT_EQ(2u, trx.ubr_rx.capacity);
    EXPECT_EQ(0u, trx.ubr_rx.read_pos);
    EXPECT_EQ(0u, trx.ubr_rx.ipc_v2_read_offset);
    EXPECT_EQ(UBR_STATE_NONE, trx.ubr_tx.trx_state.load());
    EXPECT_EQ(UBR_STATE_NONE, trx.ubr_rx.trx_state.load());
    EXPECT_FALSE(trx.close_timer);
    EXPECT_FALSE(trx.heartbeat_timer);
    EXPECT_EQ(91u, local_status.tail);
    EXPECT_EQ(1u, __atomic_load_n(&remote_status.tail, __ATOMIC_ACQUIRE));
    EXPECT_EQ(111u, local_status.timeout);
    EXPECT_EQ(3u, local_status.heart_beat);
    EXPECT_EQ(222u, remote_status.timeout);
    EXPECT_EQ(4u, remote_status.heart_beat);
    EXPECT_EQ(IPC_V2_SLOT_EMPTY,
              __atomic_load_n(&local_slots[0].header.state,
                              __ATOMIC_ACQUIRE));
    EXPECT_EQ(IPC_V2_SLOT_UNINITIALIZED,
              __atomic_load_n(&remote_slots[0].header.state,
                              __ATOMIC_ACQUIRE));
    EXPECT_EQ(-1, ring.UbrPrepareIpcV2Format());
}

TEST(IpcV2FormatPreparationTest, failure_keeps_connection_unselected) {
    using namespace brpc::ubring;
    alignas(64) uint8_t local_storage[sizeof(IpcV2Slot) * 2 + 1] = {};
    IpcV2Slot remote_slots[2] = {};
    UbrDataStatusQMsg local_status = {};
    UbrDataStatusQMsg remote_status = {};
    local_status.tail = 71;
    remote_status.tail = 72;
    UbrTrx trx = {};
    trx.ubr_tx.remote_data_q.addr =
        reinterpret_cast<uint8_t*>(remote_slots);
    trx.ubr_tx.remote_data_q.len = sizeof(remote_slots);
    trx.ubr_tx.local_data_status_q.addr =
        reinterpret_cast<uint8_t*>(&local_status);
    trx.ubr_rx.local_data_q.addr = local_storage + 1;
    trx.ubr_rx.local_data_q.len = sizeof(local_storage) - 1;
    trx.ubr_rx.remote_data_status_q.addr =
        reinterpret_cast<uint8_t*>(&remote_status);

    UBRing ring;
    ring.SetTrxForTest(&trx);
    EXPECT_EQ(-1, ring.UbrPrepareIpcV2Format());
    EXPECT_EQ(UBR_DATA_FORMAT_NONE, ring.data_format());
    EXPECT_EQ(0u, trx.ubr_tx.capacity);
    EXPECT_EQ(0u, trx.ubr_rx.capacity);
    EXPECT_EQ(71u, local_status.tail);
    EXPECT_EQ(72u, remote_status.tail);
}

struct IpcV2UbrTestContext {
    IpcV2UbrTestContext() {
        memset(local_slots, 0, sizeof(local_slots));
        memset(remote_slots, 0, sizeof(remote_slots));
        memset(&local_status, 0, sizeof(local_status));
        memset(&remote_status, 0, sizeof(remote_status));
        memset(&local_rx_event, 0, sizeof(local_rx_event));
        memset(&local_tx_event, 0, sizeof(local_tx_event));
        memset(&remote_rx_event, 0, sizeof(remote_rx_event));
        trx.local_shm.addr = reinterpret_cast<uint8_t*>(local_slots);
        trx.ubr_tx.remote_data_q.addr =
            reinterpret_cast<uint8_t*>(remote_slots);
        trx.ubr_tx.remote_data_q.len = sizeof(remote_slots);
        trx.ubr_tx.local_data_status_q.addr =
            reinterpret_cast<uint8_t*>(&local_status);
        trx.ubr_tx.local_tx_event_q.addr =
            reinterpret_cast<uint8_t*>(&local_tx_event);
        trx.ubr_tx.remote_rx_event_q.addr =
            reinterpret_cast<uint8_t*>(&remote_rx_event);
        trx.ubr_rx.local_data_q.addr =
            reinterpret_cast<uint8_t*>(local_slots);
        trx.ubr_rx.local_data_q.len = sizeof(local_slots);
        trx.ubr_rx.remote_data_status_q.addr =
            reinterpret_cast<uint8_t*>(&remote_status);
        trx.ubr_rx.local_rx_event_q.addr =
            reinterpret_cast<uint8_t*>(&local_rx_event);
        ring.SetTrxForTest(&trx);
    }

    bool PrepareAndConnect() {
        if (ring.UbrPrepareIpcV2Format() != 0 ||
            !brpc::ubring::IpcV2RxView::InitializeShared(
                remote_slots, &local_status.tail, CAPACITY)) {
            return false;
        }
        trx.ubr_tx.trx_state = brpc::ubring::UBR_STATE_CONNECTED;
        trx.ubr_rx.trx_state = brpc::ubring::UBR_STATE_CONNECTED;
        return true;
    }

    enum { CAPACITY = 4 };
    brpc::ubring::IpcV2Slot local_slots[CAPACITY];
    brpc::ubring::IpcV2Slot remote_slots[CAPACITY];
    brpc::ubring::UbrDataStatusQMsg local_status;
    brpc::ubring::UbrDataStatusQMsg remote_status;
    brpc::ubring::UbrEventQMsg local_rx_event;
    brpc::ubring::UbrEventQMsg local_tx_event;
    brpc::ubring::UbrEventQMsg remote_rx_event;
    brpc::ubring::UbrTrx trx{};
    brpc::ubring::UBRing ring;
};

TEST(IpcV2UbrDispatchTest, writev_readv_and_notifications) {
    using namespace brpc::ubring;
    IpcV2UbrTestContext context;
    ASSERT_TRUE(context.PrepareAndConnect());
    EXPECT_EQ(UBRING_OK, context.ring.IsUbrTrxWriteable(EPOLLET));
    EXPECT_EQ(MPA_MUXER_NOT_READY, context.ring.IsUbrTrxWriteable(EPOLLET));
    EXPECT_EQ(UBRING_OK, context.ring.IsUbrTrxWriteable(0));

    std::string source(IpcV2Slot::PAYLOAD_SIZE + 19, '\0');
    for (size_t i = 0; i < source.size(); ++i) {
        source[i] = static_cast<char>((i * 13 + 5) & 0xff);
    }
    struct iovec source_iov[2] = {
        {&source[0], 17},
        {&source[17], source.size() - 17},
    };
    ASSERT_EQ(static_cast<ssize_t>(source.size()),
              context.ring.UbrTrxWritev(source_iov, 2));
    EXPECT_EQ(1u, context.trx.ubr_tx.out_io_id);
    EXPECT_EQ(1u, context.remote_rx_event.io_id);
    EXPECT_EQ(MPA_MUXER_NOT_READY, context.ring.IsUbrTrxWriteable(EPOLLET));

    uint32_t peer_read_pos = 0;
    uint32_t peer_read_offset = 0;
    IpcV2RxView peer_rx(
        context.remote_slots, &context.local_status.tail,
        IpcV2UbrTestContext::CAPACITY, &peer_read_pos, &peer_read_offset);
    std::string peer_output(source.size(), '?');
    struct iovec peer_destination = {&peer_output[0], peer_output.size()};
    size_t peer_read = 0;
    bool peer_batch_end = false;
    ASSERT_EQ(IPC_V2_RING_OK,
              peer_rx.TryReadv(&peer_destination, 1, peer_read,
                               peer_batch_end));
    EXPECT_TRUE(peer_batch_end);
    EXPECT_EQ(source, peer_output);
    EXPECT_EQ(UBRING_OK, context.ring.IsUbrTrxWriteable(EPOLLET));

    char empty_value = 0;
    struct iovec empty_destination = {&empty_value, 1};
    errno = 0;
    EXPECT_EQ(-1, context.ring.UbrTrxReadv(&empty_destination, 1));
    EXPECT_EQ(EAGAIN, errno);
    EXPECT_EQ(MPA_MUXER_NOT_READY, context.ring.IsUbrTrxReadable(0));

    uint32_t peer_write_pos = 0;
    IpcV2TxView peer_tx(
        context.local_slots, &context.remote_status.tail,
        IpcV2UbrTestContext::CAPACITY, &peer_write_pos);
    size_t peer_written = 0;
    ASSERT_EQ(IPC_V2_RING_OK,
              peer_tx.TryWritev(source_iov, 2, peer_written));
    context.local_rx_event.io_id = 1;
    EXPECT_EQ(UBRING_OK, context.ring.IsUbrTrxReadable(0));

    std::string output(source.size(), '?');
    struct iovec first = {&output[0], 31};
    ASSERT_EQ(31, context.ring.UbrTrxReadv(&first, 1));
    EXPECT_EQ(0u, context.trx.ubr_rx.read_pos);
    EXPECT_EQ(31u, context.trx.ubr_rx.ipc_v2_read_offset);
    struct iovec remaining = {&output[31], output.size() - 31};
    ASSERT_EQ(static_cast<ssize_t>(output.size() - 31),
              context.ring.UbrTrxReadv(&remaining, 1));
    EXPECT_EQ(2u, context.trx.ubr_rx.read_pos);
    EXPECT_EQ(0u, context.trx.ubr_rx.ipc_v2_read_offset);
    EXPECT_EQ(source, output);
}

TEST(IpcV2UbrDispatchTest, backpressure_and_error_mapping) {
    using namespace brpc::ubring;
    IpcV2UbrTestContext context;
    ASSERT_TRUE(context.PrepareAndConnect());
    char values[4] = {'a', 'b', 'c', 'd'};
    for (int i = 0; i < 3; ++i) {
        struct iovec source = {&values[i], 1};
        ASSERT_EQ(1, context.ring.UbrTrxWritev(&source, 1));
    }
    const uint64_t notified_io_id = context.remote_rx_event.io_id;
    struct iovec fourth = {&values[3], 1};
    EXPECT_EQ(UBRING_RETRY, context.ring.UbrTrxWritev(&fourth, 1));
    EXPECT_EQ(notified_io_id, context.remote_rx_event.io_id);
    EXPECT_EQ(MPA_MUXER_NOT_READY,
              context.ring.IsUbrTrxWriteable(0));

    std::string oversized(
        IpcV2Slot::PAYLOAD_SIZE * IpcV2UbrTestContext::CAPACITY, 'x');
    struct iovec too_large = {&oversized[0], oversized.size()};
    errno = 0;
    EXPECT_EQ(-1, context.ring.UbrTrxWritev(&too_large, 1));
    EXPECT_EQ(EMSGSIZE, errno);
    EXPECT_EQ(notified_io_id, context.remote_rx_event.io_id);

    context.local_slots[0].header.payload_len =
        IpcV2Slot::PAYLOAD_SIZE + 1;
    context.local_slots[0].header.flags = IPC_V2_SLOT_EOF;
    context.local_slots[0].header.reserved = 0;
    __atomic_store_n(&context.local_slots[0].header.state,
                     IPC_V2_SLOT_READY, __ATOMIC_RELEASE);
    char destination = 0;
    struct iovec invalid = {&destination, 1};
    EXPECT_EQ(UBRING_OK, context.ring.IsUbrTrxReadable(0));
    errno = 0;
    EXPECT_EQ(-1, context.ring.UbrTrxReadv(&invalid, 1));
    EXPECT_EQ(EBADMSG, errno);

    context.trx.data_format = UBR_DATA_FORMAT_NONE;
    errno = 0;
    EXPECT_EQ(UBRING_ERR, context.ring.UbrTrxWritev(&fourth, 1));
    EXPECT_EQ(EPROTONOSUPPORT, errno);
}

TEST(IpcV2UbrDispatchTest, rejects_uninitialized_remote_ring) {
    using namespace brpc::ubring;
    IpcV2UbrTestContext context;
    ASSERT_EQ(0, context.ring.UbrPrepareIpcV2Format());
    context.trx.ubr_tx.trx_state = UBR_STATE_CONNECTED;
    context.trx.ubr_rx.trx_state = UBR_STATE_CONNECTED;

    EXPECT_EQ(UBRING_ERR, context.ring.IsUbrTrxWriteable(0));
    char value = 'x';
    struct iovec source = {&value, 1};
    errno = 0;
    EXPECT_EQ(-1, context.ring.UbrTrxWritev(&source, 1));
    EXPECT_EQ(EBADMSG, errno);
    EXPECT_EQ(0u, context.trx.ubr_tx.out_io_id);
    EXPECT_EQ(0u, context.remote_rx_event.io_id);
}

constexpr size_t UB_HELLO_PAYLOAD_SIZE = 64 - 2;
}  // namespace

class HelloMessageTest : public ::testing::Test {
protected:
    brpc::ubring::HelloMessage msg{64, 2, 1, 4 * 1024 * 1024, {0}};
    char buffer[UB_HELLO_PAYLOAD_SIZE]{};
};

TEST(HelloFormatExtensionTest, wire_encoding_and_format_selection) {
    using namespace brpc::ubring;
    const struct { uint16_t length; uint16_t format; } cases[] = {
        {4, UBR_DATA_FORMAT_LEGACY_64}, {4, UBR_DATA_FORMAT_IPC_V2},
        {4, UBR_DATA_FORMAT_NONE}, {4, 0x1234}, {0x0102, 0x0304},
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(c.format);
        HelloFormatExtension extension = {c.length, c.format};
        char wire[4];
        extension.Serialize(wire);
        const unsigned char expected[] = {
            static_cast<unsigned char>(c.length >> 8),
            static_cast<unsigned char>(c.length),
            static_cast<unsigned char>(c.format >> 8),
            static_cast<unsigned char>(c.format)};
        EXPECT_EQ(0, memcmp(expected, wire, sizeof(wire)));
        HelloFormatExtension decoded{};
        decoded.Deserialize(expected);
        EXPECT_EQ(c.length, decoded.extension_len);
        EXPECT_EQ(c.format, decoded.format_id);
    }
    EXPECT_EQ(UBR_DATA_FORMAT_IPC_V2, PreferredDataFormatForShmType(SHM_TYPE_IPC));
    EXPECT_EQ(UBR_DATA_FORMAT_LEGACY_64, PreferredDataFormatForShmType(SHM_TYPE_UBS));
    EXPECT_EQ(UBR_DATA_FORMAT_NONE, PreferredDataFormatForShmType(SHM_TYPE_UB));
    EXPECT_EQ(UBR_DATA_FORMAT_NONE, PreferredDataFormatForShmType(SHM_TYPE_UNSUPPORT));
    for (uint16_t local : {0, 1, 2, 0x1234}) {
        for (uint16_t remote : {0, 1, 2, 0x1234}) {
            SCOPED_TRACE(::testing::Message() << local << "/" << remote);
            const auto expected = local == remote && (local == 1 || local == 2)
                ? static_cast<UbrDataFormat>(local) : UBR_DATA_FORMAT_NONE;
            EXPECT_EQ(expected, SelectDataFormat(
                static_cast<UbrDataFormat>(local), remote));
        }
    }
}

TEST(UBShmHandshakeAdapterTest, extension_negotiation) {
    using namespace brpc::ubring;
    for (auto format : {UBR_DATA_FORMAT_LEGACY_64, UBR_DATA_FORMAT_IPC_V2}) {
        SCOPED_TRACE(format);
        UBShmHandshakeAdapter protocol(format);
        std::string payload;
        ASSERT_EQ(brpc::handshake::STEP_OK, protocol.BuildExtension(true, &payload));
        const char wire[] = {0, 4, 0, static_cast<char>(format)};
        EXPECT_EQ(std::string(wire, sizeof(wire)), payload);
        EXPECT_EQ(brpc::handshake::STEP_OK, protocol.ParseExtension(payload));
        for (char peer : {char(0), char(3 - format)}) {
            payload[3] = peer;
            EXPECT_EQ(brpc::handshake::STEP_FALLBACK, protocol.ParseExtension(payload));
        }
        EXPECT_EQ(brpc::handshake::STEP_ERROR,
                  protocol.ParseExtension(std::string(3, '\0')));
        EXPECT_EQ(brpc::handshake::STEP_FALLBACK,
                  protocol.ParseExtension(std::string("\0\3\0\2", 4)));
        EXPECT_EQ(brpc::handshake::STEP_FALLBACK,
                  protocol.ParseExtension(std::string("\0\4\x12\x34", 4)));
        ASSERT_EQ(brpc::handshake::STEP_OK, protocol.BuildExtension(false, &payload));
        EXPECT_EQ(std::string("\0\4\0\0", 4), payload);
    }
}

TEST_F(HelloMessageTest, serialize_deserialize_roundtrip) {
    const uint64_t lengths[] = {4 * 1024 * 1024, 0xFFFFFFFFFFFFFFFFULL};
    for (uint64_t len : lengths) {
        SCOPED_TRACE(len);
        msg.len = len;
        memcpy(msg.shm_name, "UBRING_test_C", 14);
        msg.Serialize(buffer);
        brpc::ubring::HelloMessage decoded{};
        decoded.Deserialize(buffer);
        EXPECT_EQ(msg.msg_len, decoded.msg_len);
        EXPECT_EQ(msg.hello_ver, decoded.hello_ver);
        EXPECT_EQ(msg.impl_ver, decoded.impl_ver);
        EXPECT_EQ(msg.len, decoded.len);
        EXPECT_EQ(0, memcmp(msg.shm_name, decoded.shm_name, SHM_MAX_NAME_BUFF_LEN));
    }
}

TEST_F(HelloMessageTest, serialize_uses_network_byte_order) {
    msg.msg_len = 0x0102;
    msg.hello_ver = 0x0304;
    msg.impl_ver = 0x0506;
    msg.len = 0x0102030405060708ULL;
    memset(msg.shm_name, 0, SHM_MAX_NAME_BUFF_LEN);

    msg.Serialize(&buffer[0]);

    const unsigned char expected[] = {
        1, 2, 3, 4, 5, 6, 1, 2, 3, 4, 5, 6, 7, 8};
    EXPECT_EQ(0, memcmp(expected, buffer, sizeof(expected)));
}

TEST_F(HelloMessageTest, full_shm_name) {
    // A full wire name is terminated before use by the SHM mapping functions.
    memset(msg.shm_name, 'A', SHM_MAX_NAME_BUFF_LEN);
    msg.len = 0;
    msg.Serialize(&buffer[0]);

    brpc::ubring::HelloMessage decoded;
    memset(&decoded, 0, sizeof(decoded));
    decoded.Deserialize(&buffer[0]);

    EXPECT_EQ('\0', decoded.shm_name[SHM_MAX_NAME_BUFF_LEN - 1]);
    EXPECT_EQ(static_cast<size_t>(SHM_MAX_NAME_BUFF_LEN - 1),
              strnlen(decoded.shm_name, SHM_MAX_NAME_BUFF_LEN));
    EXPECT_EQ(0, memcmp(msg.shm_name, decoded.shm_name,
                        SHM_MAX_NAME_BUFF_LEN - 1));
}

TEST(ServerHandshakeTest, rejects_overlong_peer_shm_name) {
    // Deserialize limits a full wire name to SHM_MAX_NAME_BUFF_LEN - 1 bytes.
    // Appending the server suffix must make the server reject UB setup rather
    // than allocate a shared-memory object using a truncated name.
    const std::string peer_name(SHM_MAX_NAME_BUFF_LEN - 1, 'A');
    char server_name[SHM_MAX_NAME_BUFF_LEN] = {};
    EXPECT_FALSE(brpc::ubring::BuildServerShmName(peer_name.c_str(),
                                                  server_name));

    EXPECT_TRUE(brpc::ubring::BuildServerShmName("UBRING_test",
                                                 server_name));
    EXPECT_STREQ("UBRING_test_S", server_name);
}

TEST_F(HelloMessageTest, toString_contains_fields) {
    memcpy(msg.shm_name, "UBRING_test", 12);

    std::string s = msg.toString();
    EXPECT_NE(std::string::npos, s.find("msg_len=64"));
    EXPECT_NE(std::string::npos, s.find("hello_ver=2"));
    EXPECT_NE(std::string::npos, s.find("impl_ver=1"));
    EXPECT_NE(std::string::npos, s.find("UBRING_test"));
}

TEST(UBShmHandshakeAdapterTest, codec_uses_v3_wire_format) {
    brpc::ubring::UBShmHandshakeAdapter adapter;
    char shm_name[SHM_MAX_NAME_BUFF_LEN] = {0};
    memcpy(shm_name, "UBRING_test_C", 14);

    std::string payload;
    ASSERT_EQ(brpc::handshake::STEP_OK,
              adapter.BuildHello(true, 4 * 1024 * 1024,
                                 shm_name, &payload));
    brpc::ubring::HelloMessage decoded{};
    ASSERT_EQ(brpc::handshake::STEP_OK,
              adapter.ParseHello(payload, &decoded));
    EXPECT_EQ(64, decoded.msg_len);
    EXPECT_EQ(3, decoded.hello_ver);
    EXPECT_EQ(1, decoded.impl_ver);
    EXPECT_EQ(4 * 1024 * 1024, decoded.len);
    EXPECT_EQ(0, memcmp(shm_name, decoded.shm_name,
                        SHM_MAX_NAME_BUFF_LEN));

    std::string frame;
    ASSERT_EQ(brpc::handshake::FRAME_OK,
              brpc::handshake::FrameCodec::Encode(
                  adapter.HelloFrameSpec(), payload, &frame));
    ASSERT_EQ(64, frame.size());
    EXPECT_EQ("UB", frame.substr(0, 2));
}

TEST(UBShmHandshakeAdapterTest, short_name_is_zero_padded) {
    brpc::ubring::UBShmHandshakeAdapter adapter;
    char short_name[SHM_MAX_NAME_BUFF_LEN];
    memset(short_name, 0x5a, sizeof(short_name));
    short_name[0] = 'x';
    short_name[1] = '\0';

    std::string payload;
    ASSERT_EQ(brpc::handshake::STEP_OK,
              adapter.BuildHello(true, 4096, short_name, &payload));

    brpc::ubring::HelloMessage decoded{};
    ASSERT_EQ(brpc::handshake::STEP_OK,
              adapter.ParseHello(payload, &decoded));
    EXPECT_EQ('x', decoded.shm_name[0]);
    for (size_t i = 1; i < SHM_MAX_NAME_BUFF_LEN; ++i) {
        EXPECT_EQ('\0', decoded.shm_name[i]) << "index=" << i;
    }
}

TEST(UBShmHandshakeAdapterTest, client_hello_advertises_allocated_shm_name) {
    brpc::ubring::SHM local_shm{};
    local_shm.len = 4096;
    strcpy(local_shm.name, "UBRING_127.0.0.1:8000_C");
    brpc::ubring::UBShmHandshakeAdapter adapter;
    adapter.ConfigureClientHello(local_shm);
    std::string payload;
    ASSERT_EQ(brpc::handshake::STEP_OK, adapter.BuildHello(true, &payload));
    brpc::ubring::HelloMessage decoded{};
    ASSERT_EQ(brpc::handshake::STEP_OK, adapter.ParseHello(payload, &decoded));
    EXPECT_EQ(local_shm.len, decoded.len);
    EXPECT_STREQ(local_shm.name, decoded.shm_name);
}

TEST(UBShmHandshakeAdapterTest, rejects_unterminated_remote_name) {
    brpc::ubring::HelloMessage message{};
    message.msg_len = 64;
    message.hello_ver = 3;
    message.impl_ver = 1;
    message.len = 4096;
    memset(message.shm_name, 'A', SHM_MAX_NAME_BUFF_LEN);

    std::string payload(UB_HELLO_PAYLOAD_SIZE, '\0');
    message.Serialize(&payload[0]);

    brpc::ubring::UBShmHandshakeAdapter adapter;
    brpc::ubring::HelloMessage decoded{};
    errno = 0;
    EXPECT_EQ(brpc::handshake::STEP_ERROR,
              adapter.ParseHello(payload, &decoded));
    EXPECT_EQ(EPROTO, errno);
}

TEST(UBShmHandshakeAdapterTest, accepts_name_terminated_at_wire_boundary) {
    brpc::ubring::HelloMessage message{};
    message.msg_len = 64;
    message.hello_ver = 3;
    message.impl_ver = 1;
    message.len = 4096;
    memset(message.shm_name, 'A', SHM_MAX_NAME_BUFF_LEN - 1);
    std::string payload(UB_HELLO_PAYLOAD_SIZE, '\0');
    message.Serialize(&payload[0]);

    brpc::ubring::UBShmHandshakeAdapter adapter;
    brpc::ubring::HelloMessage decoded{};
    ASSERT_EQ(brpc::handshake::STEP_OK,
              adapter.ParseHello(payload, &decoded));
    EXPECT_EQ(static_cast<size_t>(SHM_MAX_NAME_BUFF_LEN - 1),
              strlen(decoded.shm_name));
    EXPECT_EQ(0, memcmp(message.shm_name, decoded.shm_name,
                        SHM_MAX_NAME_BUFF_LEN));
}

TEST(UBShmHandshakeAdapterTest, disabled_hello_requests_tcp_fallback) {
    brpc::ubring::UBShmHandshakeAdapter adapter;
    std::string payload;
    ASSERT_EQ(brpc::handshake::STEP_OK,
              adapter.BuildHello(false, 0, nullptr, &payload));
    brpc::ubring::HelloMessage decoded{};
    EXPECT_EQ(brpc::handshake::STEP_FALLBACK,
              adapter.ParseHello(payload, &decoded));
    EXPECT_EQ(64, decoded.msg_len);
}

TEST(UBRingConfigurationTest, time_flags_include_units_and_expected_defaults) {
    struct TimeFlagExpectation {
        const char* name;
        const char* suffix;
        const char* unit;
        const char* default_value;
    };
    const TimeFlagExpectation expected_flags[] = {
        {"ub_disconnect_timeout_s", "_s", "seconds", "5"},
        {"ub_connect_timeout_s", "_s", "seconds", "1"},
        {"ub_hb_timer_interval_s", "_s", "seconds", "5"},
        {"ub_event_queue_timer_interval_us", "_us", "microseconds", "100"},
        {"ub_flying_io_timeout_s", "_s", "seconds", "5"},
    };

    for (const auto& expected : expected_flags) {
        GFLAGS_NAMESPACE::CommandLineFlagInfo info;
        ASSERT_TRUE(GFLAGS_NAMESPACE::GetCommandLineFlagInfo(
            expected.name, &info)) << expected.name;
        const std::string flag_name(expected.name);
        const std::string suffix(expected.suffix);
        ASSERT_GE(flag_name.size(), suffix.size());
        EXPECT_EQ(flag_name.size() - suffix.size(), flag_name.rfind(suffix));
        EXPECT_NE(std::string::npos, info.description.find(expected.unit));
        EXPECT_EQ(std::string(expected.default_value), info.default_value);
    }

    EXPECT_EQ(5, brpc::ubring::FLAGS_ub_disconnect_timeout_s);
    EXPECT_EQ(1, brpc::ubring::FLAGS_ub_connect_timeout_s);
    EXPECT_EQ(5, brpc::ubring::FLAGS_ub_hb_timer_interval_s);
    EXPECT_EQ(100, brpc::ubring::FLAGS_ub_event_queue_timer_interval_us);
    EXPECT_EQ(5, brpc::ubring::FLAGS_ub_flying_io_timeout_s);
    EXPECT_EQ(100U * USEC_TO_NSEC,
              static_cast<uint32_t>(
                  brpc::ubring::FLAGS_ub_event_queue_timer_interval_us) *
                  USEC_TO_NSEC);
}

TEST(UBRingConfigurationTest, cleanup_delay_requires_positive_seconds) {
    const int saved = brpc::ubring::FLAGS_ub_flying_io_timeout_s;
    BRPC_SCOPE_EXIT { brpc::ubring::FLAGS_ub_flying_io_timeout_s = saved; };
    for (const char* value : {"0", "-1"}) {
        EXPECT_TRUE(GFLAGS_NAMESPACE::SetCommandLineOption(
            "ub_flying_io_timeout_s", value).empty());
        EXPECT_EQ(saved, brpc::ubring::FLAGS_ub_flying_io_timeout_s);
    }
    EXPECT_FALSE(GFLAGS_NAMESPACE::SetCommandLineOption(
        "ub_flying_io_timeout_s", "1").empty());
}

// The ubsm SDK is not available in unit tests, so the object-size query and
// map entry points are injected here. This covers the check that runs before
// mapping in both the remote-map and local-mmap paths.
namespace {
const size_t kUbsDeclaredLen = 8 * 1024 * 1024;
const size_t kUbsActualLen = 4 * 1024 * 1024;
size_t g_ubs_map_calls = 0;
size_t g_ubs_mapped_len = 0;

int UbsLookupActualSize(const char*, ubsmem_shmem_info_t* info) {
    info->size = kUbsDeclaredLen;
    return UBSM_OK;
}

int UbsLookupUndersized(const char*, ubsmem_shmem_info_t* info) {
    info->size = kUbsActualLen;
    return UBSM_OK;
}

int UbsLookupError(const char*, ubsmem_shmem_info_t*) {
    return UBSM_ERR_NOT_FOUND;
}

int UbsMapRecording(void*, size_t length, int, int, const char*, off_t, void** local_ptr) {
    ++g_ubs_map_calls;
    g_ubs_mapped_len = length;
    *local_ptr = reinterpret_cast<void*>(0x1);
    return UBSM_OK;
}

void ResetUbsMapFake() {
    g_ubs_map_calls = 0;
    g_ubs_mapped_len = 0;
}

brpc::ubring::SHM NewUbsShm() {
    brpc::ubring::SHM shm = {nullptr, kUbsDeclaredLen, 0, {0}, 0};
    strcpy(shm.name, "/brpc_ubs_size");
    return shm;
}
}  // namespace

TEST(UbsShmSizeValidationTest, declared_length_must_not_exceed_actual_size) {
    brpc::ubring::SHM shm = NewUbsShm();
    EXPECT_EQ(SHM_ERR, brpc::ubring::CheckUbsShmSize(&shm, kUbsActualLen));
    EXPECT_EQ(0, brpc::ubring::CheckUbsShmSize(&shm, shm.len));
    EXPECT_EQ(0, brpc::ubring::CheckUbsShmSize(&shm, shm.len + SHM_ALLOC_UNIT_SIZE));
}

TEST(UbsShmSizeValidationTest, rejects_undersized_object_before_mapping) {
    const brpc::ubring::UbsShmMapOps ops = {UbsLookupUndersized, UbsMapRecording};
    ResetUbsMapFake();

    brpc::ubring::SHM remote_shm = NewUbsShm();
    EXPECT_EQ(SHM_ERR, brpc::ubring::UbsShmRemoteMallocWithOps(&remote_shm, &ops));
    EXPECT_EQ(nullptr, remote_shm.addr);

    brpc::ubring::SHM local_shm = NewUbsShm();
    EXPECT_EQ(SHM_ERR, brpc::ubring::UbsShmLocalMmapWithOps(&local_shm, PROT_READ, &ops));
    EXPECT_EQ(nullptr, local_shm.addr);
    EXPECT_EQ(0u, g_ubs_map_calls);
}

TEST(UbsShmSizeValidationTest, rejects_unavailable_or_failed_size_query) {
    ResetUbsMapFake();
    brpc::ubring::UbsShmMapOps ops = {nullptr, UbsMapRecording};
    brpc::ubring::SHM remote_shm = NewUbsShm();
    EXPECT_EQ(SHM_ERR, brpc::ubring::UbsShmRemoteMallocWithOps(&remote_shm, &ops));
    EXPECT_EQ(nullptr, remote_shm.addr);

    ops.lookup = UbsLookupError;
    brpc::ubring::SHM local_shm = NewUbsShm();
    EXPECT_EQ(SHM_ERR, brpc::ubring::UbsShmLocalMmapWithOps(&local_shm, PROT_READ, &ops));
    EXPECT_EQ(nullptr, local_shm.addr);
    EXPECT_EQ(0u, g_ubs_map_calls);
}

TEST(UbsShmSizeValidationTest, maps_after_size_check) {
    const brpc::ubring::UbsShmMapOps ops = {UbsLookupActualSize, UbsMapRecording};
    ResetUbsMapFake();

    brpc::ubring::SHM remote_shm = NewUbsShm();
    EXPECT_EQ(0, brpc::ubring::UbsShmRemoteMallocWithOps(&remote_shm, &ops));
    EXPECT_NE(nullptr, remote_shm.addr);

    brpc::ubring::SHM local_shm = NewUbsShm();
    EXPECT_EQ(0, brpc::ubring::UbsShmLocalMmapWithOps(&local_shm, PROT_READ, &ops));
    EXPECT_NE(nullptr, local_shm.addr);
    EXPECT_EQ(2u, g_ubs_map_calls);
    EXPECT_EQ(kUbsDeclaredLen, g_ubs_mapped_len);
}

// Newly created segments must not be accessible to other users of the host.
// The UBS backend allocates through the external ubsm SDK, which is not
// available in unit tests, so only the constant it passes to
// ubsmem_shmem_allocate is checked here. Both backends therefore require the
// peers of a segment to run as the same user (see docs/en/ubring.md).
TEST(UBRingShmModeTest, segment_mode_is_owner_only) {
    EXPECT_EQ(0600, SHM_SEGMENT_MODE);
    EXPECT_EQ(SHM_SEGMENT_MODE, SHM_IPC_MODE);
}

namespace {
// Only set in the child process spawned by the test below, which needs a fresh
// single-threaded process to change its umask.
const char kUmaskChildEnv[] = "BRPC_UBRING_UMASK_CHILD";

std::string NewSegmentName() {
    static std::atomic<uint32_t> name_sequence(0);
    return "/brpc_mode_" + std::to_string(getpid()) + "_" +
        std::to_string(name_sequence.fetch_add(1, std::memory_order_relaxed));
}
}  // namespace

// Re-run in a fresh process with umask 0 by
// segment_mode_is_checked_under_umask_zero; a plain run checks the ambient
// umask of the test process.
TEST(UBRingShmModeTest, creates_owner_only_segment) {
    if (getenv(kUmaskChildEnv) != nullptr) {
        umask(0);
    }
    const std::string name = NewSegmentName();
    brpc::ubring::SHM shm = {nullptr, 4 * 1024 * 1024, 0, {0}, 0};
    ASSERT_LT(name.size(), sizeof(shm.name));
    memcpy(shm.name, name.c_str(), name.size() + 1);
    ASSERT_EQ(0, brpc::ubring::IpcShmLocalMalloc(&shm));
    ASSERT_NE(nullptr, shm.addr);

    const int fd = shm_open(shm.name, O_RDONLY, 0);
    ASSERT_GE(fd, 0);
    struct stat st;
    ASSERT_EQ(0, fstat(fd, &st));
    close(fd);
    EXPECT_EQ(mode_t(0600), st.st_mode & 0777);
    EXPECT_EQ(0, brpc::ubring::IpcShmLocalFree(&shm));
}

TEST(UBRingShmModeTest, segment_mode_is_checked_under_umask_zero) {
    // A permissive umask must not widen the mode of a new segment. umask is
    // process-wide and brpc tests run with background threads, so the check
    // runs in its own process: the child is exec'd right after fork() so that
    // no non-async-signal-safe code runs in a child of a multithreaded process.
    char exe[PATH_MAX + 1];
    const ssize_t exe_len = butil::GetProcessAbsolutePath(exe, sizeof(exe) - 1);
    ASSERT_GT(exe_len, 0);
    exe[exe_len] = '\0';
    std::string filter =
        "--gtest_filter=UBRingShmModeTest.creates_owner_only_segment";
    char* const child_argv[] = {exe, const_cast<char*>(filter.c_str()), nullptr};
    ASSERT_EQ(0, setenv(kUmaskChildEnv, "1", 1));
    const pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        execv(exe, child_argv);
        _exit(1);
    }
    unsetenv(kUmaskChildEnv);
    int status = 0;
    ASSERT_EQ(pid, waitpid(pid, &status, 0));
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(0, WEXITSTATUS(status));
}

TEST(UBRingShmModeTest, ipc_segment_mode_and_peer_mapping) {
    const std::string name = NewSegmentName();
    brpc::ubring::SHM local_shm = {nullptr, 4 * 1024 * 1024, 0, {0}, 0};
    ASSERT_LT(name.size(), sizeof(local_shm.name));
    memcpy(local_shm.name, name.c_str(), name.size() + 1);
    ASSERT_EQ(0, brpc::ubring::IpcShmLocalMalloc(&local_shm));
    ASSERT_NE(nullptr, local_shm.addr);

    const int fd = shm_open(local_shm.name, O_RDONLY, 0);
    ASSERT_GE(fd, 0);
    struct stat st;
    ASSERT_EQ(0, fstat(fd, &st));
    close(fd);
    EXPECT_EQ(mode_t(0600), st.st_mode & 0777);

    // The legitimate peer, running as the same user, still maps it.
    brpc::ubring::SHM remote_shm = {nullptr, local_shm.len, 0, {0}, 0};
    memcpy(remote_shm.name, local_shm.name, sizeof(remote_shm.name));
    EXPECT_EQ(0, brpc::ubring::IpcShmRemoteMalloc(&remote_shm));
    EXPECT_NE(nullptr, remote_shm.addr);
    EXPECT_EQ(0, brpc::ubring::IpcShmRemoteFree(&remote_shm));
    EXPECT_EQ(0, brpc::ubring::IpcShmLocalFree(&local_shm));
}

namespace brpc {
namespace ubring {
class UBShmEndpointTest : public ::testing::Test {
protected:
    void SetUp() override {
        _saved_skip = g_skip_ub_init;
        g_skip_ub_init = false;
        GlobalUBInitializeOrDie();
        ShmMgrInit();
        UBRingManager::UbrMgrInit();
        UBShmEndpoint::GlobalInitialize();

        brpc::SocketOptions options;
        ASSERT_EQ(0, brpc::Socket::Create(options, &_socket_id));
        brpc::SocketUniquePtr s;
        ASSERT_EQ(0, brpc::Socket::Address(_socket_id, &s));
        _socket = s.get();
        _ep = new UBShmEndpoint(_socket);
    }

    void TearDown() override {
        delete _ep;
        brpc::SocketUniquePtr s;
        if (brpc::Socket::Address(_socket_id, &s) == 0) {
            s->SetFailed();
        }
        UBShmEndpoint::GlobalRelease();
        UBRingManager::UbrMgrFini();
        ShmMgrFini();
        g_skip_ub_init = _saved_skip;
    }

    brpc::SocketId _socket_id = brpc::INVALID_SOCKET_ID;
    brpc::Socket* _socket = nullptr;
    UBShmEndpoint* _ep = nullptr;
    bool _saved_skip = false;
};

class UBShmEndpointOneTrxTest : public UBShmEndpointTest {
protected:
    void SetUp() override {
        FLAGS_ubr_max_managed_num = 1;
        UBShmEndpointTest::SetUp();
    }

private:
    GFLAGS_NAMESPACE::FlagSaver _flag_saver;
};

// The teardown of a UBRing is asynchronous when a poller is still using it, so
// a test that owns the only trx must wait for it before it allocates again or
// finishes.
bool WaitForTrxRelease() {
    for (int i = 0; i < 5000; ++i) {
        UbrTrx* trx = nullptr;
        if (UBRingManager::AcquireUbrTrxFromMgr(&trx) == 0) {
            UBRingManager::ReleaseUbrTrxFromMgr(trx);
            return true;
        }
        bthread_usleep(1000);
    }
    return false;
}

// A trx slot that is free means the ring that owned it was closed. Unlike
// WaitForTrxRelease() this does not wait, which lets a test check that a ring
// was already closed when a call returned.
bool TrxIsFree() {
    UbrTrx* trx = nullptr;
    if (UBRingManager::AcquireUbrTrxFromMgr(&trx) != 0) {
        return false;
    }
    UBRingManager::ReleaseUbrTrxFromMgr(trx);
    return true;
}

// Returns the endpoint of a Socket created in SOCKET_MODE_UBRING. The Socket
// keeps the endpoint alive.
UBShmEndpoint* EndpointOf(Socket* s) {
    return UBShmTransport::Get(s)->GetUBShmEp();
}

// The name of a test becomes the IPC shared memory object, so it must be unique
// in the system: two test processes must not use the same one.
std::string UniqueShmName(const char* prefix) {
    static std::atomic<uint32_t> sequence(0);
    return std::string("UBRING_") + prefix + "_" + std::to_string(getpid()) +
        "_" + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
}

// A gate between the poller and the thread that releases an endpoint: while it
// is active the poller stops after it borrowed the ring, so that the endpoint
// can be released while the poller is using it.
struct PollerGate {
    butil::atomic<bool> active{false};
    butil::atomic<bool> holding{false};
    butil::atomic<bool> may_continue{false};
};

PollerGate g_poller_gate;

// Bounded, so that a wrong teardown order fails the test instead of hanging it.
const int kGateTimeoutMs = 500;

void WaitInPoller(UBShmEndpoint*) {
    if (!g_poller_gate.active.load(butil::memory_order_seq_cst)) {
        return;
    }
    g_poller_gate.holding.store(true, butil::memory_order_seq_cst);
    for (int i = 0;
         i < kGateTimeoutMs &&
         !g_poller_gate.may_continue.load(butil::memory_order_seq_cst); ++i) {
        bthread_usleep(1000);
    }
}

// Holds the ring of an endpoint until the endpoint is released, like a poller
// or a sender does.
struct RingUser {
    UBShmEndpoint* ep{nullptr};
    butil::atomic<bool> acquired{false};
    butil::atomic<bool> closed{false};
    butil::atomic<bool> released{false};
    butil::atomic<int> writable{INT_MIN};
    // Set when the transaction of the ring was released while this user still
    // held the ring, i.e. the teardown did not wait for it.
    butil::atomic<bool> trx_freed_while_held{false};
};

void HoldRing(RingUser* user) {
    UBRing* ring = nullptr;
    if (!user->ep->AcquireRing(&ring)) {
        // Tell the test thread that this user will not hold the ring, so that
        // it does not wait for it for ever.
        user->acquired.store(true);
        return;
    }
    user->acquired.store(true);
    // Wait until the endpoint is being released, so that this user is really
    // the one the release has to wait for, and then check that the ring is
    // still usable: the endpoint must not have closed it.
    for (int i = 0; i < kGateTimeoutMs; ++i) {
        if (user->ep->_ring_closed.load(butil::memory_order_seq_cst)) {
            user->closed.store(true);
            break;
        }
        bthread_usleep(1000);
    }
    // The endpoint must not close the ring while this user holds it: give a
    // teardown that does not wait the time to do so, then check that the trx is
    // still in use.
    bthread_usleep(20000);
    user->trx_freed_while_held.store(TrxIsFree());
    user->writable.store(ring->IsUbrTrxWriteable(EPOLLET));
    user->ep->ReleaseRing();
    user->released.store(true);
}

// Creates and releases ubring endpoints from another thread, so that the
// poller polls an endpoint while it is released.
void ChurnEndpoints(int* failures) {
    for (int i = 0; i < 200 && *failures == 0; ++i) {
        if (!WaitForTrxRelease()) {
            ++*failures;
            break;
        }
        SocketOptions options;
        options.socket_mode = SOCKET_MODE_UBRING;
        SocketId id = INVALID_SOCKET_ID;
        if (Socket::Create(options, &id) != 0) {
            ++*failures;
            break;
        }
        // Every path has to fail the socket: it holds the reference that
        // `Socket::Create()' took, and the endpoint is only released with it.
        SocketUniquePtr s;
        if (Socket::Address(id, &s) != 0) {
            ++*failures;
            Socket::SetFailed(id);
            continue;
        }
        UBShmEndpoint* ep = EndpointOf(s.get());
        SHM local_trx_shm =
            {nullptr, 4 * 1024 * 1024, 0, {0}, (uint32_t)s->fd()};
        const std::string name = UniqueShmName("ut_churn");
        if (ep->AllocateClientResources(&local_trx_shm, name.c_str()) != 0) {
            ++*failures;
        }
        if (i % 2 == 0) {
            // The health check path: reset the endpoint, the socket lives on.
            ep->Reset();
        }
        s->SetFailed();
    }
}
}  // namespace ubring
}  // namespace brpc

using brpc::ubring::UBShmEndpointTest;
using brpc::ubring::UBShmEndpointOneTrxTest;

namespace brpc {
extern SocketVarsCollector* g_vars;
}

TEST_F(UBShmEndpointTest, already_failed_socket_skips_window_wait) {
    using namespace brpc::ubring;
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(_socket_id, &socket));
    brpc::UBShmTransport transport;
    transport.Init(socket.get(), brpc::SocketOptions());
    BRPC_SCOPE_EXIT { transport.Release(); };
    SHM local = {nullptr, 4 * 1024 * 1024, 0, {0}, 0};
    ASSERT_EQ(0, transport.PrepareUpgradeResources(&local, "failed_writer"));
    ASSERT_TRUE(transport.CommitUpgrade());
    transport.ActivateUpgrade(UBR_DATA_FORMAT_IPC_V2);

    ASSERT_EQ(0, socket->SetFailed());
    const int64_t waits = brpc::g_vars->nwaitepollout.get_value();
    EXPECT_EQ(1, transport.WaitEpollOut(socket->_epollout_butex, false,
                                        butil::milliseconds_from_now(0)));
    EXPECT_EQ(waits, brpc::g_vars->nwaitepollout.get_value());
}

TEST(UBShmExitDeathTest, stops_pollers_before_static_storage_is_destroyed) {
    const std::string saved = GTEST_FLAG_GET(death_test_style);
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    BRPC_SCOPE_EXIT { GTEST_FLAG_SET(death_test_style, saved); };
    EXPECT_EXIT({
        static std::atomic<bool> stopped{false};
        std::atexit([] { if (!stopped.load()) { _exit(1); } });
        brpc::ubring::g_skip_ub_init = false;
        brpc::ubring::GlobalUBInitializeOrDie();
        if (!brpc::ubring::InitPollingModeWithTag(
                0, nullptr, nullptr, [] { stopped.store(true); })) {
            _exit(2);
        }
        std::exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST(UBShmExitDeathTest, poller_callbacks_can_stop_each_others_tags) {
    const std::string saved = GTEST_FLAG_GET(death_test_style);
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    BRPC_SCOPE_EXIT { GTEST_FLAG_SET(death_test_style, saved); };
    EXPECT_EXIT({
        using namespace brpc::ubring;
        FLAGS_ub_poller_num = 1;
        UBShmEndpoint::_poller_groups =
            std::vector<UBShmEndpoint::PollerGroup>(2);
        StartPollingThread = [](bthread_t* tid, const bthread_attr_t* attr,
                                void* (*fn)(void*), void* arg) {
            // The fixture only needs the default bthread tag. Use separate
            // UBSHM groups while placing both pollers on that tag.
            bthread_attr_t default_attr = *attr;
            default_attr.tag = BTHREAD_TAG_DEFAULT;
            return bthread_start_background(tid, &default_attr, fn, arg);
        };
        bthread::CountdownEvent ready(2);
        bthread::CountdownEvent stop;
        bthread::CountdownEvent finished(2);
        for (bthread_tag_t tag = 0; tag < 2; ++tag) {
            const int rc = UBShmEndpoint::PollingModeInitialize(tag, [&, tag] {
                ready.signal();
                stop.wait();
                UBShmEndpoint::PollingModeRelease(1 - tag);
                finished.signal();
                finished.wait();
            }, nullptr, nullptr);
            if (rc != 0) {
                _exit(1);
            }
        }
        if (ready.timed_wait(butil::seconds_from_now(5)) != 0) {
            _exit(2);
        }
        stop.signal();
        if (finished.timed_wait(butil::seconds_from_now(5)) != 0) {
            _exit(3);
        }
        UBShmEndpoint::GlobalRelease();
        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(UBShmEndpointTest, construct_initial_state) {
    ASSERT_NE(nullptr, _ep);
    EXPECT_EQ(brpc::ubring::UBR_DATA_FORMAT_NONE,
              _ep->negotiated_data_format());
}

TEST_F(UBShmEndpointTest, rejects_invalid_poller_configuration) {
    using namespace brpc::ubring;
    const int saved_count = FLAGS_ub_poller_num;
    BRPC_SCOPE_EXIT { FLAGS_ub_poller_num = saved_count; };
    for (int count : {0, -1}) {
        FLAGS_ub_poller_num = count;
        EXPECT_EQ(-1, UBShmEndpoint::GlobalInitialize());
        EXPECT_EQ(EINVAL, errno);
    }
    for (int tag : {-1, FLAGS_task_group_ntags}) {
        EXPECT_FALSE(InitPollingModeWithTag(tag));
        EXPECT_EQ(EINVAL, errno);
    }
}

TEST_F(UBShmEndpointTest, last_message_is_dispatched_outside_the_poller) {
    struct Message : brpc::InputMessageBase {
        void DestroyImpl() override {}
        ~Message() override = default;
        bthread::CountdownEvent done;
        bthread_t worker = 0;
    } message;
    message._process = [](brpc::InputMessageBase* base) {
        auto* msg = static_cast<Message*>(base);
        msg->worker = bthread_self();
        msg->done.signal();
    };
    brpc::UBShmTransport transport;
    brpc::SocketOptions options;
    transport.Init(_socket, options);
    BRPC_SCOPE_EXIT { transport.Release(); };
    brpc::InputMessageClosure input;
    input.reset(&message);
    int queued = 0;
    transport.QueueMessage(input, true, &queued);
    auto* remaining = input.release();
    EXPECT_EQ(nullptr, remaining);
    if (remaining != nullptr) {
        return;
    }
    bthread_flush();
    message.done.wait();
    EXPECT_NE(bthread_self(), message.worker);
}

TEST_F(UBShmEndpointTest, queued_poll_does_not_retain_a_destroyed_endpoint) {
    using namespace brpc::ubring;
    brpc::SocketOptions options;
    options.socket_mode = brpc::SOCKET_MODE_UBRING;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr owner;
    ASSERT_EQ(0, brpc::Socket::Address(id, &owner));
    auto* ep = brpc::UBShmTransport::Get(owner.get())->GetUBShmEp();
    SHM local = {nullptr, 4 * 1024 * 1024, 0, {0}, 0};
    ASSERT_EQ(0, ep->AllocateClientResources(&local, "queued_poll"));
    brpc::SocketUniquePtr poller;
    ASSERT_EQ(0, brpc::Socket::Address(ep->_poller_sid, &poller));
    const UBShmEndpoint::PollerSidOp op = {
        ep->_poller_sid, id, EPOLLIN | EPOLLOUT,
        UBShmEndpoint::PollerSidOp::ADD};
    owner->SetFailed();
    owner.reset();
    EXPECT_EQ(nullptr, poller->user());
    UBShmEndpoint::Poll(op);
    EXPECT_EQ(0u, UBRingManager::g_ubr_mgr.trx_num);
}

TEST_F(UBShmEndpointTest, reset_clears_negotiated_data_format) {
    _ep->SetNegotiatedDataFormat(brpc::ubring::UBR_DATA_FORMAT_LEGACY_64);

    _ep->Reset();

    EXPECT_EQ(brpc::ubring::UBR_DATA_FORMAT_NONE,
              _ep->negotiated_data_format());
}

TEST_F(UBShmEndpointTest, allocate_client_resources_real_shm) {
    brpc::ubring::SHM local_trx_shm =
        {nullptr, 4 * 1024 * 1024, 0, {0}, (uint32_t)_socket->fd()};
    int ret = _ep->AllocateClientResources(&local_trx_shm, "UBRING_ut_client");
    EXPECT_EQ(0, ret);
}

TEST_F(UBShmEndpointOneTrxTest, reject_truncated_local_shm_name) {
    brpc::ubring::SHM local_trx_shm =
        {nullptr, 4 * 1024 * 1024, 0, {0}, (uint32_t)_socket->fd()};
    brpc::ubring::UBRing ring;
    const std::string long_name(SHM_MAX_NAME_BUFF_LEN, 'a');

    ASSERT_NE(0, ring.UbrAllocateLocalShm(&local_trx_shm, long_name.c_str()));

    brpc::ubring::UbrTrx* trx = nullptr;
    ASSERT_EQ(0, brpc::ubring::UBRingManager::AcquireUbrTrxFromMgr(&trx));
    EXPECT_EQ(0, brpc::ubring::UBRingManager::ReleaseUbrTrxFromMgr(trx));
}

TEST_F(UBShmEndpointTest, ipc_unlink_keeps_mapping_and_releases_name_ownership) {
    static std::atomic<uint32_t> name_sequence(0);
    const std::string name = "/brpc_u_" + std::to_string(getpid()) + "_" +
        std::to_string(name_sequence.fetch_add(1, std::memory_order_relaxed));
    brpc::ubring::SHM shm = {nullptr, SHM_ALLOC_UNIT_SIZE, 0, {0},
                            (uint32_t)_socket->fd()};
    ASSERT_LT(name.size(), sizeof(shm.name));
    memcpy(shm.name, name.c_str(), name.size() + 1);
    ASSERT_EQ(0, brpc::ubring::ShmLocalMalloc(&shm));
    uint8_t* const addr = shm.addr;

    brpc::ubring::SHM replacement = shm;
    replacement.addr = nullptr;
    ASSERT_EQ(0, brpc::ubring::ShmFree(&shm));
    BRPC_SCOPE_EXIT { brpc::ubring::IpcShmMunmap(&shm); };
    ASSERT_EQ(0, brpc::ubring::IpcShmLocalMalloc(&replacement));
    BRPC_SCOPE_EXIT { brpc::ubring::IpcShmLocalFree(&replacement); };
    EXPECT_EQ(SHM_ERR_NOT_FOUND, brpc::ubring::IpcShmFree(&shm));
    EXPECT_EQ(addr, shm.addr);
    EXPECT_EQ(0, brpc::ubring::ShmMunmap(&shm));
    EXPECT_EQ(0u, shm.len);
    butil::fd_guard fd(shm_open(name.c_str(), O_RDONLY, 0));
    EXPECT_GE(fd, 0);
}

TEST_F(UBShmEndpointTest, ipc_local_cleanup_retries_unmap_and_unlink_separately) {
    using namespace brpc::ubring;
    SHM shm = {nullptr, 4096, 0, {0}, 0};
    snprintf(shm.name, sizeof(shm.name), "/brpc_ipc_cleanup_%d", getpid());
    ASSERT_EQ(UBRING_OK, IpcShmLocalMalloc(&shm));
    const std::string name = shm.name;
    BRPC_SCOPE_EXIT {
        IpcShmMunmap(&shm);
        shm_unlink(name.c_str());
    };

    SHM invalid_mapping = shm;
    ++invalid_mapping.addr;
    EXPECT_EQ(SHM_ERR, IpcShmLocalFree(&invalid_mapping));
    EXPECT_EQ(shm.addr + 1, invalid_mapping.addr);
    butil::fd_guard fd(shm_open(shm.name, O_RDONLY, 0));
    ASSERT_GE(fd, 0);

    ASSERT_EQ(UBRING_OK, IpcShmMunmap(&shm));
    ASSERT_EQ(UBRING_OK, IpcShmLocalFree(&shm));
    EXPECT_EQ(0u, shm.len);
    EXPECT_EQ(SHM_ERR_NOT_FOUND, IpcShmLocalFree(&shm));
    butil::fd_guard removed(shm_open(name.c_str(), O_RDONLY, 0));
    EXPECT_EQ(-1, removed);
    EXPECT_EQ(ENOENT, errno);
}

TEST_F(UBShmEndpointTest, reset_cleans_up_resources) {
    brpc::ubring::SHM local_trx_shm =
        {nullptr, 4 * 1024 * 1024, 0, {0}, (uint32_t)_socket->fd()};
    _ep->AllocateClientResources(&local_trx_shm, "UBRING_ut_reset");
    _ep->Reset();
}

TEST_F(UBShmEndpointTest, reset_is_idempotent) {
    _ep->Reset();
    _ep->Reset();
}

#if defined(OS_LINUX)
TEST_F(UBShmEndpointTest, cancel_unexpired_timer_does_not_wait_for_expiration) {
    using namespace brpc::ubring;
    bthread::CountdownEvent canceled;
    std::atomic<int> callbacks(0);
    itimerspec spec{};
    spec.it_value.tv_sec = 10;
    const TimerId timer = TimerStart(&spec, [](void* arg) -> void* {
        static_cast<std::atomic<int>*>(arg)->fetch_add(1);
        return nullptr;
    }, &callbacks);
    ASSERT_TRUE(timer);
    std::thread cancel([&] {
        DeleteTimerSafe(timer);
        canceled.signal();
    });
    const int result = canceled.timed_wait(butil::milliseconds_from_now(1000));
    if (result != 0) {
        // Wake a blocking delete so a failure can still join the thread.
        spec.it_value.tv_sec = 0;
        spec.it_value.tv_nsec = 1;
        timerfd_settime(timer.fd, 0, &spec, nullptr);
    }
    cancel.join();
    EXPECT_EQ(0, result);
    EXPECT_EQ(0, callbacks.load());
}

TEST_F(UBShmEndpointTest, expired_timer_cannot_cancel_reused_descriptor) {
    using namespace brpc::ubring;
    const uint32_t timers = GetActiveTimerNum();
    bthread::CountdownEvent called;
    itimerspec spec{};
    spec.it_value.tv_nsec = 1;
    const TimerId expired = TimerStart(&spec, [](void* arg) -> void* {
        static_cast<bthread::CountdownEvent*>(arg)->signal();
        return nullptr;
    }, &called);
    ASSERT_TRUE(expired);
    BRPC_SCOPE_EXIT { DeleteTimerSafe(expired); };
    ASSERT_EQ(0, called.timed_wait(butil::milliseconds_from_now(1000)));
    const int64_t deadline = butil::gettimeofday_us() + 1000000;
    while (GetActiveTimerNum() != timers &&
           butil::gettimeofday_us() < deadline) {
        bthread_usleep(1000);
    }
    ASSERT_EQ(timers, GetActiveTimerNum());

    spec = {};
    const TimerId replacement = TimerStart(&spec, [](void*) -> void* {
        return nullptr;
    }, nullptr);
    ASSERT_TRUE(replacement);
    BRPC_SCOPE_EXIT { DeleteTimerSafe(replacement); };
    ASSERT_EQ(expired.fd, replacement.fd);
    EXPECT_NE(expired.generation, replacement.generation);
    DeleteTimerSafe(expired);
    EXPECT_GE(fcntl(replacement.fd, F_GETFD), 0);
    EXPECT_EQ(timers + 1, GetActiveTimerNum());
}

TEST_F(UBShmEndpointTest, heartbeat_start_failure_cancels_close_timer) {
    using namespace brpc::ubring;
    GFLAGS_NAMESPACE::FlagSaver flags;
    FLAGS_ub_event_queue_timer_interval_us = 100;
    // timerfd_settime rejects the heartbeat interval after the close timer starts.
    FLAGS_ub_hb_timer_interval_s = -1;
    UBRing ring;
    SHM local = {nullptr, 4 * 1024 * 1024, 0, {0}, 0};
    ASSERT_EQ(UBRING_OK, ring.UbrAllocateLocalShm(&local, "heartbeat_start_failure"));
    BRPC_SCOPE_EXIT { ring.UbrTrxAbort(); };
    const uint32_t timers = GetActiveTimerNum();

    EXPECT_EQ(UBRING_ERR, ring.UbrAddTimer());
    EXPECT_FALSE(ring._trx->close_timer);
    EXPECT_FALSE(ring._trx->heartbeat_timer);
    EXPECT_EQ(timers, GetActiveTimerNum());

    FLAGS_ub_hb_timer_interval_s = 5;
    ASSERT_EQ(UBRING_OK, ring.UbrAddTimer());
    EXPECT_EQ(timers + 2, GetActiveTimerNum());
}

TEST_F(UBShmEndpointTest, repeated_close_preserves_deferred_cleanup_timer) {
    using namespace brpc::ubring;
    for (UbrCloseType type : {UBR_SEND_CLOSE, UBR_CALL_BACK_CLOSE}) {
        UBRing ring;
        SHM local = {nullptr, 4 * 1024 * 1024, 0, {0}, 0};
        ASSERT_EQ(0, ring.UbrAllocateLocalShm(&local, "close_once"));
        UbrTrx& trx = *ring._trx;
        EXPECT_FALSE(trx.close_timer);
        EXPECT_FALSE(trx.heartbeat_timer);
        EXPECT_FALSE(trx.cleanup_timer);
        reinterpret_cast<UbrEventQMsg*>(trx.ubr_tx.local_tx_event_q.addr)
            ->flag = UBR_STATE_CONNECTED;
        trx.initializing = false;
        itimerspec spec{};
        spec.it_interval.tv_sec = 10;
        spec.it_value.tv_sec = 10;
        auto noop = [](void*) -> void* { return nullptr; };
        trx.close_timer = TimerStart(&spec, noop, nullptr);
        trx.heartbeat_timer = TimerStart(&spec, noop, nullptr);
        ASSERT_TRUE(trx.close_timer);
        ASSERT_TRUE(trx.heartbeat_timer);
        BRPC_SCOPE_EXIT {
            DeleteTimerSafe(trx.cleanup_timer);
            if (ATOMIC_LOAD(trx.ref_count) == 2) {
                UBRing::UbrAsynClearCallback(&trx);
            }
            ring.UbrTrxAbort();
        };
        ASSERT_EQ(UBRING_OK, UBRing::ClearTrxResource(&trx, type));
        EXPECT_EQ(UBRING_REENTRY,
                  UBRing::ClearTrxResource(&trx, UBR_SEND_CLOSE));
        EXPECT_GE(fcntl(trx.cleanup_timer.fd, F_GETFD), 0);
    }
}

TEST_F(UBShmEndpointTest, concurrent_close_schedules_one_cleanup_timer) {
    using namespace brpc::ubring;
    UBRing ring;
    SHM local = {nullptr, 4 * 1024 * 1024, 0, {0}, 0};
    ASSERT_EQ(0, ring.UbrAllocateLocalShm(&local, "close_concurrently"));
    UbrTrx& trx = *ring._trx;
    reinterpret_cast<UbrEventQMsg*>(trx.ubr_tx.local_tx_event_q.addr)
        ->flag = UBR_STATE_CONNECTED;
    trx.initializing = false;
    itimerspec spec{};
    spec.it_value.tv_sec = 10;
    auto noop = [](void*) -> void* { return nullptr; };
    trx.close_timer = TimerStart(&spec, noop, nullptr);
    trx.heartbeat_timer = TimerStart(&spec, noop, nullptr);
    ASSERT_TRUE(trx.close_timer);
    ASSERT_TRUE(trx.heartbeat_timer);
    BRPC_SCOPE_EXIT {
        DeleteTimerSafe(trx.cleanup_timer);
        if (ATOMIC_LOAD(trx.ref_count) == 2) {
            UBRing::UbrAsynClearCallback(&trx);
        }
        ring.UbrTrxAbort();
    };
    bthread::CountdownEvent start;
    int results[2];
    auto close = [&](int i) {
        start.wait();
        results[i] = UBRing::ClearTrxResource(&trx, UBR_SEND_CLOSE);
    };
    std::thread first(close, 0);
    std::thread second(close, 1);
    start.signal();
    first.join();
    second.join();
    std::sort(results, results + 2);
    int expected[] = {UBRING_OK, UBRING_REENTRY};
    std::sort(expected, expected + 2);
    EXPECT_EQ(expected[0], results[0]);
    EXPECT_EQ(expected[1], results[1]);
    EXPECT_GE(fcntl(trx.cleanup_timer.fd, F_GETFD), 0);
}

TEST_F(UBShmEndpointTest, fd_exhaustion_defers_transaction_cleanup) {
    using namespace brpc::ubring;
    const int saved_timeout = FLAGS_ub_flying_io_timeout_s;
    FLAGS_ub_flying_io_timeout_s = 1;
    BRPC_SCOPE_EXIT { FLAGS_ub_flying_io_timeout_s = saved_timeout; };
    struct rlimit limit;
    ASSERT_EQ(0, getrlimit(RLIMIT_NOFILE, &limit));
    for (UbrCloseType type : {UBR_SEND_CLOSE, UBR_CALL_BACK_CLOSE}) {
        const uint32_t allocated = UBRingManager::g_ubr_mgr.trx_num;
        UBRing ring;
        SHM local = {nullptr, 4 * 1024 * 1024, 0, {0}, 0};
        const std::string name = "timer_failure_" + std::to_string(getpid());
        ASSERT_EQ(UBRING_OK, ring.UbrAllocateLocalShm(&local, name.c_str()));
        UbrTrx* trx = ring._trx;
        SHM remote = local;
        ASSERT_EQ(UBRING_OK, ShmRemoteMalloc(&remote));
        ASSERT_EQ(UBRING_OK, ring.UbrTrxMapRemoteShm(&remote));
        auto* tx = reinterpret_cast<UbrEventQMsg*>(
            trx->ubr_tx.local_tx_event_q.addr);
        auto* rx = reinterpret_cast<UbrEventQMsg*>(
            trx->ubr_rx.local_rx_event_q.addr);
        tx->flag = UBR_STATE_CONNECTED;
        rx->flag = UBR_STATE_CLOSED;
        trx->initializing = false;
        itimerspec spec{};
        spec.it_value.tv_sec = 10;
        auto noop = [](void*) -> void* { return nullptr; };
        trx->close_timer = TimerStart(&spec, noop, nullptr);
        trx->heartbeat_timer = TimerStart(&spec, noop, nullptr);
        ASSERT_TRUE(trx->close_timer);
        ASSERT_TRUE(trx->heartbeat_timer);

        // Closing existing descriptors still works, but timerfd_create fails.
        struct rlimit exhausted = limit;
        exhausted.rlim_cur = 0;
        ASSERT_EQ(0, setrlimit(RLIMIT_NOFILE, &exhausted));
        BRPC_SCOPE_EXIT { setrlimit(RLIMIT_NOFILE, &limit); };
        const int64_t start = butil::monotonic_time_us();
        const RETURN_CODE result = type == UBR_SEND_CLOSE
            ? ring.UbrTrxClose()
            : UBRing::ClearTrxResource(trx, type);
        const int64_t elapsed = butil::monotonic_time_us() - start;
        ASSERT_EQ(0, setrlimit(RLIMIT_NOFILE, &limit));
        if (type == UBR_CALL_BACK_CLOSE) {
            EXPECT_EQ(UBRING_OK, ring.UbrTrxClose());
        }
        EXPECT_EQ(UBRING_OK, result);
        EXPECT_LT(elapsed, 1000000);
        uint32_t remaining;
        const int64_t deadline = start + 5000000;
        do {
            {
                std::lock_guard<pthread_mutex_t> lock(
                    UBRingManager::g_ubr_trx_mgr_mtx);
                remaining = UBRingManager::g_ubr_mgr.trx_num;
            }
            if (remaining == allocated) {
                break;
            }
            bthread_usleep(1000);
        } while (butil::monotonic_time_us() < deadline);
        ASSERT_EQ(allocated, remaining);
        EXPECT_EQ(nullptr, trx->local_shm.addr);
        EXPECT_EQ(nullptr, trx->remote_shm.addr);
        if (type == UBR_SEND_CLOSE) {
            EXPECT_EQ(nullptr, ring._trx);
            EXPECT_EQ(UBRING_OK, ring.UbrTrxClose());
        }
        butil::fd_guard removed(shm_open(local.name, O_RDONLY, 0));
        EXPECT_LT(removed, 0);
        EXPECT_EQ(ENOENT, errno);
    }
}
#endif

TEST_F(UBShmEndpointTest, initialize_preserves_acquired_transactions) {
    using namespace brpc::ubring;
    UbrTrx* trx = nullptr;
    ASSERT_EQ(UBRING_OK, UBRingManager::AcquireUbrTrxFromMgr(&trx));
    auto* pool = UBRingManager::g_ubr_mgr.trx_mgr;
    EXPECT_EQ(UBRING_OK, UBRingManager::UbrMgrInit());
    EXPECT_EQ(pool, UBRingManager::g_ubr_mgr.trx_mgr);
    EXPECT_EQ(1u, UBRingManager::g_ubr_mgr.trx_num);
    if (pool == UBRingManager::g_ubr_mgr.trx_mgr) {
        EXPECT_EQ(UBRING_OK, UBRingManager::ReleaseUbrTrxFromMgr(trx));
    }
}

TEST_F(UBShmEndpointTest, finalize_waits_for_pending_cleanup) {
    using namespace brpc::ubring;
    UbrTrx* trx = nullptr;
    ASSERT_EQ(UBRING_OK, UBRingManager::AcquireUbrTrxFromMgr(&trx));
    bthread::CountdownEvent finalized;
    std::thread finalize([&] {
        UBRingManager::UbrMgrFini();
        finalized.signal();
    });
    const int result = finalized.timed_wait(butil::milliseconds_from_now(100));
    if (result == ETIMEDOUT) {
        EXPECT_EQ(UBRING_OK, UBRingManager::ReleaseUbrTrxFromMgr(trx));
    }
    finalize.join();
    EXPECT_EQ(ETIMEDOUT, result);
    EXPECT_EQ(nullptr, UBRingManager::g_ubr_mgr.trx_mgr);
    EXPECT_EQ(UBRING_OK, UBRingManager::UbrMgrInit());
}

TEST_F(UBShmEndpointTest, global_release_leaves_active_transactions_running) {
    using namespace brpc::ubring;
    UbrTrx* trx = nullptr;
    ASSERT_EQ(UBRING_OK, UBRingManager::AcquireUbrTrxFromMgr(&trx));
    const bool was_available = IsUBAvailable();
    bthread::CountdownEvent finished;
    std::thread release([&] {
        GlobalRelease();
        finished.signal();
    });
    const int result = finished.timed_wait(butil::seconds_from_now(3));
    EXPECT_EQ(0, result);
    EXPECT_EQ(was_available, IsUBAvailable());
    EXPECT_EQ(UBRING_OK, UBRingManager::ReleaseUbrTrxFromMgr(trx));
    release.join();
}

#if defined(OS_MACOSX)
TEST_F(UBShmEndpointTest, periodic_timer_rearm_failure_releases_descriptor) {
    using namespace brpc::ubring;
    const uint32_t active = GetActiveTimerNum();
    bthread::CountdownEvent failed;
    const itimerspec spec{{0, 1000000}, {0, 1000000}};
    FailNextMacTimerRearmForTest();
    const TimerId timer = TimerStart(&spec, [](void*) -> void* {
        ADD_FAILURE() << "The periodic timer ran after its rearm failed";
        return nullptr;
    }, &failed, nullptr, [](void* arg) {
        static_cast<bthread::CountdownEvent*>(arg)->signal();
    });
    ASSERT_TRUE(timer);
    EXPECT_EQ(0, failed.timed_wait(butil::seconds_from_now(3)));
    // Wait for the callback epilogue to retire the timer without canceling it.
    const int64_t deadline = butil::monotonic_time_us() + 1000000;
    while (GetActiveTimerNum() != active &&
           butil::monotonic_time_us() < deadline) {
        bthread_usleep(1000);
    }
    EXPECT_EQ(active, GetActiveTimerNum());
    const int rc = fcntl(timer.fd, F_GETFD);
    const int saved_errno = errno;
    EXPECT_EQ(-1, rc);
    EXPECT_EQ(EBADF, saved_errno);
    DeleteTimerSafe(timer);
}

TEST_F(UBShmEndpointTest, periodic_timer_uses_interval_after_first_expiration) {
    using namespace brpc::ubring;
    struct Context {
        bthread::CountdownEvent first_two{2};
        int64_t first_us = 0;
        int64_t second_us = 0;
    } context;
    itimerspec spec{};
    spec.it_value.tv_nsec = 5 * 1000 * 1000;
    spec.it_interval.tv_nsec = 250 * 1000 * 1000;
    const TimerId timer = TimerStart(&spec, [](void* arg) -> void* {
        auto* ctx = static_cast<Context*>(arg);
        if (ctx->first_us == 0) {
            ctx->first_us = butil::monotonic_time_us();
            ctx->first_two.signal();
        } else if (ctx->second_us == 0) {
            ctx->second_us = butil::monotonic_time_us();
            ctx->first_two.signal();
        }
        return nullptr;
    }, &context);
    ASSERT_TRUE(timer);
    const int result = context.first_two.timed_wait(butil::seconds_from_now(3));
    DeleteTimerSafe(timer);
    ASSERT_EQ(0, result);
    EXPECT_GE(context.second_us - context.first_us, 50 * 1000);
}
#endif

TEST_F(UBShmEndpointTest, reset_unmapped_client_does_not_wait_for_peer) {
    using namespace brpc::ubring;
    const uint32_t allocated = UBRingManager::g_ubr_mgr.trx_num;
    SHM local = {nullptr, 4 * 1024 * 1024, 0, {0},
                 static_cast<uint32_t>(_socket->fd())};
    const std::string name = "unmapped_" + std::to_string(getpid());
    ASSERT_EQ(0, _ep->AllocateClientResources(&local, name.c_str()));
    const std::string shm_name(local.name);
    EXPECT_EQ(allocated + 1, UBRingManager::g_ubr_mgr.trx_num);

    const int64_t start = butil::gettimeofday_us();
    _ep->Reset();
    EXPECT_LT(butil::gettimeofday_us() - start, 1000000);
    EXPECT_EQ(allocated, UBRingManager::g_ubr_mgr.trx_num);
    EXPECT_EQ(nullptr, _ep->_ub_ring.load());
    EXPECT_EQ(brpc::INVALID_SOCKET_ID, _ep->_poller_sid);
    butil::fd_guard missing(shm_open(shm_name.c_str(), O_RDONLY, 0));
    EXPECT_LT(missing, 0);
    EXPECT_EQ(ENOENT, errno);
    _ep->Reset();
}

namespace {
bool WaitForUBCondition(const std::function<bool()>& condition) {
    const int64_t deadline = butil::gettimeofday_us() + 5000000;
    while (!condition()) {
        if (butil::gettimeofday_us() >= deadline) {
            return false;
        }
        bthread_usleep(1000);
    }
    return true;
}

bool TransferUBTestBytes(int fd, void* bytes, size_t size, bool sending) {
    size_t offset = 0;
    while (offset < size) {
        const ssize_t n = sending
            ? send(fd, static_cast<char*>(bytes) + offset, size - offset,
                   MSG_NOSIGNAL)
            : recv(fd, static_cast<char*>(bytes) + offset, size - offset, 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        offset += n;
    }
    return true;
}

class UBFallbackEchoService : public test::EchoService {
public:
    void Echo(google::protobuf::RpcController*, const test::EchoRequest* request,
              test::EchoResponse* response, google::protobuf::Closure* done)
        override {
        response->set_message(request->message());
        done->Run();
    }
};

void SendAndCheckUBFallbackRPC(int fd, bool include_ack, uint64_t id) {
    test::EchoRequest request;
    request.set_message("UBSHM fallback RPC");
    brpc::Controller cntl;
    butil::IOBuf body;
    brpc::policy::SerializeRpcRequest(&body, &cntl, &request);
    butil::IOBuf packet;
    brpc::policy::PackRpcRequest(&packet, nullptr, id,
        test::EchoService::descriptor()->FindMethodByName("Echo"),
        &cntl, body, nullptr);
    ASSERT_FALSE(cntl.Failed());
    std::string bytes(include_ack ? 4 : 0, '\0');
    bytes += packet.to_string();
    ASSERT_TRUE(TransferUBTestBytes(fd, &bytes[0], bytes.size(), true));
    uint8_t header[12];
    ASSERT_TRUE(TransferUBTestBytes(fd, header, sizeof(header), false));
    ASSERT_EQ(0, memcmp(header, "PRPC", 4));
    uint32_t total_size;
    uint32_t meta_size;
    memcpy(&total_size, header + 4, sizeof(total_size));
    memcpy(&meta_size, header + 8, sizeof(meta_size));
    total_size = butil::NetToHost32(total_size);
    meta_size = butil::NetToHost32(meta_size);
    ASSERT_GT(total_size, 0u);
    ASSERT_LT(total_size, 65536u);
    ASSERT_LE(meta_size, total_size);
    std::string response(total_size, '\0');
    ASSERT_TRUE(TransferUBTestBytes(fd, &response[0], response.size(), false));
    brpc::policy::RpcMeta meta;
    ASSERT_TRUE(meta.ParseFromArray(response.data(), meta_size));
    ASSERT_EQ(id, meta.correlation_id());
    ASSERT_EQ(0, meta.response().error_code());
    test::EchoResponse echo;
    ASSERT_TRUE(echo.ParseFromArray(response.data() + meta_size,
                                   total_size - meta_size));
    ASSERT_EQ(request.message(), echo.message());
}
}  // namespace

class UBRingLifetimeTest : public UBShmEndpointTest {
protected:
    void SetUp() override {
        UBShmEndpointTest::SetUp();
        using namespace brpc::ubring;
        saved_delay = brpc::ubring::FLAGS_ub_flying_io_timeout_s;
        saved_timeout = brpc::ubring::FLAGS_ub_disconnect_timeout_s;
        brpc::ubring::FLAGS_ub_flying_io_timeout_s = 1;
        local.len = peer.len = 4 * 1024 * 1024;
        const std::string name = "lifetime_" + std::to_string(getpid());
        ASSERT_EQ(0, ring.UbrAllocateLocalShm(&local, name.c_str()));
        snprintf(peer.name, sizeof(peer.name), "lifetime_peer_%d", getpid());
        ASSERT_EQ(UBRING_OK, ShmLocalCalloc(&peer));
        ASSERT_EQ(UBRING_OK, ring.UbrTrxMapRemoteShm(&peer));
        auto* trx = ring._trx;
        reinterpret_cast<UbrEventQMsg*>(trx->ubr_tx.local_tx_event_q.addr)
            ->flag = UBR_STATE_CONNECTED;
        reinterpret_cast<UbrEventQMsg*>(trx->ubr_rx.local_rx_event_q.addr)
            ->flag = UBR_STATE_CONNECTED;
        trx->initializing = false;
        timers = brpc::ubring::GetActiveTimerNum();
    }

    void TearDown() override {
        ring.UbrTrxAbort();
        shm_unlink(peer.name);
        UBShmEndpointTest::TearDown();
        brpc::ubring::FLAGS_ub_flying_io_timeout_s = saved_delay;
        brpc::ubring::FLAGS_ub_disconnect_timeout_s = saved_timeout;
    }

    bool NoTransactions() const {
        using brpc::ubring::UBRingManager;
        std::lock_guard<pthread_mutex_t> lock(UBRingManager::g_ubr_trx_mgr_mtx);
        return UBRingManager::g_ubr_mgr.trx_num == 0;
    }

    brpc::ubring::UBRing ring;
    brpc::ubring::SHM local{};
    brpc::ubring::SHM peer{};
    int saved_delay = 0;
    int saved_timeout = 0;
    uint32_t timers = 0;
};

TEST_F(UBRingLifetimeTest, timed_out_close_detaches_before_pool_slot_reuse) {
    using namespace brpc::ubring;
    FLAGS_ub_disconnect_timeout_s = 0;
    UbrTrx* old_trx = ring._trx;
    ASSERT_EQ(UBRING_ERR_TIMEOUT, ring.UbrTrxClose());
    EXPECT_EQ(nullptr, ring._trx);
    ASSERT_TRUE(WaitForUBCondition([&] { return GetActiveTimerNum() == timers; }));
    ASSERT_TRUE(WaitForUBCondition([&] { return NoTransactions(); }));

    UBRing replacement;
    SHM next = {nullptr, 4 * 1024 * 1024, 0, {0}, 0};
    ASSERT_EQ(0, replacement.UbrAllocateLocalShm(&next, "timeout_replacement"));
    BRPC_SCOPE_EXIT { replacement.UbrTrxAbort(); };
    EXPECT_EQ(old_trx, replacement._trx);
    EXPECT_EQ(UBRING_OK, ring.UbrTrxClose());
    EXPECT_EQ(1u, UBRingManager::g_ubr_mgr.trx_num);
    butil::fd_guard fd(shm_open(next.name, O_RDONLY, 0));
    EXPECT_GE(fd, 0);
}

TEST_F(UBRingLifetimeTest, concurrent_device_events_share_cleanup_and_keep_ring_reference) {
    using namespace brpc::ubring;
    bthread::CountdownEvent start;
    RETURN_CODE results[2];
    auto close = [&](int i) {
        start.wait();
        results[i] = static_cast<RETURN_CODE>(
            UBRingManager::UbEventCallback(local.name));
    };
    std::thread first(close, 0);
    std::thread second(close, 1);
    start.signal();
    first.join();
    second.join();
    EXPECT_EQ(UBRING_OK, results[0]);
    EXPECT_EQ(UBRING_OK, results[1]);
    ASSERT_TRUE(WaitForUBCondition([&] { return GetActiveTimerNum() == timers; }));
    ASSERT_TRUE(WaitForUBCondition([&] {
        return ATOMIC_LOAD(ring._trx->ref_count) == 1;
    }));
    EXPECT_EQ(nullptr, ring._trx->local_shm.addr);
    EXPECT_EQ(1u, UBRingManager::g_ubr_mgr.trx_num);
    EXPECT_EQ(1, ATOMIC_LOAD(ring._trx->ref_count));

    UBRing replacement;
    SHM next = {nullptr, 4 * 1024 * 1024, 0, {0}, 0};
    ASSERT_EQ(0, replacement.UbrAllocateLocalShm(&next, "passive_replacement"));
    BRPC_SCOPE_EXIT { replacement.UbrTrxAbort(); };
    EXPECT_NE(ring._trx, replacement._trx);
    EXPECT_EQ(UBRING_OK, ring.UbrTrxClose());
    EXPECT_EQ(UBRING_OK, ring.UbrTrxClose());
    EXPECT_EQ(1u, UBRingManager::g_ubr_mgr.trx_num);
    butil::fd_guard fd(shm_open(peer.name, O_RDONLY, 0));
    EXPECT_GE(fd, 0);
}

TEST_F(UBRingLifetimeTest, device_event_completes_an_active_close_once) {
    using namespace brpc::ubring;
    FLAGS_ub_flying_io_timeout_s = 0;
    UbrTrx* trx = ring._trx;
    ATOMIC_ADD(trx->ref_count, 1);
    BRPC_SCOPE_EXIT { UBRingManager::ReleaseUbrTrxFromMgr(trx); };
    RETURN_CODE result = UBRING_ERR;
    std::thread close([&] { result = ring.UbrTrxClose(); });
    const bool closing = WaitForUBCondition([&] {
        return ATOMIC_LOAD(trx->close_cnt) == MAX_CLOSE_COUNT - 1;
    });
    const int event_result = UBRingManager::UbEventCallback(local.name);
    close.join();
    EXPECT_TRUE(closing);
    EXPECT_EQ(UBRING_OK, event_result);
    EXPECT_EQ(UBRING_OK, result);
    EXPECT_EQ(nullptr, ring._trx);
    ASSERT_TRUE(WaitForUBCondition([&] { return GetActiveTimerNum() == timers; }));
    ASSERT_TRUE(WaitForUBCondition([&] { return ATOMIC_LOAD(trx->ref_count) == 1; }));
    EXPECT_EQ(1, ATOMIC_LOAD(trx->ref_count));
    EXPECT_EQ(nullptr, trx->local_shm.addr);
}

TEST_F(UBRingLifetimeTest, cleanup_waits_for_the_last_io) {
    using namespace brpc::ubring;
    UbrTrx* trx = ring._trx;
    {
        UBRing::ScopedIo read(trx);
        ASSERT_TRUE(read);
        {
            UBRing::ScopedIo write(trx);
            ASSERT_TRUE(write);
            ASSERT_EQ(UBRING_OK,
                      UBRing::UbrClearResourceCheck(trx, UBR_CALL_BACK_CLOSE));
            UBRing::UbrAsynClearCallback(trx);
            const UBRing::ScopedIo late(trx);
            EXPECT_FALSE(late);
        }
        EXPECT_EQ(local.addr, trx->local_shm.addr);
        EXPECT_NE(nullptr, trx->remote_shm.addr);
        EXPECT_EQ(2, ATOMIC_LOAD(trx->ref_count));
    }
    ASSERT_TRUE(WaitForUBCondition([&] { return ATOMIC_LOAD(trx->ref_count) == 1; }));
    EXPECT_EQ(nullptr, trx->local_shm.addr);
    EXPECT_EQ(nullptr, trx->remote_shm.addr);
    EXPECT_EQ(1, ATOMIC_LOAD(trx->ref_count));
}

TEST_F(UBRingLifetimeTest, zero_cleanup_delay_releases_the_transaction) {
    using namespace brpc::ubring;
    FLAGS_ub_flying_io_timeout_s = 0;
    FLAGS_ub_disconnect_timeout_s = 0;
    EXPECT_EQ(UBRING_ERR_TIMEOUT, ring.UbrTrxClose());
    EXPECT_EQ(nullptr, ring._trx);
    ASSERT_TRUE(WaitForUBCondition([&] { return GetActiveTimerNum() == timers; }));
    EXPECT_TRUE(WaitForUBCondition([&] { return NoTransactions(); }));
}

TEST_F(UBRingLifetimeTest, released_ipc_name_survives_old_mapping_cleanup) {
    using namespace brpc::ubring;
    ASSERT_EQ(UBRING_OK, ring.UbrUnlinkLocalShm());
    SHM replacement = local;
    replacement.addr = nullptr;
    ASSERT_EQ(UBRING_OK, ShmLocalCalloc(&replacement));
    BRPC_SCOPE_EXIT { ShmLocalFree(&replacement); };
    ASSERT_EQ(UBRING_OK, UBRing::UbrTrxFreeShm(ring._trx));
    EXPECT_EQ(UBRING_OK, ring.ReleaseTrx());
    butil::fd_guard fd(shm_open(replacement.name, O_RDONLY, 0));
    EXPECT_GE(fd, 0);
}

TEST_F(UBShmEndpointTest, ubs_unlink_preserves_mapping_until_unmap) {
    using namespace brpc::ubring;
    const SHM_TYPE saved_type = GetShmType();
    const auto saved_deallocate = ubsmem_shmem_deallocate;
    const auto saved_unmap = ubsmem_shmem_unmap;
    BRPC_SCOPE_EXIT {
        SetShmType(saved_type);
        ubsmem_shmem_deallocate = saved_deallocate;
        ubsmem_shmem_unmap = saved_unmap;
    };
    SetShmType(SHM_TYPE_UBS);
    static int unmaps = 0;
    unmaps = 0;
    ubsmem_shmem_deallocate = [](const char*) { return 0; };
    ubsmem_shmem_unmap = [](void*, size_t) { ++unmaps; return 0; };
    UBRing ring;
    ASSERT_EQ(UBRING_OK, UBRingManager::AcquireUbrTrxFromMgr(&ring._trx));
    BRPC_SCOPE_EXIT { ring.ReleaseTrx(); };
    uint8_t mapped_byte = 0;
    ring._trx->local_shm = {&mapped_byte, 4 * 1024 * 1024, 0, {0}, 0};
    strcpy(ring._trx->local_shm.name, "ubs_mapping");
    ASSERT_EQ(UBRING_OK, ring.UbrUnlinkLocalShm());
    EXPECT_EQ(&mapped_byte, ring._trx->local_shm.addr);
    EXPECT_EQ(UBRING_OK, UBRing::UbrTrxFreeShm(ring._trx));
    EXPECT_EQ(1, unmaps);
}

class UBShmServerTest : public UBShmEndpointTest {
protected:
    void StartServer(brpc::SocketMode mode = brpc::SOCKET_MODE_UBRING) {
        ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
        brpc::ServerOptions options;
        options.socket_mode = mode;
        options.enabled_protocols = "baidu_std";
        options.has_builtin_services = false;
        options.internal_port = -1;
        ASSERT_EQ(0, server.Start("127.0.0.1:0", &options));
    }

    void ConnectPeer(int timeout_s = 5) {
        peer.reset(::socket(AF_INET, SOCK_STREAM, 0));
        ASSERT_GE(peer, 0);
        timeval timeout = {timeout_s, 0};
        ASSERT_EQ(0, setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO,
                               &timeout, sizeof(timeout)));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(server.listen_address().port);
        ASSERT_EQ(0, connect(peer, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)));
        ASSERT_TRUE(WaitForUBCondition([&] {
            std::vector<brpc::SocketId> ids;
            server._am->ListConnections(&ids);
            return !ids.empty() && brpc::Socket::Address(ids[0], &server_socket) == 0;
        }));
    }

    void TearDown() override {
        peer.reset(-1);
        server_socket.reset();
        server.Stop(0);
        server.Join();
        UBShmEndpointTest::TearDown();
    }

    UBFallbackEchoService service;
    brpc::Server server;
    brpc::SocketUniquePtr server_socket;
    butil::fd_guard peer;
};

TEST_F(UBShmServerTest, tcp_server_fallback_completes_with_short_rpc_timeout) {
    ASSERT_NO_FATAL_FAILURE(StartServer(brpc::SOCKET_MODE_TCP));

    const uint32_t allocated = brpc::ubring::UBRingManager::g_ubr_mgr.trx_num;
    brpc::Channel channel;
    brpc::ChannelOptions channel_options;
    channel_options.socket_mode = brpc::SOCKET_MODE_UBRING;
    channel_options.connect_timeout_ms = 1000;
    channel_options.timeout_ms = 1000;
    channel_options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(server.listen_address(), &channel_options));
    brpc::Controller cntl;
    test::EchoRequest request;
    test::EchoResponse response;
    request.set_message("UBSHM client to TCP server");
    test::EchoService_Stub stub(&channel);
    stub.Echo(&cntl, &request, &response, nullptr);
    ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
    EXPECT_EQ(request.message(), response.message());
    EXPECT_EQ(allocated, brpc::ubring::UBRingManager::g_ubr_mgr.trx_num);
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(cntl._single_server_id, &socket));
    EXPECT_EQ(brpc::handshake::FALLBACK_TCP,
              brpc::AdapterTransport::Get(socket.get())->handshake_phase());
    EXPECT_EQ(nullptr, brpc::UBShmTransport::Get(socket.get())
                           ->GetUBShmEp()->_ub_ring.load());
    socket->SetFailed();
}

TEST_F(UBShmServerTest, unavailable_endpoint_serves_rpc_after_health_check_revival) {
    ASSERT_NO_FATAL_FAILURE(StartServer(brpc::SOCKET_MODE_TCP));
    brpc::Channel channel;
    brpc::ChannelOptions options;
    options.socket_mode = brpc::SOCKET_MODE_UBRING;
    options.timeout_ms = 1000;
    options.max_retry = 0;
    ASSERT_EQ(0, channel.Init(server.listen_address(), &options));
    const brpc::SocketId id = channel._server_id;
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
    auto* adapter = brpc::AdapterTransport::Get(socket.get());
    // Reproduce endpoint allocation failure before selecting AppConnect.
    adapter->high_speed_transport()->Release();
    socket->_app_connect = adapter->Connect();
    const auto app_connect = socket->_app_connect;

    test::EchoService_Stub stub(&channel);
    auto echo = [&] {
        brpc::Controller cntl;
        test::EchoRequest request;
        test::EchoResponse response;
        request.set_message("TCP fallback across health-check revival");
        stub.Echo(&cntl, &request, &response, nullptr);
        ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
        EXPECT_EQ(request.message(), response.message());
        EXPECT_EQ(id, cntl._single_server_id);
    };
    ASSERT_NO_FATAL_FAILURE(echo());
    ASSERT_GE(socket->fd(), 0);
    ASSERT_EQ(0, socket->SetFailed());
    socket.reset();  // The health check waits for outstanding pins to drain.
    ASSERT_TRUE(WaitForUBCondition([&] {
        return brpc::Socket::Address(id, &socket) == 0;
    }));
    EXPECT_EQ(-1, socket->fd());
    EXPECT_EQ(app_connect.get(), socket->_app_connect.get());
    ASSERT_NO_FATAL_FAILURE(echo());
    EXPECT_GE(socket->fd(), 0);
    socket->SetFailed();
}

TEST_F(UBShmServerTest, failed_server_allocation_cleans_resources_and_serves_tcp) {
    ASSERT_NO_FATAL_FAILURE(StartServer());
    ASSERT_NO_FATAL_FAILURE(ConnectPeer());

    // A valid Hello references absent remote SHM. Allocation creates a ring
    // and poller socket before mapping fails, exercising partial cleanup.
    std::string missing_name = "UBRING_missing_" + std::to_string(getpid());
    butil::fd_guard absent(shm_open(missing_name.c_str(), O_RDONLY, 0));
    ASSERT_LT(absent, 0);
    ASSERT_EQ(ENOENT, errno);
    brpc::ubring::UBShmHandshakeAdapter protocol;
    protocol.ConfigureClientHello(4 * 1024 * 1024, missing_name.c_str());
    std::string payload;
    ASSERT_EQ(brpc::handshake::STEP_OK, protocol.BuildHello(true, &payload));
    std::string hello;
    ASSERT_EQ(brpc::handshake::FRAME_OK, brpc::handshake::FrameCodec::Encode(
        protocol.HelloFrameSpec(), payload, &hello));
    ASSERT_TRUE(TransferUBTestBytes(peer, &hello[0], hello.size(), true));
    char reply[64];
    ASSERT_TRUE(TransferUBTestBytes(peer, reply, sizeof(reply), false));
    brpc::ubring::HelloMessage disabled{};
    disabled.Deserialize(reply + 2);
    ASSERT_EQ(0u, disabled.len);

    ASSERT_NO_FATAL_FAILURE(SendAndCheckUBFallbackRPC(peer, true, 101));
    auto* adapter = brpc::AdapterTransport::Get(server_socket.get());
    ASSERT_TRUE(WaitForUBCondition([&] {
        return adapter->handshake_phase() == brpc::handshake::FALLBACK_TCP;
    }));
    auto* transport = brpc::UBShmTransport::Get(server_socket.get());
    EXPECT_FALSE(transport->UpgradeActive());
    EXPECT_EQ(nullptr, transport->GetUBShmEp()->_ub_ring.load());
    EXPECT_EQ(brpc::INVALID_SOCKET_ID, transport->GetUBShmEp()->_poller_sid);
    EXPECT_EQ(brpc::ubring::UBR_DATA_FORMAT_NONE,
              transport->GetUBShmEp()->negotiated_data_format());
    ASSERT_NO_FATAL_FAILURE(SendAndCheckUBFallbackRPC(peer, false, 102));
    EXPECT_EQ(brpc::handshake::FALLBACK_TCP, adapter->handshake_phase());
    EXPECT_FALSE(server_socket->Failed());
}

TEST_F(UBShmEndpointTest, malformed_hello_releases_allocated_ring_and_poller) {
    brpc::SocketOptions options;
    options.socket_mode = brpc::SOCKET_MODE_UBRING;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
    BRPC_SCOPE_EXIT { socket->SetFailed(); };
    auto* transport = brpc::UBShmTransport::Get(socket.get());
    brpc::ubring::SHM local{};
    local.len = 4 * 1024 * 1024;
    const std::string name = "cleanup_" + std::to_string(getpid());
    ASSERT_EQ(0, transport->PrepareUpgradeResources(&local, name.c_str()));
    auto* ep = transport->GetUBShmEp();
    ASSERT_NE(nullptr, ep->_ub_ring.load());
    const brpc::SocketId poller = ep->_poller_sid;
    ASSERT_NE(brpc::INVALID_SOCKET_ID, poller);

    brpc::ubring::HelloMessage hello{};
    hello.msg_len = 64;
    hello.hello_ver = 3;
    hello.impl_ver = 1;
    hello.len = 4 * 1024 * 1024;
    memset(hello.shm_name, 'x', sizeof(hello.shm_name));
    char frame[64] = {'U', 'B'};
    hello.Serialize(frame + 2);
    butil::IOBuf source;
    source.append(frame, sizeof(frame));
    EXPECT_EQ(brpc::PARSE_ERROR_ABSOLUTELY_WRONG,
        brpc::handshake::GetUBShmHandshakeRegistration().server
            ->ExecuteServerHandshake(&source, socket.get()).error());
    EXPECT_EQ(brpc::handshake::FAILED,
              brpc::AdapterTransport::Get(socket.get())->handshake_phase());
    EXPECT_FALSE(transport->UpgradeActive());
    EXPECT_EQ(nullptr, ep->_ub_ring.load());
    EXPECT_EQ(brpc::INVALID_SOCKET_ID, ep->_poller_sid);
    brpc::SocketUniquePtr old_poller;
    EXPECT_NE(0, brpc::Socket::Address(poller, &old_poller));
    butil::fd_guard removed(shm_open(local.name, O_RDONLY, 0));
    EXPECT_LT(removed, 0);
    EXPECT_EQ(ENOENT, errno);
}

class UBShmHandshakeTest : public UBShmServerTest {
protected:
    void PrepareUntilAck(const char* prefix, int timeout_s) {
        ASSERT_NO_FATAL_FAILURE(StartServer());
        ASSERT_NO_FATAL_FAILURE(ConnectPeer(timeout_s));

        brpc::SocketOptions client_options;
        client_options.socket_mode = brpc::SOCKET_MODE_UBRING;
        brpc::SocketId client_id;
        ASSERT_EQ(0, brpc::Socket::Create(client_options, &client_id));
        ASSERT_EQ(0, brpc::Socket::Address(client_id, &client_socket));
        client_transport = brpc::UBShmTransport::Get(client_socket.get());
        local.len = 4 * 1024 * 1024;
        local.fd = peer;
        name = std::string(prefix) + std::to_string(getpid());
        ASSERT_EQ(0, client_transport->PrepareUpgradeResources(&local, name.c_str()));
        brpc::ubring::UBShmHandshakeAdapter protocol(
            brpc::ubring::PreferredDataFormatForShmType(brpc::ubring::GetShmType()));
        protocol.ConfigureClientHello(local);
        std::string payload;
        ASSERT_EQ(brpc::handshake::STEP_OK, protocol.BuildHello(true, &payload));
        std::string hello;
        ASSERT_EQ(brpc::handshake::FRAME_OK, brpc::handshake::FrameCodec::Encode(
            protocol.HelloFrameSpec(), payload, &hello));
        ASSERT_TRUE(TransferUBTestBytes(peer, &hello[0], hello.size(), true));
        char reply[64];
        ASSERT_TRUE(TransferUBTestBytes(peer, reply, sizeof(reply), false));
        server_hello.Deserialize(reply + 2);
        ASSERT_GT(server_hello.len, 0u);
        std::string extension_payload;
        ASSERT_EQ(brpc::handshake::STEP_OK,
                  protocol.BuildExtension(true, &extension_payload));
        std::string extension;
        ASSERT_EQ(brpc::handshake::FRAME_OK, brpc::handshake::FrameCodec::Encode(
            protocol.ExtensionFrameSpec(), extension_payload, &extension));
        ASSERT_TRUE(TransferUBTestBytes(peer, &extension[0], extension.size(), true));
        char extension_reply[brpc::ubring::HelloFormatExtension::WIRE_SIZE];
        ASSERT_TRUE(TransferUBTestBytes(peer, extension_reply,
                                       sizeof(extension_reply), false));
        adapter = brpc::AdapterTransport::Get(server_socket.get());
        ASSERT_TRUE(WaitForUBCondition([&] {
            return adapter->handshake_phase() == brpc::handshake::ACK_WAIT;
        }));
        format = protocol.local_format();
    }

    void WhilePassiveCloseIsPaused(const std::function<void()>& action) {
        using namespace brpc::ubring;
        auto* ep = brpc::UBShmTransport::Get(server_socket.get())->GetUBShmEp();
        UbrTrx* trx = ep->_ub_ring.load()->_trx;
        DeleteTimerSafe(trx->close_timer);
        struct {
            bthread::CountdownEvent entered;
            bthread::CountdownEvent resume;
        } callback;
        const itimerspec spec{{0, 0}, {0, 1000000}};
        const TimerId timer = TimerStart(&spec, [](void* arg) -> void* {
            auto* ctx = static_cast<decltype(callback)*>(arg);
            ctx->entered.signal();
            ctx->resume.wait();
            return nullptr;
        }, &callback, &trx->close_timer);
        ASSERT_TRUE(timer);
        std::thread closer;
        BRPC_SCOPE_EXIT {
            callback.resume.signal();
            if (closer.joinable()) {
                closer.join();
            }
            DeleteTimerSafe(timer);
        };
        ASSERT_EQ(0, callback.entered.timed_wait(butil::seconds_from_now(2)));
        closer = std::thread([&] {
            EXPECT_EQ(UBRING_OK, UBRing::UbrPassiveClearTrx(trx));
        });
        ASSERT_TRUE(WaitForUBCondition([&] {
            return trx->close_state.load(butil::memory_order_relaxed) ==
                   UBR_CLOSE_SECOND;
        }));
        action();
    }

    void TearDown() override {
        if (client_socket) {
            client_socket->SetFailed();
        }
        client_socket.reset();
        UBShmServerTest::TearDown();
    }

    brpc::SocketUniquePtr client_socket;
    brpc::ubring::SHM local{};
    brpc::ubring::HelloMessage server_hello{};
    std::string name;
    brpc::ubring::UbrDataFormat format;
    brpc::UBShmTransport* client_transport = nullptr;
    brpc::AdapterTransport* adapter = nullptr;
};

TEST_F(UBShmHandshakeTest, shared_memory_rpc_waits_for_final_tcp_ack) {
    ASSERT_NO_FATAL_FAILURE(PrepareUntilAck("ack_race_", 5));
    ASSERT_EQ(0, client_transport->NegotiateUpgradeResources(
        &local, name.c_str(), server_hello.len, format));

    test::EchoRequest request;
    request.set_message("RPC queued before the final ACK");
    brpc::Controller cntl;
    butil::IOBuf body;
    brpc::policy::SerializeRpcRequest(&body, &cntl, &request);
    butil::IOBuf packet;
    brpc::policy::PackRpcRequest(&packet, nullptr, 201,
        test::EchoService::descriptor()->FindMethodByName("Echo"),
        &cntl, body, nullptr);
    ASSERT_FALSE(cntl.Failed());
    const std::string bytes = packet.to_string();
    iovec data{const_cast<char*>(bytes.data()), bytes.size()};
    auto* client_ring = client_transport->GetUBShmEp()->_ub_ring.load();
    ASSERT_EQ(static_cast<ssize_t>(bytes.size()), client_ring->UbrTrxWritev(&data, 1));

    auto* server_ep = brpc::UBShmTransport::Get(server_socket.get())->GetUBShmEp();
    EXPECT_FALSE(server_ep->_receive_events_started.load(butil::memory_order_acquire));
    // Invoke a would-be early poll synchronously while ACK is deliberately
    // withheld. It must not feed PRPC bytes into the TCP handshake context.
    ASSERT_NE(nullptr, server_socket->parsing_context());
    brpc::ubring::UBShmEndpoint::PollIn(
        server_ep, server_socket.get(), server_ep->_ub_ring.load(), EPOLLIN);
    EXPECT_EQ(brpc::handshake::ACK_WAIT, adapter->handshake_phase());
    EXPECT_FALSE(server_socket->Failed());

    uint32_t ack = butil::HostToNet32(1);
    ASSERT_TRUE(TransferUBTestBytes(peer, &ack, sizeof(ack), true));
    // No second SHM write: registering level-triggered receive polling must
    // pick up the request that was already queued before the ACK.
    butil::IOPortal response;
    ASSERT_TRUE(WaitForUBCondition([&] {
        const ssize_t n = response.append_from_reader(client_ring, 65536);
        if (n < 0 && errno != EAGAIN && errno != EINTR) {
            return true;
        }
        if (response.size() < 12) {
            return false;
        }
        uint8_t header[12];
        response.copy_to(header, sizeof(header));
        uint32_t total_size;
        memcpy(&total_size, header + 4, sizeof(total_size));
        return response.size() >= 12 + butil::NetToHost32(total_size);
    }));
    const std::string received = response.to_string();
    ASSERT_GE(received.size(), 12u);
    ASSERT_EQ(0, memcmp(received.data(), "PRPC", 4));
    uint32_t meta_size;
    memcpy(&meta_size, received.data() + 8, sizeof(meta_size));
    meta_size = butil::NetToHost32(meta_size);
    ASSERT_LE(meta_size, received.size() - 12);
    brpc::policy::RpcMeta meta;
    ASSERT_TRUE(meta.ParseFromArray(received.data() + 12, meta_size));
    EXPECT_EQ(201u, meta.correlation_id());
    EXPECT_EQ(0, meta.response().error_code());
    test::EchoResponse echo;
    ASSERT_TRUE(echo.ParseFromArray(received.data() + 12 + meta_size,
                                   received.size() - 12 - meta_size));
    EXPECT_EQ(request.message(), echo.message());
    EXPECT_EQ(brpc::handshake::ESTABLISHED, adapter->handshake_phase());
    EXPECT_TRUE(server_ep->_receive_events_started.load(butil::memory_order_acquire));
    client_transport->DeactivateUpgrade();
}

TEST_F(UBShmServerTest, tcp_rpc_prevents_subsequent_upgrade) {
    ASSERT_NO_FATAL_FAILURE(StartServer());
    ASSERT_NO_FATAL_FAILURE(ConnectPeer());
    ASSERT_NO_FATAL_FAILURE(SendAndCheckUBFallbackRPC(peer, false, 101));
    auto* adapter = brpc::AdapterTransport::Get(server_socket.get());
    ASSERT_EQ(brpc::handshake::FALLBACK_TCP, adapter->handshake_phase());

    butil::IOBuf late_hello;
    late_hello.append("UB", 2);
    EXPECT_EQ(brpc::PARSE_ERROR_TRY_OTHERS, brpc::policy::ParseTransportHandshake(
        &late_hello, server_socket.get(), false, nullptr).error());
    EXPECT_EQ("UB", late_hello.to_string());
}

TEST_F(UBShmHandshakeTest, passive_close_recycles_owning_socket_and_ring) {
    using namespace brpc::ubring;
    const int delay = FLAGS_ub_flying_io_timeout_s;
    FLAGS_ub_flying_io_timeout_s = 1;
    BRPC_SCOPE_EXIT { FLAGS_ub_flying_io_timeout_s = delay; };
    ASSERT_NO_FATAL_FAILURE(PrepareUntilAck("passive_close_", 6));
    ASSERT_EQ(0, client_transport->NegotiateUpgradeResources(
        &local, name.c_str(), server_hello.len, format));
    uint32_t ack = butil::HostToNet32(1);
    ASSERT_TRUE(TransferUBTestBytes(peer, &ack, sizeof(ack), true));
    ASSERT_TRUE(WaitForUBCondition([&] {
        return adapter->handshake_phase() == brpc::handshake::ESTABLISHED;
    }));

    auto* ep = brpc::UBShmTransport::Get(server_socket.get())->GetUBShmEp();
    ASSERT_EQ(UBRING_OK, UBRing::UbrPassiveClearTrx(ep->_ub_ring.load()->_trx));
    EXPECT_TRUE(server_socket->Failed());
    server_socket.reset();
    ASSERT_TRUE(WaitForUBCondition([] {
        std::lock_guard<pthread_mutex_t> lock(UBRingManager::g_ubr_trx_mgr_mtx);
        return UBRingManager::g_ubr_mgr.trx_num <= 1;
    }));
    client_transport->DeactivateUpgrade();
}

TEST_F(UBShmHandshakeTest, old_passive_close_cannot_fail_revived_socket) {
    using namespace brpc::ubring;
    GFLAGS_NAMESPACE::FlagSaver saved_flags;
    FLAGS_ub_flying_io_timeout_s = 1;
    ASSERT_NO_FATAL_FAILURE(PrepareUntilAck("revived_owner_", 6));
    ASSERT_EQ(0, client_transport->NegotiateUpgradeResources(
        &local, name.c_str(), server_hello.len, format));
    uint32_t ack = butil::HostToNet32(1);
    ASSERT_TRUE(TransferUBTestBytes(peer, &ack, sizeof(ack), true));
    ASSERT_TRUE(WaitForUBCondition([&] {
        return adapter->handshake_phase() == brpc::handshake::ESTABLISHED;
    }));

    butil::fd_guard replacement_peer;
    ASSERT_NO_FATAL_FAILURE(WhilePassiveCloseIsPaused([&] {
        ASSERT_EQ(0, server_socket->SetFailed());
        // Model the health-check reset after the old close claims the ring.
        server_socket->_is_hc_related_ref_held = true;
        const int reset = server_socket->WaitAndReset(1);
        server_socket->_is_hc_related_ref_held = false;
        ASSERT_EQ(0, reset);
        server_socket->Revive(1);
        int fds[2];
        ASSERT_EQ(0, socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
        butil::fd_guard replacement(fds[0]);
        replacement_peer.reset(fds[1]);
        ASSERT_EQ(0, server_socket->ResetFileDescriptor(replacement));
        replacement.release();
    }));
    EXPECT_FALSE(server_socket->Failed());
    server_socket->SetFailed();
    client_transport->DeactivateUpgrade();
}

TEST_F(UBShmServerTest, upgraded_client_receives_shared_memory_rpc_responses) {
    ASSERT_NO_FATAL_FAILURE(StartServer());
    {
        brpc::Channel channel;
        brpc::ChannelOptions options;
        options.socket_mode = brpc::SOCKET_MODE_UBRING;
        options.timeout_ms = 5000;
        ASSERT_EQ(0, channel.Init(server.listen_address(), &options));
        test::EchoService_Stub stub(&channel);
        for (int i = 0; i < 2; ++i) {
            brpc::Controller cntl;
            test::EchoRequest request;
            request.set_message(std::string(1024, 'a' + i));
            test::EchoResponse response;
            stub.Echo(&cntl, &request, &response, nullptr);
            ASSERT_FALSE(cntl.Failed()) << cntl.ErrorText();
            EXPECT_EQ(request.message(), response.message());
        }
        std::vector<brpc::SocketId> ids;
        server._am->ListConnections(&ids);
        ASSERT_EQ(1u, ids.size());
        brpc::SocketUniquePtr socket;
        ASSERT_EQ(0, brpc::Socket::Address(ids[0], &socket));
        EXPECT_EQ(brpc::handshake::ESTABLISHED,
                  brpc::AdapterTransport::Get(socket.get())->handshake_phase());
        EXPECT_TRUE(brpc::UBShmTransport::Get(socket.get())->UpgradeActive());
        EXPECT_EQ(brpc::ubring::UBR_DATA_FORMAT_IPC_V2,
                  brpc::UBShmTransport::Get(socket.get())->GetUBShmEp()
                      ->negotiated_data_format());
    }
    server.Stop(0);
    server.Join();
}

TEST(UBShmTagDeathTest, first_rpc_receives_on_a_different_tag) {
    const std::string saved = GTEST_FLAG_GET(death_test_style);
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    BRPC_SCOPE_EXIT { GTEST_FLAG_SET(death_test_style, saved); };
    EXPECT_EXIT({
        alarm(15);
        FLAGS_task_group_ntags = 2;
        [] {
            UBFallbackEchoService service;
            brpc::Server server;
            ASSERT_EQ(0, server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE));
            brpc::ServerOptions server_options;
            server_options.socket_mode = brpc::SOCKET_MODE_UBRING;
            ASSERT_EQ(0, server.Start("127.0.0.1:0", &server_options));
            brpc::Channel channel;
            brpc::ChannelOptions options;
            options.socket_mode = brpc::SOCKET_MODE_UBRING;
            options.timeout_ms = 3000;
            options.max_retry = 0;
            ASSERT_EQ(0, bthread_self_tag());
            ASSERT_EQ(0, channel.Init(server.listen_address(), &options));

            auto echo = [](void* arg) -> void* {
                auto* channel = static_cast<brpc::Channel*>(arg);
                EXPECT_EQ(1, bthread_self_tag());
                brpc::Controller cntl;
                test::EchoRequest request;
                test::EchoResponse response;
                request.set_message("UBSHM across tags");
                test::EchoService_Stub(channel).Echo(&cntl, &request, &response, nullptr);
                EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
                EXPECT_EQ(request.message(), response.message());
                brpc::SocketUniquePtr socket;
                if (brpc::Socket::Address(cntl._single_server_id, &socket) == 0) {
                    EXPECT_EQ(1, socket->_io_event.bthread_tag());
                    EXPECT_TRUE(brpc::UBShmTransport::Get(socket.get())->UpgradeActive());
                    socket->SetFailed();
                } else {
                    ADD_FAILURE() << "Cannot address the UBSHM client socket";
                }
                return nullptr;
            };
            bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
            attr.tag = 1;
            bthread_t tid;
            ASSERT_EQ(0, bthread_start_background(&tid, &attr, echo, &channel));
            ASSERT_EQ(0, bthread_join(tid, nullptr));
            server.Stop(0);
            server.Join();
        }();
        _exit(::testing::Test::HasFailure() ? 1 : 0);
    }, ::testing::ExitedWithCode(0), "");
}

// The receive paths (UbrTrxRecvBlockMode / StartReadv) read `msg_len' and
// `cur_index' out of a chunk header the remote peer writes into the ring, then
// copy `msg_len - cur_index' bytes from the 60-byte `payload.inner'. A peer
// that writes msg_len > 60, or cur_index > msg_len (which underflows the
// uint8_t subtraction), makes that copy over-read the payload into adjacent
// shared memory. IsRecvChunkHeaderValid is the guard both paths now apply.
TEST(UBRingRecvChunkHeaderTest, reject_out_of_range_len_and_index) {
    using brpc::ubring::UBRing;
    // Legitimate values a well-formed peer produces: full payload, partial
    // consume, and the fully-consumed boundary.
    EXPECT_TRUE(UBRing::IsRecvChunkHeaderValid(UBR_MSG_PAYLOAD_LEN, 0));
    EXPECT_TRUE(UBRing::IsRecvChunkHeaderValid(10, 5));
    EXPECT_TRUE(UBRing::IsRecvChunkHeaderValid(0, 0));
    EXPECT_TRUE(UBRing::IsRecvChunkHeaderValid(UBR_MSG_PAYLOAD_LEN,
                                               UBR_MSG_PAYLOAD_LEN));
    // msg_len past the payload capacity -> over-read source.
    EXPECT_FALSE(UBRing::IsRecvChunkHeaderValid(UBR_MSG_PAYLOAD_LEN + 1, 0));
    EXPECT_FALSE(UBRing::IsRecvChunkHeaderValid(255, 0));
    // cur_index past msg_len -> `msg_len - cur_index' underflows to a large
    // uint8_t.
    EXPECT_FALSE(UBRing::IsRecvChunkHeaderValid(0, 1));
    EXPECT_FALSE(UBRing::IsRecvChunkHeaderValid(10, 20));
}

// A crafted chunk laid out exactly like one in the ring: the guard rejects it
// so the recv loop never reaches the over-reading memcpy.
TEST(UBRingRecvChunkHeaderTest, crafted_chunk_is_rejected) {
    brpc::ubring::UbrMsgFormat chunk;
    memset(&chunk, 0xAB, sizeof(chunk));
    chunk.header[UBR_MSG_LEN_INDEX] = 255;  // peer claims 255 bytes in a 60-byte payload
    chunk.header[UBR_MSG_CUR_INDEX] = 0;
    EXPECT_FALSE(brpc::ubring::UBRing::IsRecvChunkHeaderValid(
        chunk.header[UBR_MSG_LEN_INDEX], chunk.header[UBR_MSG_CUR_INDEX]));

    chunk.header[UBR_MSG_LEN_INDEX] = UBR_MSG_PAYLOAD_LEN;
    chunk.header[UBR_MSG_CUR_INDEX] = 0;
    EXPECT_TRUE(brpc::ubring::UBRing::IsRecvChunkHeaderValid(
        chunk.header[UBR_MSG_LEN_INDEX], chunk.header[UBR_MSG_CUR_INDEX]));
}

TEST_F(UBShmHandshakeTest, negative_ack_after_server_allocation_serves_tcp_without_delay) {
    ASSERT_NO_FATAL_FAILURE(PrepareUntilAck("negative_ack_", 1));

    ASSERT_NO_FATAL_FAILURE(SendAndCheckUBFallbackRPC(peer, true, 301));
    EXPECT_EQ(brpc::handshake::FALLBACK_TCP, adapter->handshake_phase());
    auto* ep = brpc::UBShmTransport::Get(server_socket.get())->GetUBShmEp();
    EXPECT_EQ(nullptr, ep->_ub_ring.load());
    EXPECT_EQ(brpc::INVALID_SOCKET_ID, ep->_poller_sid);
    ASSERT_NO_FATAL_FAILURE(SendAndCheckUBFallbackRPC(peer, false, 302));
    client_transport->DeactivateUpgrade();
}

TEST_F(UBShmHandshakeTest, disconnect_before_ack_reclaims_uncommitted_ring) {
    using namespace brpc::ubring;
    ASSERT_NO_FATAL_FAILURE(PrepareUntilAck("ack_disconnect_", 2));
    {
        std::lock_guard<pthread_mutex_t> lock(UBRingManager::g_ubr_trx_mgr_mtx);
        ASSERT_EQ(2u, UBRingManager::g_ubr_mgr.trx_num);
    }

    // The client has not mapped the server ring or started its close timer.
    peer.reset(-1);
    ASSERT_TRUE(WaitForUBCondition([&] { return server_socket->Failed(); }));
    server_socket.reset();
    ASSERT_TRUE(WaitForUBCondition([] {
        std::lock_guard<pthread_mutex_t> lock(UBRingManager::g_ubr_trx_mgr_mtx);
        return UBRingManager::g_ubr_mgr.trx_num == 1;
    }));
    client_transport->DeactivateUpgrade();
}

TEST_F(UBShmHandshakeTest, pending_passive_close_preserves_tcp_after_negative_ack) {
    ASSERT_NO_FATAL_FAILURE(PrepareUntilAck("pending_close_", 2));
    const uint64_t fd_version = server_socket->fd_version();
    ASSERT_NO_FATAL_FAILURE(WhilePassiveCloseIsPaused([&] {
        ASSERT_NO_FATAL_FAILURE(SendAndCheckUBFallbackRPC(peer, true, 303));
        ASSERT_EQ(brpc::handshake::FALLBACK_TCP, adapter->handshake_phase());
    }));

    EXPECT_FALSE(server_socket->Failed());
    EXPECT_TRUE(server_socket->HasFileDescriptorVersion(fd_version));
    ASSERT_NO_FATAL_FAILURE(SendAndCheckUBFallbackRPC(peer, false, 304));
    client_transport->DeactivateUpgrade();
}

TEST_F(UBShmHandshakeTest, positive_ack_cannot_commit_a_closing_ring) {
    ASSERT_NO_FATAL_FAILURE(PrepareUntilAck("closing_ack_", 2));
    ASSERT_EQ(0, client_transport->NegotiateUpgradeResources(
        &local, name.c_str(), server_hello.len, format));
    ASSERT_NO_FATAL_FAILURE(WhilePassiveCloseIsPaused([&] {
        uint32_t ack = butil::HostToNet32(1);
        ASSERT_TRUE(TransferUBTestBytes(peer, &ack, sizeof(ack), true));
        ASSERT_TRUE(WaitForUBCondition([&] {
            return adapter->handshake_phase() == brpc::handshake::FAILED;
        }));
        EXPECT_FALSE(brpc::UBShmTransport::Get(server_socket.get())->UpgradeActive());
    }));
    client_transport->DeactivateUpgrade();
}

#if defined(OS_LINUX)
TEST_F(UBShmEndpointTest, cancel_waits_for_callback_before_releasing_descriptor) {
    using namespace brpc::ubring;
    struct Context {
        bthread::CountdownEvent entered;
        bthread::CountdownEvent release;
    } context;
    itimerspec spec{};
    spec.it_value.tv_nsec = 1;
    const TimerId timer = TimerStart(&spec, [](void* arg) -> void* {
        auto* ctx = static_cast<Context*>(arg);
        ctx->entered.signal();
        ctx->release.wait();
        return nullptr;
    }, &context);
    ASSERT_TRUE(timer);
    bool released = false;
    BRPC_SCOPE_EXIT {
        if (!released) { context.release.signal(); }
        DeleteTimerSafe(timer);
    };
    ASSERT_EQ(0, context.entered.timed_wait(butil::milliseconds_from_now(1000)));
    bthread::CountdownEvent cancel_started;
    bthread::CountdownEvent canceled;
    std::thread cancel([&] {
        cancel_started.signal();
        DeleteTimerSafe(timer);
        canceled.signal();
    });
    cancel_started.wait();
    const int wait_result = canceled.timed_wait(butil::milliseconds_from_now(100));
    spec.it_value.tv_nsec = 0;
    spec.it_value.tv_sec = 10;
    const TimerId replacement = TimerStart(&spec, [](void*) -> void* {
        return nullptr;
    }, nullptr);
    context.release.signal();
    released = true;
    cancel.join();
    EXPECT_EQ(ETIMEDOUT, wait_result);
    EXPECT_NE(timer.fd, replacement.fd);
    EXPECT_GE(fcntl(replacement.fd, F_GETFD), 0);
    DeleteTimerSafe(replacement);
}

TEST_F(UBShmEndpointTest, callback_can_cancel_its_own_periodic_timer) {
    using namespace brpc::ubring;
    struct Context {
        bthread::CountdownEvent ready;
        bthread::CountdownEvent done;
        TimerId timer;
    } context;
    itimerspec spec{};
    spec.it_value.tv_nsec = 1;
    spec.it_interval.tv_sec = 10;
    context.timer = TimerStart(&spec, [](void* arg) -> void* {
        auto* ctx = static_cast<Context*>(arg);
        ctx->ready.wait();
        DeleteTimerSafe(ctx->timer);
        ctx->done.signal();
        return nullptr;
    }, &context);
    ASSERT_TRUE(context.timer);
    context.ready.signal();
    EXPECT_EQ(0, context.done.timed_wait(butil::milliseconds_from_now(1000)));
    DeleteTimerSafe(context.timer);
    EXPECT_EQ(-1, fcntl(context.timer.fd, F_GETFD));
}
#endif


namespace {
struct UbsCleanupState {
    uint8_t local = 0;
    uint8_t remote = 0;
    std::atomic<int> unmap_error{UBSM_ERR_NET};
    std::atomic<int> deallocate_error{0};
    std::atomic<int> unmaps{0};
    std::atomic<int> remote_unmaps{0};
    std::atomic<int> deallocates{0};
    std::atomic<int> finalizes{0};
    int generation = 1;
    bool shm_exists = true;
    int allocations = 0;
    int map_error = 0;
    uint8_t* mappings[2] = {};
    int map_count = 0;
    int fault_stage = -1;
    std::atomic<bool> block_unmap{false};
    std::atomic<bool> in_unmap{false};
    std::atomic<bool> finalized_during_unmap{false};
    bthread::CountdownEvent entered;
    bthread::CountdownEvent resume;
};
UbsCleanupState* ubs_cleanup = nullptr;
}

class UbsCleanupTest : public UBShmEndpointTest {
protected:
    void SetUp() override {
        using namespace brpc::ubring;
        UBShmEndpointTest::SetUp();
        saved_type = GetShmType();
        saved_list = g_shm_list;
        saved_unmap = ubsmem_shmem_unmap;
        saved_deallocate = ubsmem_shmem_deallocate;
        saved_finalize = ubsmem_finalize;
        saved_allocate = ubsmem_shmem_allocate;
        saved_map = ubsmem_shmem_map;
        saved_lookup = ubsmem_shmem_lookup;
        ubsmem_shmem_lookup = UbsLookupActualSize;
        saved_delay = FLAGS_ub_flying_io_timeout_s;
        list = new ShmList;
        ASSERT_NE(nullptr, list);
        ASSERT_EQ(0, pthread_mutex_init(&list->shm_lock, nullptr));
        g_shm_list = list;
        FLAGS_ub_flying_io_timeout_s = 1;
        ubs_cleanup = &state;
        SetShmType(SHM_TYPE_UBS);
        ubsmem_shmem_unmap = [](void* address, size_t) {
            auto& state = *ubs_cleanup;
            ++state.unmaps;
            if (address == &state.remote) {
                ++state.remote_unmaps;
            }
            if (state.block_unmap.load()) {
                state.in_unmap.store(true);
                state.entered.signal();
                state.resume.wait();
                state.in_unmap.store(false);
            }
            return state.unmap_error.load();
        };
        ubsmem_shmem_deallocate = [](const char*) {
            ++ubs_cleanup->deallocates;
            const int error = ubs_cleanup->deallocate_error.load();
            if (error == 0) {
                ubs_cleanup->shm_exists = false;
            }
            return error;
        };
        ubsmem_shmem_allocate = [](const char*, const char*, size_t, mode_t, uint64_t) {
            auto& state = *ubs_cleanup;
            ++state.allocations;
            if (state.shm_exists) {
                return static_cast<int>(UBSM_ERR_ALREADY_EXIST);
            }
            state.shm_exists = true;
            ++state.generation;
            return 0;
        };
        ubsmem_shmem_map = [](void*, size_t, int, int, const char*, off_t, void** address) {
            *address = &ubs_cleanup->remote;
            return ubs_cleanup->map_error;
        };
        ubsmem_finalize = []() {
            ++ubs_cleanup->finalizes;
            ubs_cleanup->finalized_during_unmap.store(
                ubs_cleanup->in_unmap.load());
            return 0;
        };
    }
    void TearDown() override {
        using namespace brpc::ubring;
        UBRingManager::UbrMgrFini();
        if (g_shm_list != nullptr) {
            DestroyShmCleanup(g_shm_list);
        }
        g_shm_list = saved_list;
        FLAGS_ub_flying_io_timeout_s = saved_delay;
        ubsmem_shmem_unmap = saved_unmap;
        ubsmem_shmem_deallocate = saved_deallocate;
        ubsmem_finalize = saved_finalize;
        ubsmem_shmem_allocate = saved_allocate;
        ubsmem_shmem_map = saved_map;
        ubsmem_shmem_lookup = saved_lookup;
        SetShmType(saved_type);
        ubs_cleanup = nullptr;
        UBShmEndpointTest::TearDown();
    }
    brpc::ubring::SHM Mapping(bool remote = false) {
        brpc::ubring::SHM shm{};
        shm.addr = remote ? &state.remote : &state.local;
        shm.len = 4 * 1024 * 1024;
        strcpy(shm.name, remote ? "ubs_remote" : "ubs_local");
        return shm;
    }
    uint32_t TransactionCount() {
        using namespace brpc::ubring;
        std::lock_guard<pthread_mutex_t> lock(UBRingManager::g_ubr_trx_mgr_mtx);
        return UBRingManager::g_ubr_mgr.trx_num;
    }
    UbsCleanupState state;
    brpc::ubring::ShmList* list = nullptr;
    brpc::ubring::ShmList* saved_list = nullptr;
    int saved_delay = 0;
    brpc::ubring::SHM_TYPE saved_type;
    decltype(brpc::ubring::ubsmem_shmem_unmap) saved_unmap;
    decltype(brpc::ubring::ubsmem_shmem_deallocate) saved_deallocate;
    decltype(brpc::ubring::ubsmem_finalize) saved_finalize;
    decltype(brpc::ubring::ubsmem_shmem_allocate) saved_allocate;
    decltype(brpc::ubring::ubsmem_shmem_map) saved_map;
    decltype(brpc::ubring::ubsmem_shmem_lookup) saved_lookup;
};

TEST_F(UbsCleanupTest, abort_hands_off_resources_before_reusing_transaction_slot) {
    using namespace brpc::ubring;
    UBRing ring;
    ASSERT_EQ(UBRING_OK, UBRingManager::AcquireUbrTrxFromMgr(&ring._trx));
    UbrTrx* old_trx = ring._trx;
    BRPC_SCOPE_EXIT {
        if (ring._trx != nullptr) {
            ring.ReleaseTrx();
        }
    };
    old_trx->local_shm = Mapping();
    UbrEventQMsg event{};
    event.flag = UBR_STATE_CONNECTED;
    old_trx->ubr_tx.local_tx_event_q.addr = reinterpret_cast<uint8_t*>(&event);
    state.block_unmap.store(true);
    bthread::CountdownEvent returned;
    RETURN_CODE result = UBRING_ERR;
    std::thread abort([&] {
        result = ring.UbrTrxAbort();
        returned.signal();
    });
    EXPECT_EQ(0, state.entered.timed_wait(butil::milliseconds_from_now(1000)));
    EXPECT_EQ(0, returned.timed_wait(butil::milliseconds_from_now(1000)));
    EXPECT_EQ(1u, TransactionCount());
    state.block_unmap.store(false);
    state.resume.signal();
    abort.join();
    ASSERT_EQ(UBRING_OK, result);
    EXPECT_EQ(nullptr, ring._trx);
    ASSERT_TRUE(WaitForUBCondition([&] { return TransactionCount() == 0; }));
    ASSERT_EQ(1u, list->size);

    UBRing replacement;
    ASSERT_EQ(UBRING_OK, UBRingManager::AcquireUbrTrxFromMgr(&replacement._trx));
    BRPC_SCOPE_EXIT { replacement.ReleaseTrx(); };
    EXPECT_EQ(old_trx, replacement._trx);
    state.unmap_error.store(0);
    UbsShmCallback(list);
    EXPECT_EQ(0u, list->size);
    EXPECT_EQ(1, state.deallocates.load());
    EXPECT_EQ(1u, UBRingManager::g_ubr_mgr.trx_num);
    EXPECT_EQ(1, ATOMIC_LOAD(replacement._trx->ref_count));
}

TEST_F(UbsCleanupTest, passive_cleanup_retries_both_mappings_independently) {
    using namespace brpc::ubring;
    UBRing ring;
    ASSERT_EQ(UBRING_OK, UBRingManager::AcquireUbrTrxFromMgr(&ring._trx));
    ring._trx->local_shm = Mapping();
    ring._trx->remote_shm = Mapping(true);
    ring._trx->close_state = UBR_CLOSE_SECOND;
    ring._trx->ref_count = 2;
    UBRing::UbrAsynClearCallback(ring._trx);
    ASSERT_EQ(UBRING_OK, ring.UbrTrxClose());
    EXPECT_EQ(0u, UBRingManager::g_ubr_mgr.trx_num);
    EXPECT_EQ(1, state.remote_unmaps.load());
    ASSERT_EQ(2u, list->size);
    // A completed remote task is removed even while the local task still fails.
    state.unmap_error.store(0);
    state.deallocate_error.store(UBSM_ERR_NET);
    ubsmem_shmem_deallocate = [](const char* name) {
        ++ubs_cleanup->deallocates;
        return strcmp(name, "ubs_local") == 0
            ? ubs_cleanup->deallocate_error.load() : 0;
    };
    UbsShmCallback(list);
    EXPECT_EQ(1u, list->size);
    state.deallocate_error.store(0);
    UbsShmCallback(list);
    EXPECT_EQ(0u, list->size);
    EXPECT_EQ(4, state.unmaps.load());
    EXPECT_EQ(2, state.deallocates.load());
}

TEST_F(UbsCleanupTest, transaction_unmap_leaves_the_timer_thread_available) {
    using namespace brpc::ubring;
    UBRing ring;
    ASSERT_EQ(UBRING_OK, UBRingManager::AcquireUbrTrxFromMgr(&ring._trx));
    BRPC_SCOPE_EXIT { ring.UbrTrxClose(); };
    ring._trx->remote_shm = Mapping(true);
    ring._trx->close_state = UBR_CLOSE_SECOND;
    ATOMIC_ADD(ring._trx->ref_count, 1);

    FLAGS_ub_flying_io_timeout_s = 0;
    state.unmap_error.store(0);
    state.block_unmap.store(true);
    bool resumed = false;
    BRPC_SCOPE_EXIT {
        if (!resumed) {
            state.resume.signal();
        }
        EXPECT_TRUE(WaitForUBCondition([&] {
            return ATOMIC_LOAD(ring._trx->ref_count) == 1;
        }));
    };
    ASSERT_EQ(UBRING_OK, UBRing::UbrAddAsynClearTimer(ring._trx));
    ASSERT_EQ(0, state.entered.timed_wait(butil::milliseconds_from_now(1000)));

    bthread::CountdownEvent fired;
    itimerspec spec{};
    spec.it_value.tv_nsec = MSEC_TO_NSEC;
    const TimerId timer = TimerStart(&spec, [](void* arg) -> void* {
        static_cast<bthread::CountdownEvent*>(arg)->signal();
        return nullptr;
    }, &fired);
    ASSERT_TRUE(timer);
    const int rc = fired.timed_wait(butil::milliseconds_from_now(1000));
    EXPECT_EQ(0, rc);
    if (rc != 0) {
        state.resume.signal();
        resumed = true;
        fired.wait();
    }
}

TEST_F(UbsCleanupTest, retry_resumes_at_deallocate_and_accepts_already_deleted_names) {
    using namespace brpc::ubring;
    state.unmap_error.store(0);
    state.deallocate_error.store(UBSM_ERR_IN_USING);
    SHM shm = Mapping();
    ASSERT_EQ(UBRING_OK, UbsShmLocalFree(&shm));
    EXPECT_EQ(nullptr, shm.addr);
    UbsShmCallback(list);
    EXPECT_EQ(1u, list->size);
    state.deallocate_error.store(UBSM_ERR_NOT_FOUND);
    UbsShmCallback(list);
    EXPECT_EQ(0u, list->size);
    EXPECT_EQ(1, state.unmaps.load());
    EXPECT_EQ(3, state.deallocates.load());
}

TEST_F(UbsCleanupTest, split_release_handles_both_orders) {
    using namespace brpc::ubring;
    state.shm_exists = false;
    state.unmap_error.store(0);
    for (bool unmap_first : {true, false}) {
        SHM shm = Mapping();
        ASSERT_EQ(UBRING_OK, ShmLocalMalloc(&shm));
        ASSERT_EQ(UBRING_OK, unmap_first ? ShmMunmap(&shm) : ShmFree(&shm));
        ASSERT_EQ(UBRING_OK, unmap_first ? ShmFree(&shm) : ShmMunmap(&shm));
        EXPECT_EQ(nullptr, shm.addr);
        EXPECT_FALSE(state.shm_exists);
    }
    EXPECT_EQ(2, state.unmaps.load());
    EXPECT_EQ(2, state.deallocates.load());
}

TEST_F(UbsCleanupTest, retry_drains_distinct_names_once) {
    using namespace brpc::ubring;
    for (int i = 0; i < 128; ++i) {
        SHM shm = Mapping();
        snprintf(shm.name, sizeof(shm.name), "retry_%d", i);
        ASSERT_EQ(UBRING_OK, UbsShmRemoteFree(&shm));
    }
    EXPECT_EQ(128u, list->tasks.size());
    state.unmap_error.store(0);
    UbsShmCallback(list);
    EXPECT_TRUE(list->tasks.empty());
    EXPECT_EQ(256, state.unmaps.load());
}

TEST_F(UbsCleanupTest, deferred_cleanup_drains_and_reuses_queue) {
    using namespace brpc::ubring;
    const auto before = TransactionCount();
    for (int round = 0; round < 2; ++round) {
        for (int delay : {20000, 30000, 0, 25000}) {
            UbrTrx* trx = nullptr;
            ASSERT_EQ(UBRING_OK, UBRingManager::AcquireUbrTrxFromMgr(&trx));
            UBRingManager::ScheduleCleanup(trx, delay);
        }
        for (int i = 0; i < 200 && TransactionCount() != before; ++i) {
            usleep(10000);
        }
        ASSERT_EQ(before, TransactionCount());
    }
}

TEST_F(UbsCleanupTest, retry_unmaps_a_reused_address_before_deallocation) {
    using namespace brpc::ubring;
    state.unmap_error.store(0);
    state.deallocate_error.store(UBSM_ERR_IN_USING);
    SHM original = Mapping();
    SHM remapped = original;
    ASSERT_EQ(UBRING_OK, UbsShmLocalFree(&original));
    ASSERT_EQ(1u, list->size);
    ASSERT_EQ(1, state.unmaps.load());
    ASSERT_EQ(UBRING_OK, UbsShmRemoteFree(&remapped));
    state.deallocate_error.store(0);
    UbsShmCallback(list);
    EXPECT_EQ(0u, list->size);
    EXPECT_EQ(2, state.unmaps.load());
    EXPECT_EQ(2, state.deallocates.load());
}

TEST_F(UbsCleanupTest, remote_retry_keeps_distinct_mappings_and_never_deallocates) {
    using namespace brpc::ubring;
    SHM first = Mapping();
    SHM second = Mapping(true);
    strcpy(second.name, first.name);
    ASSERT_EQ(UBRING_OK, UbsShmRemoteFree(&first));
    ASSERT_EQ(UBRING_OK, UbsShmRemoteFree(&second));
    ASSERT_EQ(2u, list->size);
    state.unmap_error.store(0);
    UbsShmCallback(list);
    EXPECT_EQ(0u, list->size);
    EXPECT_EQ(4, state.unmaps.load());
    EXPECT_EQ(0, state.deallocates.load());
}

TEST_F(UbsCleanupTest, duplicate_handoff_preserves_completed_operations) {
    using namespace brpc::ubring;
    SHM remote = Mapping();
    SHM local = remote;
    ASSERT_EQ(UBRING_OK, UbsShmRemoteFree(&remote));
    state.unmap_error.store(0);
    ASSERT_EQ(UBRING_OK, UbsShmLocalFree(&local));
    EXPECT_EQ(1u, list->size);
    EXPECT_EQ(1, state.unmaps.load());
    UbsShmCallback(list);
    EXPECT_EQ(0u, list->size);
    EXPECT_EQ(2, state.unmaps.load());
    EXPECT_EQ(1, state.deallocates.load());
}

TEST_F(UbsCleanupTest, rejected_handoff_keeps_a_cleanup_reference_and_retries) {
    using namespace brpc::ubring;
    UBRing ring;
    ASSERT_EQ(UBRING_OK, UBRingManager::AcquireUbrTrxFromMgr(&ring._trx));
    UbrTrx* trx = ring._trx;
    trx->local_shm = Mapping();
    UbrEventQMsg event{};
    event.flag = UBR_STATE_CONNECTED;
    trx->ubr_tx.local_tx_event_q.addr = reinterpret_cast<uint8_t*>(&event);
    g_shm_list = nullptr;
    ubsmem_shmem_unmap = [](void*, size_t) {
        auto& state = *ubs_cleanup;
        if (++state.unmaps == 2) {
            state.entered.signal();
            state.resume.wait();
        }
        return state.unmap_error.load();
    };
    const RETURN_CODE rc = ring.UbrTrxAbort();
    bool resumed = false;
    BRPC_SCOPE_EXIT {
        g_shm_list = list;
        state.unmap_error.store(0);
        if (!resumed) {
            state.resume.signal();
        }
        EXPECT_TRUE(WaitForUBCondition([&] { return TransactionCount() == 0; }));
    };
    ASSERT_EQ(0, state.entered.timed_wait(butil::milliseconds_from_now(3000)));
    EXPECT_EQ(UBRING_OK, rc);
    EXPECT_EQ(nullptr, ring._trx);
    EXPECT_EQ(1u, TransactionCount());
    g_shm_list = list;
    state.unmap_error.store(0);
    state.resume.signal();
    resumed = true;
    ASSERT_TRUE(WaitForUBCondition([&] { return TransactionCount() == 0; }));
    EXPECT_EQ(1, state.deallocates.load());
}

TEST_F(UbsCleanupTest, allocation_waits_for_old_cleanup_before_reusing_a_name) {
    using namespace brpc::ubring;
    state.unmap_error.store(0);
    state.deallocate_error.store(UBSM_ERR_NET);
    SHM old_shm = Mapping();
    ASSERT_EQ(UBRING_OK, UbsShmLocalFree(&old_shm));
    ASSERT_EQ(1u, list->size);
    SHM new_shm = Mapping();
    state.deallocate_error.store(0);
    EXPECT_EQ(SHM_ERR_EXIST, UbsShmLocalMalloc(&new_shm));
    EXPECT_EQ(0, state.allocations);
    EXPECT_EQ(1, state.generation);
    EXPECT_TRUE(state.shm_exists);
    UbsShmCallback(list);
    ASSERT_EQ(0u, list->size);
    ASSERT_EQ(UBRING_OK, UbsShmLocalMalloc(&new_shm));
    EXPECT_EQ(2, state.generation);
    UbsShmCallback(list);
    EXPECT_EQ(UBRING_OK, UbsShmLocalFree(&old_shm));
    EXPECT_TRUE(state.shm_exists);
    EXPECT_EQ(UBRING_OK, UbsShmLocalFree(&new_shm));
}

TEST_F(UbsCleanupTest, released_local_handle_cannot_free_reused_name) {
    using namespace brpc::ubring;
    state.unmap_error.store(0);
    SHM old_shm = Mapping();
    ASSERT_EQ(UBRING_OK, UbsShmLocalFree(&old_shm));
    SHM replacement = Mapping();
    ASSERT_EQ(UBRING_OK, UbsShmLocalMalloc(&replacement));
    EXPECT_EQ(UBRING_OK, UbsShmLocalFree(&old_shm));
    EXPECT_TRUE(state.shm_exists);
    EXPECT_EQ(1, state.deallocates.load());
    EXPECT_EQ(UBRING_OK, UbsShmLocalFree(&replacement));
}

TEST_F(UbsCleanupTest, cleanup_of_one_name_does_not_block_another) {
    using namespace brpc::ubring;
    SHM old_shm = Mapping();
    ASSERT_EQ(UBRING_OK, UbsShmRemoteFree(&old_shm));
    ASSERT_EQ(1u, list->size);
    state.block_unmap.store(true);
    state.unmap_error.store(UBSM_OK);
    state.shm_exists = false;
    std::thread retry([&] { UbsShmCallback(list); });

    const int entered = state.entered.timed_wait(butil::seconds_from_now(2));
    EXPECT_EQ(0, entered);
    SHM unrelated = Mapping(true);
    int rc = UBRING_ERR;
    bthread::CountdownEvent allocated;
    std::thread allocate([&] {
        rc = UbsShmLocalMalloc(&unrelated);
        allocated.signal();
    });
    EXPECT_EQ(0, allocated.timed_wait(butil::seconds_from_now(2)));
    state.block_unmap.store(false);
    state.resume.signal();
    allocate.join();
    retry.join();
    EXPECT_EQ(UBRING_OK, rc);
    if (rc == UBRING_OK) {
        EXPECT_EQ(UBRING_OK, UbsShmLocalFree(&unrelated));
    }
    EXPECT_EQ(0u, list->size);
}

TEST_F(UbsCleanupTest, allocation_does_not_replace_an_existing_sdk_object) {
    using namespace brpc::ubring;
    SHM shm = Mapping();
    EXPECT_EQ(SHM_ERR_EXIST, UbsShmLocalMalloc(&shm));
    EXPECT_EQ(1, state.allocations);
    EXPECT_EQ(0, state.deallocates.load());
    EXPECT_EQ(1, state.generation);
    EXPECT_TRUE(state.shm_exists);
}

TEST_F(UbsCleanupTest, failed_mapping_keeps_its_name_reserved_until_deallocated) {
    using namespace brpc::ubring;
    state.shm_exists = false;
    state.map_error = UBSM_ERR_NET;
    state.deallocate_error.store(UBSM_ERR_NET);
    SHM shm = Mapping();
    EXPECT_EQ(SHM_ERR, UbsShmLocalMalloc(&shm));
    ASSERT_EQ(1u, list->size);
    EXPECT_FALSE(list->tasks.begin()->second.front()->unmap);
    EXPECT_TRUE(list->tasks.begin()->second.front()->deallocate);
    state.deallocate_error.store(0);
    EXPECT_EQ(SHM_ERR_EXIST, UbsShmLocalMalloc(&shm));
    UbsShmCallback(list);
    EXPECT_EQ(0u, list->size);
    EXPECT_FALSE(state.shm_exists);
    EXPECT_EQ(0, state.unmaps.load());
}

TEST_F(UbsCleanupTest, failed_server_allocation_hands_off_the_remote_mapping) {
    using namespace brpc::ubring;
    ubsmem_shmem_allocate = [](const char*, const char*, size_t, mode_t, uint64_t) {
        return static_cast<int>(UBSM_ERR_NET);
    };
    UBRing ring;
    SHM remote = Mapping(true);
    SHM local = Mapping();
    EXPECT_EQ(-1, ring.UbrAllocateServerShm(&remote, &local, UBR_DATA_FORMAT_LEGACY_64));
    EXPECT_EQ(nullptr, ring._trx);
    ASSERT_TRUE(WaitForUBCondition([&] { return TransactionCount() == 0; }));
    ASSERT_EQ(1u, list->size);
    EXPECT_FALSE(list->tasks.begin()->second.front()->deallocate);
    state.unmap_error.store(0);
    UbsShmCallback(list);
    EXPECT_EQ(0u, list->size);
    EXPECT_EQ(0, state.deallocates.load());
}

TEST_F(UbsCleanupTest, failed_server_initialization_retains_rejected_cleanup) {
    using namespace brpc::ubring;
    rlimit limit{};
    ASSERT_EQ(0, getrlimit(RLIMIT_NOFILE, &limit));
    BRPC_SCOPE_EXIT { setrlimit(RLIMIT_NOFILE, &limit); };
    std::vector<uint8_t> remote_bytes(4 * 1024 * 1024);
    std::vector<uint8_t> local_bytes(4 * 1024 * 1024);
    state.mappings[0] = remote_bytes.data();
    state.mappings[1] = local_bytes.data();
    state.shm_exists = false;
    ubsmem_shmem_map = [](void*, size_t, int, int, const char*, off_t, void** address) {
        *address = ubs_cleanup->mappings[ubs_cleanup->map_count++];
        if (ubs_cleanup->map_count == 2) {
            brpc::ubring::g_shm_list = nullptr;
        }
        return 0;
    };
    ubsmem_shmem_unmap = [](void*, size_t) {
        auto& state = *ubs_cleanup;
        if (++state.unmaps == 3) {
            state.entered.signal();
            state.resume.wait();
        }
        return state.unmap_error.load();
    };
    UBRing ring;
    SHM remote = Mapping(true);
    SHM local = Mapping();
    rlimit exhausted = limit;
    exhausted.rlim_cur = 0;
    ASSERT_EQ(0, setrlimit(RLIMIT_NOFILE, &exhausted));
    int result = 0;
    bthread::CountdownEvent returned;
    std::thread allocate([&] {
        result = ring.UbrAllocateServerShm(
            &remote, &local, UBR_DATA_FORMAT_LEGACY_64);
        returned.signal();
    });
    const int entered = state.entered.timed_wait(butil::milliseconds_from_now(3000));
    EXPECT_EQ(0, entered);
    EXPECT_EQ(0, returned.timed_wait(butil::milliseconds_from_now(1000)));
    EXPECT_EQ(1u, TransactionCount());
    bthread::CountdownEvent rpc_timer_fired;
    bthread_timer_t rpc_timer;
    const int timer_rc = bthread_timer_add(
        &rpc_timer, butil::milliseconds_from_now(1), [](void* arg) {
            static_cast<bthread::CountdownEvent*>(arg)->signal();
        }, &rpc_timer_fired);
    EXPECT_EQ(0, timer_rc);
    if (timer_rc == 0) {
        EXPECT_EQ(0, rpc_timer_fired.timed_wait(butil::milliseconds_from_now(500)));
    }
    g_shm_list = list;
    state.unmap_error.store(0);
    setrlimit(RLIMIT_NOFILE, &limit);
    state.resume.signal();
    allocate.join();
    if (timer_rc == 0) {
        rpc_timer_fired.wait();
    }
    EXPECT_EQ(-1, result);
    EXPECT_EQ(nullptr, ring._trx);
    ASSERT_TRUE(WaitForUBCondition([this] { return TransactionCount() == 0; }));
    EXPECT_EQ(0u, list->size);
    EXPECT_EQ(4, state.unmaps.load());
    EXPECT_EQ(1, state.deallocates.load());
}

TEST_F(UbsCleanupTest, successful_unlink_never_deletes_a_reused_name) {
    using namespace brpc::ubring;
    state.unmap_error.store(0);
    UBRing ring;
    ASSERT_EQ(UBRING_OK, UBRingManager::AcquireUbrTrxFromMgr(&ring._trx));
    BRPC_SCOPE_EXIT { ring.ReleaseTrx(); };
    ring._trx->local_shm = Mapping();
    ASSERT_EQ(UBRING_OK, ring.UbrUnlinkLocalShm());
    SHM replacement = Mapping();
    ASSERT_EQ(UBRING_OK, UbsShmLocalMalloc(&replacement));
    ASSERT_EQ(2, state.generation);
    EXPECT_EQ(UBRING_OK, ring.UbrUnlinkLocalShm());
    EXPECT_EQ(UBRING_OK, UBRing::UbrTrxFreeShm(ring._trx));
    EXPECT_TRUE(state.shm_exists);
    EXPECT_EQ(1, state.deallocates.load());
    EXPECT_EQ(1, state.unmaps.load());
    EXPECT_EQ(UBRING_OK, UbsShmLocalFree(&replacement));
}

TEST_F(UbsCleanupTest, cleanup_waits_for_in_progress_unlink_without_unmapping) {
    using namespace brpc::ubring;
    state.unmap_error.store(0);
    UBRing ring;
    ASSERT_EQ(UBRING_OK, UBRingManager::AcquireUbrTrxFromMgr(&ring._trx));
    BRPC_SCOPE_EXIT { ring.ReleaseTrx(); };
    ring._trx->local_shm = Mapping();
    ubsmem_shmem_deallocate = [](const char*) {
        ++ubs_cleanup->deallocates;
        ubs_cleanup->entered.signal();
        ubs_cleanup->resume.wait();
        ubs_cleanup->shm_exists = false;
        return 0;
    };
    RETURN_CODE rc = UBRING_ERR;
    std::thread unlink([&] { rc = ring.UbrUnlinkLocalShm(); });
    const int entered = state.entered.timed_wait(butil::milliseconds_from_now(3000));
    EXPECT_EQ(0, entered);
    EXPECT_EQ(UBRING_ERR, UBRing::UbrTrxFreeShm(ring._trx));
    EXPECT_EQ(0, state.unmaps.load());
    state.resume.signal();
    unlink.join();
    EXPECT_EQ(UBRING_OK, rc);
    EXPECT_EQ(UBRING_OK, UBRing::UbrTrxFreeShm(ring._trx));
    EXPECT_EQ(1, state.deallocates.load());
    EXPECT_EQ(1, state.unmaps.load());
}

TEST_F(UbsCleanupTest, failed_unlink_retains_name_cleanup_for_retry) {
    using namespace brpc::ubring;
    state.unmap_error.store(0);
    state.deallocate_error.store(UBSM_ERR_NET);
    UBRing ring;
    ASSERT_EQ(UBRING_OK, UBRingManager::AcquireUbrTrxFromMgr(&ring._trx));
    BRPC_SCOPE_EXIT { ring.ReleaseTrx(); };
    ring._trx->local_shm = Mapping();
    EXPECT_EQ(SHM_ERR, ring.UbrUnlinkLocalShm());
    EXPECT_EQ(UBR_SHM_NAME_OWNED, ATOMIC_LOAD(ring._trx->local_name_state));
    EXPECT_EQ(UBRING_OK, UBRing::UbrTrxFreeShm(ring._trx));
    ASSERT_EQ(1u, list->size);
    EXPECT_TRUE(list->tasks.begin()->second.front()->deallocate);
    state.deallocate_error.store(0);
    UbsShmCallback(list);
    EXPECT_EQ(0u, list->size);
    EXPECT_EQ(1, state.unmaps.load());
}

TEST_F(UbsCleanupTest, device_faults_during_server_construction_abort_the_upgrade) {
    using namespace brpc::ubring;
    std::vector<uint8_t> remote_bytes(4 * 1024 * 1024);
    std::vector<uint8_t> local_bytes(4 * 1024 * 1024);
    state.mappings[0] = remote_bytes.data();
    state.mappings[1] = local_bytes.data();
    state.unmap_error.store(0);
    ubsmem_shmem_allocate = [](const char*, const char*, size_t, mode_t, uint64_t) {
        ubs_cleanup->shm_exists = true;
        if (ubs_cleanup->fault_stage == 1) {
            std::thread event([] {
                EXPECT_EQ(UBRING_OK, brpc::ubring::UBRingManager::UbEventCallback("ubs_remote"));
            });
            event.join();
            EXPECT_EQ(0, ubs_cleanup->unmaps.load());
        }
        return 0;
    };
    ubsmem_shmem_map = [](void*, size_t, int, int, const char* name, off_t, void** address) {
        auto& state = *ubs_cleanup;
        const int stage = state.map_count++;
        *address = state.mappings[stage];
        if ((stage == 0 && state.fault_stage == 0) ||
            (stage == 1 && state.fault_stage == 2)) {
            std::thread event([name] {
                EXPECT_EQ(UBRING_OK, brpc::ubring::UBRingManager::UbEventCallback(name));
            });
            event.join();
            EXPECT_EQ(0, state.unmaps.load());
        }
        return 0;
    };
    for (int stage = 0; stage != 3; ++stage) {
        SCOPED_TRACE(stage);
        state.fault_stage = stage;
        state.map_count = 0;
        state.unmaps.store(0);
        state.deallocates.store(0);
        UBRing ring;
        SHM remote = Mapping(true);
        SHM local = Mapping();
        EXPECT_EQ(-1, ring.UbrAllocateServerShm(&remote, &local, UBR_DATA_FORMAT_LEGACY_64));
        EXPECT_EQ(nullptr, ring._trx);
        ASSERT_TRUE(WaitForUBCondition([&] { return TransactionCount() == 0; }));
        EXPECT_EQ(stage == 0 ? 1 : 2, state.unmaps.load());
        EXPECT_EQ(stage == 0 ? 0 : 1, state.deallocates.load());
    }
}

TEST_F(UbsCleanupTest, fault_on_reused_name_reaches_the_open_transaction) {
    using namespace brpc::ubring;
    UbrTrx* closing = nullptr;
    UbrTrx* opening = nullptr;
    ASSERT_EQ(UBRING_OK, UBRingManager::AcquireUbrTrxFromMgr(&closing));
    BRPC_SCOPE_EXIT { UBRingManager::ReleaseUbrTrxFromMgr(closing); };
    ASSERT_EQ(UBRING_OK, UBRingManager::AcquireUbrTrxFromMgr(&opening));
    BRPC_SCOPE_EXIT { UBRingManager::ReleaseUbrTrxFromMgr(opening); };
    closing->close_state = UBR_CLOSE_SECOND;
    strcpy(closing->local_shm.name, "ubs_reused");
    strcpy(opening->local_shm.name, "ubs_reused");
    EXPECT_EQ(UBRING_OK, UBRingManager::UbEventCallback("ubs_reused"));
    EXPECT_TRUE(ATOMIC_LOAD(opening->device_fault));
    EXPECT_FALSE(ATOMIC_LOAD(closing->device_fault));
}

TEST_F(UbsCleanupTest, device_fault_before_client_negotiation_prevents_activation) {
    using namespace brpc::ubring;
    std::vector<uint8_t> bytes(4 * 1024 * 1024);
    state.mappings[0] = bytes.data();
    state.shm_exists = false;
    state.unmap_error.store(0);
    ubsmem_shmem_map = [](void*, size_t, int, int, const char*, off_t, void** address) {
        *address = ubs_cleanup->mappings[0];
        return 0;
    };
    UBRing ring;
    SHM local = Mapping();
    ASSERT_EQ(0, ring.UbrAllocateLocalShm(&local, "client_fault"));
    EXPECT_EQ(UBRING_OK, UBRingManager::UbEventCallback(local.name));
    EXPECT_TRUE(ATOMIC_LOAD(ring._trx->device_fault));
    EXPECT_EQ(0, state.unmaps.load());
    EXPECT_EQ(-1, ring.UbrMapRemoteShm(&local, "client_fault", local.len,
                                    UBR_DATA_FORMAT_LEGACY_64));
    EXPECT_EQ(UBRING_OK, ring.UbrTrxAbort());
    ASSERT_TRUE(WaitForUBCondition([&] { return TransactionCount() == 0; }));
    EXPECT_EQ(1, state.unmaps.load());
}

TEST_F(UbsCleanupTest, device_fault_after_initialization_cleans_mapping_without_peer_name) {
    using namespace brpc::ubring;
    std::vector<uint8_t> remote_bytes(4 * 1024 * 1024);
    std::vector<uint8_t> local_bytes(4 * 1024 * 1024);
    state.mappings[0] = remote_bytes.data();
    state.mappings[1] = local_bytes.data();
    state.shm_exists = false;
    state.unmap_error.store(0);
    ubsmem_shmem_map = [](void*, size_t, int, int, const char*, off_t, void** address) {
        *address = ubs_cleanup->mappings[ubs_cleanup->map_count++];
        return 0;
    };
    UBRing ring;
    SHM remote = Mapping(true);
    SHM local = Mapping();
    ASSERT_EQ(0, ring.UbrAllocateServerShm(&remote, &local, UBR_DATA_FORMAT_LEGACY_64));
    EXPECT_FALSE(ATOMIC_LOAD(ring._trx->initializing));
    EXPECT_EQ(UBRING_OK, UBRingManager::UbEventCallback(remote.name));
    EXPECT_EQ(UBRING_OK, ring.UbrTrxClose());
    EXPECT_TRUE(WaitForUBCondition([&] { return TransactionCount() == 0; }));
    EXPECT_EQ(2, state.unmaps.load());
    EXPECT_EQ(1, state.deallocates.load());
}

TEST_F(UbsCleanupTest, finalize_retains_failed_tasks_until_sdk_recovery) {
    using namespace brpc::ubring;
    SHM shm = Mapping();
    ASSERT_EQ(UBRING_OK, UbsShmLocalFree(&shm));
    EXPECT_EQ(UBRING_ERR, UbsShmFini());
    EXPECT_EQ(0, state.finalizes.load());
    EXPECT_NE(nullptr, g_shm_list);
    state.unmap_error.store(0);
    EXPECT_EQ(UBRING_OK, UbsShmFini());
    EXPECT_EQ(nullptr, g_shm_list);
    EXPECT_EQ(UBRING_OK, UbsShmFini());
    EXPECT_EQ(1, state.finalizes.load());
    EXPECT_EQ(1, state.deallocates.load());
}

TEST_F(UbsCleanupTest, finalize_waits_for_an_active_retry_callback) {
    using namespace brpc::ubring;
    SHM shm = Mapping();
    ASSERT_EQ(UBRING_OK, UbsShmLocalFree(&shm));
    state.unmap_error.store(0);
    state.block_unmap.store(true);
    ASSERT_EQ(UBRING_OK, StartShmRetry(list));
    const int entered = state.entered.timed_wait(butil::milliseconds_from_now(1000));
    if (entered != 0) {
        state.resume.signal();
        FAIL() << "Retry callback did not start";
    }
    bthread::CountdownEvent timer_fired;
    itimerspec spec{};
    spec.it_value.tv_nsec = MSEC_TO_NSEC;
    const TimerId timer = TimerStart(&spec, [](void* arg) -> void* {
        static_cast<bthread::CountdownEvent*>(arg)->signal();
        return nullptr;
    }, &timer_fired);
    EXPECT_TRUE(timer);
    if (timer) {
        EXPECT_EQ(0, timer_fired.timed_wait(butil::milliseconds_from_now(1000)));
    }
    bthread::CountdownEvent started;
    bthread::CountdownEvent finished;
    RETURN_CODE rc = UBRING_ERR;
    std::thread close([&] {
        started.signal();
        rc = UbsShmFini();
        finished.signal();
    });
    started.wait();
    EXPECT_NE(0, finished.timed_wait(butil::milliseconds_from_now(30)));
    EXPECT_EQ(0, state.finalizes.load());
    state.resume.signal();
    close.join();
    if (timer) {
        timer_fired.wait();
    }
    EXPECT_EQ(UBRING_OK, rc);
    EXPECT_FALSE(state.finalized_during_unmap.load());
    EXPECT_EQ(1, state.finalizes.load());
    EXPECT_EQ(nullptr, g_shm_list);
}


// The ring is read by the poller and written by the sender while Reset() may
// run in a health-check bthread, so the endpoint only hands it out until it is
// released and closes it only after its last user returns it.
TEST_F(UBShmEndpointOneTrxTest, ring_lifetime_is_bounded_by_its_users) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::ubring::FLAGS_ub_disconnect_timeout_s = 0;
    brpc::ubring::UBRing* ring = nullptr;
    EXPECT_FALSE(_ep->AcquireRing(&ring));
    EXPECT_FALSE(_ep->IsWritable());
    butil::IOBuf buf;
    butil::IOBuf* blocks[] = {&buf};
    errno = 0;
    EXPECT_EQ(-1, _ep->CutFromIOBufList(blocks, 1));
    EXPECT_EQ(EPIPE, errno);

    const std::string name = brpc::ubring::UniqueShmName("ut_ring");
    brpc::ubring::SHM local_trx_shm =
        {nullptr, 4 * 1024 * 1024, 0, {0}, (uint32_t)_socket->fd()};
    ASSERT_EQ(0, _ep->AllocateClientResources(&local_trx_shm, name.c_str()));
    ASSERT_TRUE(_ep->AcquireRing(&ring));
    ASSERT_NE(nullptr, ring);
    EXPECT_EQ(ring, _ep->_ub_ring.load(butil::memory_order_relaxed));
    _ep->ReleaseRing();

    // Reset() must wait for the user of the ring: it returns only after the
    // user returned the ring, and the ring is closed by then.
    // A thread of its own: this thread blocks in Reset() below, which waits
    // for the user, so both must be able to run at the same time.
    brpc::ubring::RingUser user;
    user.ep = _ep;
    std::thread holder(brpc::ubring::HoldRing, &user);
    while (!user.acquired.load()) {
        bthread_usleep(1000);
    }
    _ep->Reset();
    EXPECT_FALSE(_ep->AcquireRing(&ring));
    EXPECT_FALSE(_ep->IsWritable());
    // Reset() itself closed the ring, i.e. it did not return before the user
    // returned it. Check before join() so that a later close by the user cannot
    // hide a Reset() that returned too early.
    EXPECT_TRUE(brpc::ubring::TrxIsFree());
    holder.join();
    EXPECT_TRUE(user.closed.load());
    EXPECT_FALSE(user.trx_freed_while_held.load());
    EXPECT_TRUE(user.released.load());
    EXPECT_NE(INT_MIN, user.writable.load());
}

// A sender may register EPOLLOUT after the endpoint stopped handing out the
// ring. Such an op must not reach the poller: it can be applied after the
// REMOVE of the teardown, which puts the socket id back into the poller set
// and keeps it there.
TEST_F(UBShmEndpointTest, late_registration_after_release_is_dropped) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::ubring::FLAGS_ub_disconnect_timeout_s = 0;
    const std::string name = brpc::ubring::UniqueShmName("ut_late");
    brpc::ubring::SHM local_trx_shm =
        {nullptr, 4 * 1024 * 1024, 0, {0}, (uint32_t)_socket->fd()};
    ASSERT_EQ(0, _ep->AllocateClientResources(&local_trx_shm, name.c_str()));
    auto* poller = _ep->_poller.load();
    ASSERT_NE(nullptr, poller);
    brpc::ubring::UBShmEndpoint::PollerSidOp op;
    while (poller->op_queue.Dequeue(op)) {
    }

    _ep->_ring_closed.store(true);
    _ep->PollerRegisterEpollOut(false);  // ADD
    _ep->PollerRegisterEpollOut(true);   // MOD
    EXPECT_FALSE(poller->op_queue.TryDequeue(op));

    // The REMOVE of the teardown itself still goes through.
    _ep->PollerRegisterEvent(brpc::ubring::UBShmEndpoint::PollerSidOp::REMOVE);
    ASSERT_TRUE(poller->op_queue.Dequeue(op));
    EXPECT_EQ(brpc::ubring::UBShmEndpoint::PollerSidOp::REMOVE, op.type);
    _ep->Reset();
}

// PollIn() drains the ring until it is empty, which a busy peer can postpone
// for a long time. It must stop as soon as the endpoint is released, because
// the teardown waits for the poller to leave the ring.
TEST_F(UBShmEndpointTest, polling_stops_when_the_endpoint_is_released) {
    _ep->_ring_closed.store(true);
    // Returns before the ring is touched: a ring that must not be used is
    // passed to prove that the closed flag is checked first.
    _ep->PollIn(_ep, _socket, nullptr, EPOLLET);
    _ep->_ring_closed.store(false);
}

// The poller of an endpoint is chosen when the event is added. Later ops must
// use the same poller even when they run in a bthread of another poller group,
// otherwise the stale socket id stays in the original poller set.
TEST_F(UBShmEndpointTest, poller_of_add_serves_later_operations) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::ubring::FLAGS_ub_disconnect_timeout_s = 0;
    const std::string name = brpc::ubring::UniqueShmName("ut_op");
    brpc::ubring::SHM local_trx_shm =
        {nullptr, 4 * 1024 * 1024, 0, {0}, (uint32_t)_socket->fd()};
    ASSERT_EQ(0, _ep->AllocateClientResources(&local_trx_shm, name.c_str()));

    auto& pollers =
        brpc::ubring::UBShmEndpoint::_poller_groups[bthread_self_tag()].pollers;
    ASSERT_FALSE(pollers.empty());
    brpc::ubring::UBShmEndpoint::Poller* derived =
        &pollers[butil::fmix32(_ep->_poller_sid.load()) % pollers.size()];
    ASSERT_EQ(derived, _ep->_poller.load());
    brpc::ubring::UBShmEndpoint::PollerSidOp op;
    while (derived->op_queue.Dequeue(op)) {
    }

    // Pretend that the events were added to another poller: a REMOVE must
    // still be delivered there.
    brpc::ubring::UBShmEndpoint::Poller other;
    _ep->_poller.store(&other);
    _ep->PollerRegisterEvent(brpc::ubring::UBShmEndpoint::PollerSidOp::REMOVE);
    // No ASSERT below: Reset() at the end of the test drops the pointer to
    // `other`, which must happen before `other` goes out of scope.
    brpc::ubring::UBShmEndpoint::PollerSidOp queued{};
    EXPECT_TRUE(other.op_queue.Dequeue(queued));
    EXPECT_EQ(_ep->_poller_sid.load(), queued.sid);
    EXPECT_EQ(brpc::ubring::UBShmEndpoint::PollerSidOp::REMOVE, queued.type);
    EXPECT_FALSE(derived->op_queue.TryDequeue(op));

    _ep->Reset();
    EXPECT_EQ(nullptr, _ep->_poller.load());
    EXPECT_EQ(brpc::INVALID_SOCKET_ID, _ep->_poller_sid.load());
}

TEST_F(UBShmEndpointOneTrxTest, poller_survives_endpoint_teardown) {
    GFLAGS_NAMESPACE::FlagSaver flag_saver;
    brpc::ubring::FLAGS_ub_disconnect_timeout_s = 0;
    // Start the poller from a plain thread so that it runs on a worker
    // pthread. Started from this thread it would join this thread's task group
    // and only run while the test sleeps.
    std::thread poller([] {
        EXPECT_EQ(0, brpc::ubring::UBShmEndpoint::PollingModeInitialize(
                         bthread_self_tag(), nullptr, nullptr, nullptr));
    });
    poller.join();
    brpc::ubring::PollerHookForTest().store(brpc::ubring::WaitInPoller);

    // First release an endpoint while the poller holds its ring: the poller
    // stops in the hook until this thread lets it continue, so Reset() really
    // has to wait for the poller.
    brpc::SocketOptions options;
    options.socket_mode = brpc::SOCKET_MODE_UBRING;
    brpc::SocketId id = brpc::INVALID_SOCKET_ID;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    brpc::SocketUniquePtr s;
    ASSERT_EQ(0, brpc::Socket::Address(id, &s));
    brpc::ubring::UBShmEndpoint* ep = brpc::ubring::EndpointOf(s.get());
    brpc::ubring::SHM local_trx_shm =
        {nullptr, 4 * 1024 * 1024, 0, {0}, (uint32_t)s->fd()};
    const std::string name = brpc::ubring::UniqueShmName("ut_gate");
    brpc::ubring::g_poller_gate.holding.store(false);
    brpc::ubring::g_poller_gate.may_continue.store(false);
    brpc::ubring::g_poller_gate.active.store(true);
    ASSERT_EQ(0, ep->AllocateClientResources(&local_trx_shm, name.c_str()));
    ep->StartReceiveEvents();
    for (int i = 0; i < brpc::ubring::kGateTimeoutMs &&
                    !brpc::ubring::g_poller_gate.holding.load(); ++i) {
        bthread_usleep(1000);
    }
    ASSERT_TRUE(brpc::ubring::g_poller_gate.holding.load())
        << "the poller did not poll the endpoint";

    std::atomic<bool> reset_started{false};
    std::atomic<bool> reset_done{false};
    std::thread teardown([&] {
        reset_started.store(true);
        ep->Reset();
        reset_done.store(true);
    });
    while (!reset_started.load()) {
        bthread_usleep(1000);
    }
    // Give Reset() the time to return if it does not wait, then check that the
    // poller still holds the ring and that Reset() has not returned.
    bthread_usleep(20000);
    EXPECT_FALSE(reset_done.load());
    EXPECT_TRUE(brpc::ubring::g_poller_gate.holding.load());
    brpc::ubring::g_poller_gate.may_continue.store(true);
    teardown.join();
    EXPECT_TRUE(reset_done.load());
    EXPECT_TRUE(brpc::ubring::TrxIsFree());

    // Then churn endpoints without stopping the poller, so that the teardown of
    // an endpoint races with the polling of it.
    brpc::ubring::g_poller_gate.active.store(false);
    s->SetFailed();
    int failures = 0;
    std::thread churn(brpc::ubring::ChurnEndpoints, &failures);
    churn.join();
    EXPECT_EQ(0, failures);
    EXPECT_TRUE(brpc::ubring::WaitForTrxRelease());
    brpc::ubring::PollerHookForTest().store(nullptr);
}


#else

TEST(UbringDisabledTest, skip) {
    SUCCEED() << "BRPC_WITH_UBRING is not enabled, skip.";
}

#endif  // BRPC_WITH_UBRING
