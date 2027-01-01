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
#include "brpc/ubshm/ub_ring_manager.h"
#include "brpc/ubshm/ub_ring.h"
#include "brpc/ubshm/ub_helper.h"
#include "brpc/ubshm/ubr_msg.h"
#include "brpc/ubshm/ubr_msg_v2.h"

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

extern bool g_skip_ub_init;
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
    EXPECT_EQ(0u, trx.ubr_tx.write_pos);
    EXPECT_EQ(2u, trx.ubr_rx.capacity);
    EXPECT_EQ(0u, trx.ubr_rx.read_pos);
    EXPECT_EQ(0u, trx.ubr_rx.ipc_v2_read_offset);
    EXPECT_EQ(UBR_STATE_NONE, trx.ubr_tx.trx_state);
    EXPECT_EQ(UBR_STATE_NONE, trx.ubr_rx.trx_state);
    EXPECT_EQ(0, trx.timer_fd);
    EXPECT_EQ(0, trx.hb_timer_fd);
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

TEST(LegacyUbrRingTest, partial_receive_and_slot_reuse_after_wrap) {
    using namespace brpc::ubring;
    // Loop the sender back to the receiver. One slot stays reserved.
    UbrMsgFormat slots[3] = {};
    UbrDataStatusQMsg status = {};
    UbrEventQMsg event = {};
    UbrTrx trx = {};
    status.tail = 2;
    trx.data_format = UBR_DATA_FORMAT_LEGACY_64;
    trx.ubr_tx.capacity = trx.ubr_rx.capacity = 3;
    trx.ubr_tx.trx_state = UBR_STATE_CONNECTED;
    trx.ubr_rx.trx_state = UBR_STATE_CONNECTED;
    trx.ubr_tx.remote_data_q.addr = reinterpret_cast<uint8_t*>(slots);
    trx.ubr_rx.local_data_q.addr = trx.ubr_tx.remote_data_q.addr;
    trx.ubr_tx.local_data_status_q.addr = reinterpret_cast<uint8_t*>(&status);
    trx.ubr_rx.remote_data_status_q.addr = trx.ubr_tx.local_data_status_q.addr;
    trx.ubr_tx.remote_rx_event_q.addr = reinterpret_cast<uint8_t*>(&event);
    trx.ubr_rx.local_rx_event_q.addr = trx.ubr_tx.remote_rx_event_q.addr;
    UBRing ring;
    ring.SetTrxForTest(&trx);

    const int length = UBR_MSG_PAYLOAD_LEN + 5;
    const std::string first(length, 'a');
    ASSERT_EQ(length, ring.UbrTrxSend(first.data(), length));
    EXPECT_EQ(UBR_MSG_CHUNK_EXIST, slots[0].header[UBR_MSG_FLAG_INDEX]);
    EXPECT_EQ(UBR_MSG_CHUNK_EOF, slots[1].header[UBR_MSG_FLAG_INDEX]);
    char buf[length];
    ASSERT_EQ(7, ring.UbrTrxRecv(buf, 7));
    EXPECT_EQ(2u, status.tail);
    EXPECT_EQ(UBRING_RETRY, ring.UbrTrxSend("x", 1));
    ASSERT_EQ(length - 7, ring.UbrTrxRecv(buf + 7, length - 7));
    EXPECT_EQ(first, std::string(buf, sizeof(buf)));
    EXPECT_EQ(1u, status.tail);
    EXPECT_EQ(UBR_MSG_CHUNK_NONE, slots[0].header[UBR_MSG_FLAG_INDEX]);

    // Write across slots 2 and 0, with the iovec split inside the first chunk.
    char second[length];
    for (int i = 0; i < length; ++i) {
        second[i] = static_cast<char>(i);
    }
    iovec src[] = {{second, 11}, {second + 11, sizeof(second) - 11}};
    ASSERT_EQ(length, ring.UbrTrxWritev(src, 2));
    EXPECT_EQ(UBR_MSG_CHUNK_EOF, slots[0].header[UBR_MSG_FLAG_INDEX]);
    iovec dst[] = {{buf, 17}, {buf + 17, sizeof(buf) - 17}};
    ASSERT_EQ(length, ring.UbrTrxReadv(dst, 2));
    EXPECT_EQ(0, memcmp(second, buf, sizeof(buf)));
    EXPECT_EQ(0u, status.tail);
    EXPECT_EQ(UBR_MSG_CHUNK_NONE, slots[0].header[UBR_MSG_FLAG_INDEX]);
    EXPECT_EQ(UBRING_RETRY, ring.UbrTrxRecv(buf, sizeof(buf)));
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

TEST(UBShmHandshakeAdapterTest, client_hello_uses_v3_and_pads_the_name) {
    using namespace brpc::handshake;
    brpc::ubring::SHM local{};
    local.len = 4096;
    memset(local.name, 'z', sizeof(local.name));
    strcpy(local.name, "UBRING_127.0.0.1:8000_C");
    brpc::ubring::UBShmHandshakeAdapter adapter;
    adapter.ConfigureClientHello(local);
    std::string payload;
    ASSERT_EQ(STEP_OK, adapter.BuildHello(true, &payload));
    std::string frame;
    ASSERT_EQ(FRAME_OK,
              FrameCodec::Encode(adapter.HelloFrameSpec(), payload, &frame));
    ASSERT_EQ(64u, frame.size());
    EXPECT_EQ("UB", frame.substr(0, 2));
    ASSERT_EQ(STEP_OK, adapter.ParseHello(payload));
    const auto& decoded = adapter.remote();
    EXPECT_EQ(64, decoded.msg_len);
    EXPECT_EQ(3, decoded.hello_ver);
    EXPECT_EQ(1, decoded.impl_ver);
    EXPECT_EQ(local.len, decoded.len);
    EXPECT_STREQ(local.name, decoded.shm_name);
    std::string padded(local.name);
    padded.resize(SHM_MAX_NAME_BUFF_LEN, '\0');
    EXPECT_EQ(padded, frame.substr(frame.size() - padded.size()));
}

TEST(UBShmHandshakeAdapterTest, remote_name_requires_a_wire_terminator) {
    using namespace brpc::handshake;
    brpc::ubring::HelloMessage message{64, 3, 1, 4096, {0}};
    memset(message.shm_name, 'A', sizeof(message.shm_name));
    std::string payload(UB_HELLO_PAYLOAD_SIZE, '\0');
    message.Serialize(&payload[0]);
    brpc::ubring::UBShmHandshakeAdapter adapter;
    EXPECT_EQ(STEP_ERROR, adapter.ParseHello(payload));
    EXPECT_EQ(EPROTO, errno);
    payload.back() = '\0';
    ASSERT_EQ(STEP_OK, adapter.ParseHello(payload));
    EXPECT_EQ(std::string(SHM_MAX_NAME_BUFF_LEN - 1, 'A'),
              adapter.remote().shm_name);
}

TEST(UBShmHandshakeAdapterTest, disabled_hello_requests_tcp_fallback) {
    brpc::ubring::UBShmHandshakeAdapter adapter;
    std::string payload;
    ASSERT_EQ(brpc::handshake::STEP_OK, adapter.BuildHello(false, &payload));
    EXPECT_EQ(brpc::handshake::STEP_FALLBACK, adapter.ParseHello(payload));
    EXPECT_EQ(64, adapter.remote().msg_len);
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

uint32_t TransactionCount() {
    using namespace brpc::ubring;
    std::lock_guard<pthread_mutex_t> lock(UBRingManager::g_ubr_trx_mgr_mtx);
    return UBRingManager::g_ubr_mgr.trx_num;
}

}  // namespace

namespace brpc {
namespace ubring {
class UBShmEndpointTest : public ::testing::Test {
protected:
    void SetUp() override {
        _saved_skip = g_skip_ub_init;
        FLAGS_ub_flying_io_timeout_s = 1;
        g_skip_ub_init = false;
        // The first initialization also starts the process-wide timer thread.
        if (!IsUBAvailable()) {
            GlobalUBInitializeOrDie();
        } else {
            // A failed teardown can leave deferred close callbacks running.
            ASSERT_EQ(0u, TransactionCount());
            if (UBRingManager::g_ubr_mgr.trx_mgr != nullptr) {
                UBRingManager::UbrMgrFini();
                ShmMgrFini();
            }
            ASSERT_EQ(UBRING_OK, UBRingManager::UbrMgrInit());
            ASSERT_EQ(UBRING_OK, ShmMgrInit());
            ASSERT_EQ(0, UBShmEndpoint::GlobalInitialize());
        }

        brpc::SocketOptions options;
        ASSERT_EQ(0, brpc::Socket::Create(options, &_socket_id));
        brpc::SocketUniquePtr s;
        ASSERT_EQ(0, brpc::Socket::Address(_socket_id, &s));
        _socket = s.get();
        _ep = new UBShmEndpoint(_socket);
    }

    void TearDown() override {
        BRPC_SCOPE_EXIT { g_skip_ub_init = _saved_skip; };
        delete _ep;
        brpc::SocketUniquePtr s;
        if (brpc::Socket::Address(_socket_id, &s) == 0) {
            s->SetFailed();
        }
        UBShmEndpoint::GlobalRelease();
        // Deferred close callbacks still own their transaction slots.
        ASSERT_TRUE(WaitForUBCondition([] { return TransactionCount() == 0; }));
        UBRingManager::UbrMgrFini();
        ShmMgrFini();
    }

    brpc::SocketId _socket_id = brpc::INVALID_SOCKET_ID;
    brpc::Socket* _socket = nullptr;
    UBShmEndpoint* _ep = nullptr;
    GFLAGS_NAMESPACE::FlagSaver _flags;
    bool _saved_skip = false;
};

class UBShmEndpointOneTrxTest : public UBShmEndpointTest {
protected:
    void SetUp() override {
        FLAGS_ubr_max_managed_num = 1;
        UBShmEndpointTest::SetUp();
    }
};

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
    user->closed.store(WaitForUBCondition([&] {
        return user->ep->_ring_closed.load(butil::memory_order_seq_cst);
    }));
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
        if (!WaitForUBCondition(TrxIsFree)) {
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
    ASSERT_EQ(0, transport.GetUBShmEp()->AllocateClientResources(&local, "failed_writer"));
    ASSERT_TRUE(transport.GetUBShmEp()->CommitUpgrade());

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
        UBShmEndpoint::PollingModeRelease(tag);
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

static void CreateUBSocket(brpc::SocketUniquePtr* socket) {
    brpc::SocketOptions options;
    options.socket_mode = brpc::SOCKET_MODE_UBRING;
    brpc::SocketId id;
    ASSERT_EQ(0, brpc::Socket::Create(options, &id));
    ASSERT_EQ(0, brpc::Socket::Address(id, socket));
}

TEST_F(UBShmEndpointTest, queued_poll_does_not_retain_a_destroyed_endpoint) {
    using namespace brpc::ubring;
    brpc::SocketUniquePtr owner;
    ASSERT_NO_FATAL_FAILURE(CreateUBSocket(&owner));
    auto* ep = brpc::UBShmTransport::Get(owner.get())->GetUBShmEp();
    SHM local = {nullptr, 4 * 1024 * 1024, 0, {0}, 0};
    ASSERT_EQ(0, ep->AllocateClientResources(&local, "queued_poll"));
    brpc::SocketUniquePtr poller;
    ASSERT_EQ(0, brpc::Socket::Address(ep->_poller_sid, &poller));
    const UBShmEndpoint::PollerSidOp op = {
        ep->_poller_sid, owner->id(), EPOLLIN | EPOLLOUT,
        UBShmEndpoint::PollerSidOp::ADD};
    owner->SetFailed();
    owner.reset();
    EXPECT_EQ(nullptr, poller->user());
    UBShmEndpoint::Poll(op);
    EXPECT_EQ(0u, UBRingManager::g_ubr_mgr.trx_num);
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
    EXPECT_EQ(allocated, TransactionCount());
    EXPECT_EQ(nullptr, _ep->_ub_ring.load());
}

namespace {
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

void PackEcho(uint64_t id, const char* message, std::string* bytes) {
    test::EchoRequest request;
    request.set_message(message);
    brpc::Controller cntl;
    butil::IOBuf body;
    brpc::policy::SerializeRpcRequest(&body, &cntl, &request);
    butil::IOBuf packet;
    brpc::policy::PackRpcRequest(&packet, nullptr, id,
        test::EchoService::descriptor()->FindMethodByName("Echo"),
        &cntl, body, nullptr);
    ASSERT_FALSE(cntl.Failed());
    bytes->append(packet.to_string());
}

void CheckEchoBody(const char* body, size_t size, uint32_t meta_size,
                   uint64_t id, const char* message) {
    ASSERT_LE(meta_size, size);
    brpc::policy::RpcMeta meta;
    ASSERT_TRUE(meta.ParseFromArray(body, meta_size));
    ASSERT_EQ(id, meta.correlation_id());
    ASSERT_EQ(0, meta.response().error_code());
    test::EchoResponse echo;
    ASSERT_TRUE(echo.ParseFromArray(body + meta_size, size - meta_size));
    EXPECT_EQ(message, echo.message());
}

void SendAndCheckUBFallbackRPC(int fd, bool include_ack, uint64_t id) {
    const char* message = "UBSHM fallback RPC";
    std::string bytes(include_ack ? 4 : 0, '\0');
    ASSERT_NO_FATAL_FAILURE(PackEcho(id, message, &bytes));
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
    std::string response(total_size, '\0');
    ASSERT_TRUE(TransferUBTestBytes(fd, &response[0], response.size(), false));
    CheckEchoBody(response.data(), total_size, meta_size, id, message);
}
}  // namespace

static brpc::SocketId CheckEcho(brpc::Channel* channel,
                                const std::string& msg) {
    brpc::Controller cntl;
    test::EchoRequest request;
    test::EchoResponse response;
    request.set_message(msg);
    test::EchoService_Stub(channel).Echo(&cntl, &request, &response, nullptr);
    EXPECT_FALSE(cntl.Failed()) << cntl.ErrorText();
    EXPECT_EQ(msg, response.message());
    return cntl.Failed() ? brpc::INVALID_SOCKET_ID : cntl._single_server_id;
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

    void InitFallbackClient(brpc::Channel* channel) {
        brpc::ChannelOptions options;
        options.socket_mode = brpc::SOCKET_MODE_UBRING;
        options.connect_timeout_ms = 1000;
        options.timeout_ms = 1000;
        options.max_retry = 0;
        ASSERT_EQ(0, channel->Init(server.listen_address(), &options));
    }

    void ExchangeHello(brpc::ubring::UBShmHandshakeAdapter& protocol,
                       const brpc::ubring::SHM& local,
                       brpc::ubring::HelloMessage* response) {
        protocol.ConfigureClientHello(local);
        std::string payload;
        using namespace brpc::handshake;
        ASSERT_EQ(STEP_OK, protocol.BuildHello(true, &payload));
        std::string hello;
        ASSERT_EQ(FRAME_OK, FrameCodec::Encode(
            protocol.HelloFrameSpec(), payload, &hello));
        ASSERT_TRUE(TransferUBTestBytes(peer, &hello[0], hello.size(), true));
        char reply[64];
        ASSERT_TRUE(TransferUBTestBytes(peer, reply, sizeof(reply), false));
        response->Deserialize(reply + 2);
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
    ASSERT_NO_FATAL_FAILURE(InitFallbackClient(&channel));
    const auto id = CheckEcho(&channel, "UBSHM client to TCP server");
    EXPECT_EQ(allocated, brpc::ubring::UBRingManager::g_ubr_mgr.trx_num);
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
    EXPECT_EQ(brpc::handshake::FALLBACK_TCP,
              brpc::AdapterTransport::Get(socket.get())->handshake_phase());
    EXPECT_EQ(nullptr, brpc::UBShmTransport::Get(socket.get())
                           ->GetUBShmEp()->_ub_ring.load());
    socket->SetFailed();
}

TEST_F(UBShmServerTest, unavailable_endpoint_serves_rpc_after_health_check_revival) {
    ASSERT_NO_FATAL_FAILURE(StartServer(brpc::SOCKET_MODE_TCP));
    brpc::Channel channel;
    ASSERT_NO_FATAL_FAILURE(InitFallbackClient(&channel));
    const brpc::SocketId id = channel._server_id;
    brpc::SocketUniquePtr socket;
    ASSERT_EQ(0, brpc::Socket::Address(id, &socket));
    auto* adapter = brpc::AdapterTransport::Get(socket.get());
    // Reproduce endpoint allocation failure before selecting AppConnect.
    adapter->high_speed_transport()->Release();
    socket->_app_connect = adapter->Connect();
    const auto app_connect = socket->_app_connect;

    ASSERT_EQ(id, CheckEcho(&channel, "before revival"));
    ASSERT_GE(socket->fd(), 0);
    ASSERT_EQ(0, socket->SetFailed());
    socket.reset();  // The health check waits for outstanding pins to drain.
    ASSERT_TRUE(WaitForUBCondition([&] {
        return brpc::Socket::Address(id, &socket) == 0;
    }));
    EXPECT_EQ(-1, socket->fd());
    EXPECT_EQ(app_connect.get(), socket->_app_connect.get());
    ASSERT_EQ(id, CheckEcho(&channel, "after revival"));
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
    brpc::ubring::SHM missing{};
    missing.len = 4 * 1024 * 1024;
    snprintf(missing.name, sizeof(missing.name), "%s", missing_name.c_str());
    brpc::ubring::HelloMessage disabled{};
    ASSERT_NO_FATAL_FAILURE(ExchangeHello(protocol, missing, &disabled));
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
    ASSERT_NO_FATAL_FAILURE(SendAndCheckUBFallbackRPC(peer, false, 102));
    EXPECT_EQ(brpc::handshake::FALLBACK_TCP, adapter->handshake_phase());
    EXPECT_FALSE(server_socket->Failed());
}

TEST_F(UBShmEndpointTest, malformed_hello_releases_allocated_ring_and_poller) {
    brpc::SocketUniquePtr socket;
    ASSERT_NO_FATAL_FAILURE(CreateUBSocket(&socket));
    BRPC_SCOPE_EXIT { socket->SetFailed(); };
    auto* transport = brpc::UBShmTransport::Get(socket.get());
    brpc::ubring::SHM local{};
    local.len = 4 * 1024 * 1024;
    const std::string name = "cleanup_" + std::to_string(getpid());
    ASSERT_EQ(0, transport->GetUBShmEp()->AllocateClientResources(&local, name.c_str()));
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
        brpc::AdapterTransport::Get(socket.get())
            ->ProcessUpgradeReadable(&source).error());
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

        ASSERT_NO_FATAL_FAILURE(CreateUBSocket(&client_socket));
        client_transport = brpc::UBShmTransport::Get(client_socket.get());
        local.len = 4 * 1024 * 1024;
        local.fd = peer;
        name = std::string(prefix) + std::to_string(getpid());
        ASSERT_EQ(0, client_transport->GetUBShmEp()->AllocateClientResources(&local, name.c_str()));
        brpc::ubring::UBShmHandshakeAdapter protocol(
            brpc::ubring::PreferredDataFormatForShmType(brpc::ubring::GetShmType()));
        ASSERT_NO_FATAL_FAILURE(ExchangeHello(protocol, local, &server_hello));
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

    void TearDown() override {
        if (client_transport) {
            client_transport->GetUBShmEp()->Reset();
        }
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
    // The synthetic peer has no receive loop to drive a disconnect.
    brpc::ubring::FLAGS_ub_disconnect_timeout_s = 0;
    ASSERT_NO_FATAL_FAILURE(PrepareUntilAck("ack_race_", 5));
    ASSERT_EQ(0, client_transport->GetUBShmEp()->MapRemoteShm(
        &local, name.c_str(), server_hello.len, format));

    ASSERT_TRUE(client_transport->GetUBShmEp()->CommitUpgrade());
    const char* message = "RPC queued before the final ACK";
    std::string bytes;
    ASSERT_NO_FATAL_FAILURE(PackEcho(201, message, &bytes));
    iovec data{&bytes[0], bytes.size()};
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
    client_transport->GetUBShmEp()->UnlinkLocalShm();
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
    CheckEchoBody(received.data() + 12, received.size() - 12,
                  meta_size, 201, message);
    EXPECT_EQ(brpc::handshake::ESTABLISHED, adapter->handshake_phase());
    EXPECT_TRUE(server_ep->_receive_events_started.load(butil::memory_order_acquire));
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

TEST_F(UBShmServerTest, upgraded_client_receives_shared_memory_rpc_responses) {
    ASSERT_NO_FATAL_FAILURE(StartServer());
    {
        brpc::Channel channel;
        brpc::ChannelOptions options;
        options.socket_mode = brpc::SOCKET_MODE_UBRING;
        options.timeout_ms = 5000;
        ASSERT_EQ(0, channel.Init(server.listen_address(), &options));
        for (char c : {'a', 'b'}) {
            ASSERT_NE(brpc::INVALID_SOCKET_ID,
                      CheckEcho(&channel, std::string(1024, c)));
        }
        std::vector<brpc::SocketId> ids;
        server._am->ListConnections(&ids);
        ASSERT_EQ(1u, ids.size());
        brpc::SocketUniquePtr socket;
        ASSERT_EQ(0, brpc::Socket::Address(ids[0], &socket));
        EXPECT_EQ(brpc::handshake::ESTABLISHED,
                  brpc::AdapterTransport::Get(socket.get())->handshake_phase());
        EXPECT_TRUE(brpc::UBShmTransport::Get(socket.get())->UpgradeActive());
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
            struct Call {
                brpc::Channel* channel;
                brpc::SocketId id;
            } call{};
            call.channel = &channel;
            call.id = brpc::INVALID_SOCKET_ID;
            auto echo = [](void* arg) -> void* {
                auto* call = static_cast<Call*>(arg);
                EXPECT_EQ(1, bthread_self_tag());
                call->id = CheckEcho(call->channel, "UBSHM across tags");
                return nullptr;
            };
            bthread_attr_t attr = BTHREAD_ATTR_NORMAL;
            attr.tag = 1;
            bthread_t tid;
            ASSERT_EQ(0, bthread_start_background(&tid, &attr, echo, &call));
            ASSERT_EQ(0, bthread_join(tid, nullptr));
            brpc::SocketUniquePtr socket;
            ASSERT_EQ(0, brpc::Socket::Address(call.id, &socket));
            EXPECT_EQ(1, socket->_io_event.bthread_tag());
            auto* transport = brpc::UBShmTransport::Get(socket.get());
            ASSERT_TRUE(transport->UpgradeActive());
            EXPECT_EQ(&brpc::ubring::UBShmEndpoint::_poller_groups[1].pollers,
                      &transport->GetUBShmEp()->SocketPollers());
            socket->SetFailed();
            socket.reset();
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
}

TEST_F(UBShmHandshakeTest, disconnect_before_ack_reclaims_uncommitted_ring) {
    using namespace brpc::ubring;
    ASSERT_NO_FATAL_FAILURE(PrepareUntilAck("ack_disconnect_", 2));
    ASSERT_EQ(2u, TransactionCount());

    // The client has not mapped the server ring or started its close timer.
    peer.reset(-1);
    ASSERT_TRUE(WaitForUBCondition([&] { return server_socket->Failed(); }));
    server_socket.reset();
    ASSERT_TRUE(WaitForUBCondition([] { return TransactionCount() == 1; }));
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
    EXPECT_TRUE(WaitForUBCondition([&] { return user.acquired.load(); }));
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

    using Endpoint = brpc::ubring::UBShmEndpoint;
    using Op = Endpoint::PollerSidOp;
    const auto tag = _socket->_io_event.bthread_tag();
    auto& pollers = Endpoint::_poller_groups[tag].pollers;
    ASSERT_FALSE(pollers.empty());
    const auto sid = _ep->_poller_sid.load();
    ASSERT_EQ(&pollers[butil::fmix32(sid) % pollers.size()],
              _ep->_poller.load());

    // Keep the live poller as the sole consumer of its queue.
    Endpoint::Poller other;
    _ep->_poller.store(&other);
    Op queued{};
    for (const auto type : {Op::ADD, Op::MOD, Op::REMOVE}) {
        _ep->PollerRegisterEvent(type);
        EXPECT_TRUE(other.op_queue.Dequeue(queued));
        EXPECT_EQ(sid, queued.sid);
        EXPECT_EQ(type, queued.type);
    }

    // Late writers cannot re-register a closing endpoint.
    _ep->_ring_closed.store(true);
    _ep->PollerRegisterEpollOut(false);
    _ep->PollerRegisterEpollOut(true);
    EXPECT_FALSE(other.op_queue.TryDequeue(queued));
    _ep->Reset();
    EXPECT_TRUE(other.op_queue.Dequeue(queued));
    EXPECT_EQ(Op::REMOVE, queued.type);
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
    auto& gate = brpc::ubring::g_poller_gate;
    auto& hook = brpc::ubring::PollerHookForTest();
    const auto previous = hook.exchange(brpc::ubring::WaitInPoller);
    BRPC_SCOPE_EXIT {
        gate.active.store(false);
        gate.may_continue.store(true);
        hook.store(previous);
    };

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
    BRPC_SCOPE_EXIT { s->SetFailed(); };
    gate.holding.store(false);
    gate.may_continue.store(false);
    gate.active.store(true);
    ASSERT_EQ(0, ep->AllocateClientResources(&local_trx_shm, name.c_str()));
    ep->StartReceiveEvents();
    ASSERT_TRUE(WaitForUBCondition([&] { return gate.holding.load(); }));

    std::atomic<bool> reset_started{false};
    std::atomic<bool> reset_done{false};
    std::thread teardown([&] {
        reset_started.store(true);
        ep->Reset();
        reset_done.store(true);
    });
    EXPECT_TRUE(WaitForUBCondition([&] { return reset_started.load(); }));
    // Give Reset() the time to return if it does not wait, then check that the
    // poller still holds the ring and that Reset() has not returned.
    bthread_usleep(20000);
    EXPECT_FALSE(reset_done.load());
    EXPECT_TRUE(gate.holding.load());
    gate.may_continue.store(true);
    teardown.join();
    EXPECT_TRUE(reset_done.load());
    EXPECT_TRUE(brpc::ubring::TrxIsFree());

    // Then churn endpoints without stopping the poller, so that the teardown of
    // an endpoint races with the polling of it.
    gate.active.store(false);
    int failures = 0;
    std::thread churn(brpc::ubring::ChurnEndpoints, &failures);
    churn.join();
    EXPECT_EQ(0, failures);
    EXPECT_TRUE(WaitForUBCondition(brpc::ubring::TrxIsFree));
}


#else

TEST(UbringDisabledTest, skip) {
    SUCCEED() << "BRPC_WITH_UBRING is not enabled, skip.";
}

#endif  // BRPC_WITH_UBRING
