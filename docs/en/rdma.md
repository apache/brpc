<!--
SPDX-License-Identifier: Apache-2.0

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    https://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# RDMA User Guide

bRPC provides low-latency, high-throughput, zero-copy RPC transport built on `libibverbs` (RDMA RC mode). It supports two-sided `SEND/RECV` (with dedicated RQs or Shared Receive Queues, SRQ) as well as one-sided `RDMA READ` for large attachments.

---

## 1. Getting Started

### 1.1 Requirements and Limitations

- **System and build requirements**:
  - Supported on Linux only; requires a compatible RDMA NIC driver and `libibverbs`.
  - Requires **C++14** by default (**C++17** is required when enabling `fb_rpc` / FlatBuffers support or when building against newer Protobuf versions that depend on Abseil).
- **Supported protocols**:
  - `baidu_std`;
  - `fb_rpc` (requires enabling the FlatBuffers build option).

### 1.2 Building with RDMA

- **Using `config_brpc.sh`**:

  ```bash
  sh config_brpc.sh --with-rdma --headers="/usr/include" --libs="/usr/lib64 /usr/bin"
  make -j

  cd example/rdma_performance && make
  ```

- **Using CMake**:

  ```bash
  cmake -B build -DWITH_RDMA=ON && cmake --build build -j

  cmake -S example/rdma_performance -B example/rdma_performance/build
  cmake --build example/rdma_performance/build -j
  ```

- **Using Bazel**:

  ```bash
  bazel build --define=BRPC_WITH_RDMA=true //:brpc
  bazel build --define=BRPC_WITH_RDMA=true example:rdma_performance_server example:rdma_performance_client
  ```

### 1.3 Minimal Integration Example

Call `brpc::rdma::GlobalRdmaInitializeOrDie()` early at process startup before concurrent `IOBuf` allocations so that `IOBuf` uses the registered RDMA memory pool directly, then set `socket_mode` on `ServerOptions` and `ChannelOptions` to `brpc::SOCKET_MODE_RDMA`:

```cpp
#include "brpc/channel.h"
#include "brpc/server.h"
#include "brpc/rdma/rdma_helper.h"

int main(int argc, char* argv[]) {
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true);

    // 1. Initialize RDMA and global registered memory pools before concurrent IOBuf use
    brpc::rdma::GlobalRdmaInitializeOrDie();

    // 2. Enable RDMA on the Server
    brpc::Server server;
    // server.AddService(...);
    brpc::ServerOptions server_opt;
    server_opt.socket_mode = brpc::SOCKET_MODE_RDMA;
    server.Start(8002, &server_opt);

    // 3. Enable RDMA on the Channel
    brpc::Channel channel;
    brpc::ChannelOptions chan_opt;
    chan_opt.socket_mode = brpc::SOCKET_MODE_RDMA;
    channel.Init("127.0.0.1:8002", &chan_opt);
    // ...
}
```

During initialization, bRPC automatically selects the first `ACTIVE` NIC, port, and usable GID. On multi-NIC hosts or specific RoCE v2 setups, override them explicitly with `--rdma_device`, `--rdma_port`, and `--rdma_gid_index` (see [Section 7.1](#71-device-selection-handshake-and-debugging)).

---

## 2. Architecture Overview and Mode Selection

### 2.1 Handshake and Automatic Fallback

- New connections first exchange parameters such as GID, QPN, window depth, and one-sided capabilities over TCP before transitioning the RC QP to the ready state.
- Once RDMA is established, the initial TCP connection stays in `ESTABLISHED` without carrying application data; if the TCP connection drops, the corresponding RDMA connection is failed together with it.
- Clients start with the **v3 handshake** by default:
  - If the peer closes or resets the connection before returning the v3 identifier, or replies with the legacy v2 identifier, the client reconnects within the original connection deadline and falls back to **v2 dedicated RQ** (up to two hello exchanges per logical connection);
  - If the peer supports TCP only, the connection automatically falls back to TCP transport.

### 2.2 Choosing a Transport Mode

| Mode | Queue & Buffer Model | How to Enable | Key Advantages | Trade-offs / Constraints | Best For |
| --- | --- | --- | --- | --- | --- |
| **Dedicated RQ**<br>(Two-sided `SEND/RECV`) | One dedicated QP + RQ + CQ per connection with pre-posted fixed receive blocks (8 KiB by default) | Enabled by default | Low latency for small messages; no cross-connection queue contention | Idle connections still hold dedicated RQs/CQs and receive blocks; large messages fragment and can cause head-of-line blocking on the same connection | General low-latency RPCs with a moderate number of connections |
| **Shared Receive Queue (SRQ)**<br>(Two-sided `SEND/RECV`) | Dedicated QP/SQ per connection; connections on the same worker share an SRQ, RX/TX CQs, and a receive pool | Client `--rdma_connect_srq=true` (server accepts by default) | Greatly reduces receive buffer and CQ memory across many idle connections | Event mode + v3 handshake only; connections on the same worker contend for shared queues under heavy load | Massive downstream connection counts with sparse concurrent activity |
| **Dedicated RQ + One-sided READ** | Small messages stay on `SEND/RECV`; for large attachments, the receiver allocates exact target buffers and pulls data via `RDMA READ` | Set `--rdma_enable_read=true` on both peers | 2x higher large-message throughput and much lower CPU under concurrency; eliminates head-of-line blocking for small RPCs on the same connection; 64 KiB page-aligned receive buffers | Same trust domain only; requires a dedicated READ target memory pool; dedicated RQ v3 handshake only | Storage and AI training/inference workloads carrying ≥ 512 KiB attachments |

### 2.3 Event Mode vs. Polling Mode

- **Event mode (default, `--rdma_use_polling=false`)**: registers each `completion channel fd` with `EventDispatcher` to drive `PollCq`; consumes no idle CPU and supports dedicated RQ, one-sided READ, and SRQ.
- **Polling mode (`--rdma_use_polling=true`)**: spins `--rdma_poller_num` poller threads on CQs (with optional `--rdma_poller_yield`), avoiding interrupt and wakeup latency for ultra-low-latency dedicated RQ workloads (clients do not request SRQ in polling mode).
  - To run RDMA polling alongside external polling loops such as SPDK or `io_uring` on the same thread, call `brpc::rdma::InitPollingModeWithTag(tag, callback, init_fn, release_fn)` to invoke a custom callback on every polling iteration.

---

## 3. Two-sided Transport: Dedicated RQ and SRQ

### 3.1 Dedicated RQ (Default Mode)

- **Pre-created QP pool**:
  - At startup, bRPC pre-creates dedicated QPs/CQs according to `--rdma_prepared_qp_cnt` (default `1024`) and `--rdma_prepared_qp_size` (default `128`) to speed up connection setup; once exhausted, new connections create QPs dynamically using `--rdma_sq_size` / `--rdma_rq_size`.
  - Each pre-created entry uses `1 QP + 2 CQs + 1 fd` in event mode, or `1 QP + 1 CQ` (zero fds) in polling mode. Deployments primarily using SRQ can set `--rdma_prepared_qp_cnt=0` to skip pre-creation.
  - Closed connections destroy their QPs/CQs directly instead of resetting and recycling them, preventing late asynchronous hardware events from affecting new connections.
- **Zero-copy fragmented send and receive**:
  - On send, `IOBuf` block references are retained until the send CQE completes. Each SEND WR fits within the usable capacity of one peer receive block (8,160 B for a default 8 KiB block after its 32 B `IOBuf::Block` header); larger messages are automatically fragmented.
  - On receive, when `--rdma_recv_zerocopy=true` (default) and a fragment is at least `--rdma_zerocopy_min_size` (default 512 B), the receive block is handed up without copying; smaller fragments are copied into ordinary `IOBuf`s so receive blocks can be recycled immediately.
- **Sliding window and batched notifications**:
  - Sends are bounded by the peer's RQ window; the receiver returns credits via 32-bit `imm_data` piggybacked on reverse traffic (or standalone ACKs when reverse traffic is absent).
  - The sender selectively sets `IBV_SEND_SOLICITED` based on data volume, remaining window, and pending ACKs, and batches local send CQEs to reduce interrupt and CQ overhead.
- **Ordinary `IOBuf` registered memory pool**:
  - [`block_pool`](../../src/brpc/rdma/block_pool.cpp) manages 8 KiB / 64 KiB / 2 MiB blocks. Size `--rdma_memory_pool_initial_size_mb` for peak `IOBuf` usage to avoid runtime expansion and multi-region address lookups.

### 3.2 Shared Receive Queue (SRQ)

#### Enabling and Fallback

- **How to enable**: keep event mode (`--rdma_use_polling=false`) and set `--rdma_connect_srq=true` on the client. Servers accept incoming SRQ handshakes by default (`--rdma_accept_srq=true`, which can also be toggled at runtime via `/flags` when `immutable_flags=false` without disrupting existing SRQ connections).
- **Automatic fallback**: if the client runs in polling mode, fails to create local SRQ resources, or receives a refusal (`declined=true`) from the server, it falls back to **v3 dedicated RQ**; if dedicated RQ setup also fails or is declined, it falls back to **TCP** (connecting to a TCP-only server may open one extra TCP connection during fallback).

#### Resource Model, Advantages, and Limitations

Up to 4 SRQ workers (`--rdma_srq_workers` by default) are created on demand per `bthread` tag. Each connection is permanently assigned to one worker, whose queues are processed by a `bthread` upon completion events without occupying dedicated persistent threads:

- **Advantages**:
  - **Lower idle memory**: connections on the same worker share an SRQ, RX CQ, TX CQ, and receive pool; only QP/SQ and Socket state are allocated per connection.
  - **Immediate initial send window**: the handshake establishes `--rdma_srq_window` credits upfront so the first send needs no credit round-trip; subsequent credits are requested via soft / hard requests and replenished via piggybacked or standalone `grant`s.
  - **Adaptive zero-copy**: fragments at least `--rdma_zerocopy_min_size` are delivered zero-copy while spare blocks are plentiful, and fall back to copying when spare blocks run low so slow consumers cannot exhaust the shared receive pool.
- **Limitations**:
  - **Contention within a worker**: concurrent bursts across connections on the same worker share SRQ receive depth and TX CQ credits (without strict per-connection fairness), which may cause `grant` waits or RNR retries under heavy load.
  - **Shared fault domain**: a fatal hardware error on a shared SRQ or shared CQ affects all connections assigned to that worker.

#### Capacity Planning and Tuning

With default 8 KiB receive blocks, each worker posts 2,048 receive buffers (~16 MiB) and caps its receive pool at 16,384 blocks (~128 MiB), totaling up to **~512 MiB** across 4 workers (excluding QP/CQ metadata and the ordinary `IOBuf` pool). Keep the following constraints in mind when tuning:

- `rdma_srq_pool_blocks` **must exceed** `rdma_srq_depth`: leave enough spare blocks for upper layers to hold zero-copy data without forcing copy fallback (grown pool segments are not shrunk automatically when idle).
- `rdma_srq_window` is a logical per-connection send credit limit rather than reserved physical blocks: size `rdma_srq_depth` for concurrent active bursts rather than raising the window alone.
- `rdma_srq_tx_cq_size` **must exceed** `rdma_srq_control_reserve`.
- `--rdma_sq_size`, `--rdma_rq_size`, and `--rdma_cqe_poll_once` **apply only to dedicated RQs**, not SRQ (use `--rdma_srq_*` for SRQ; global `--rdma_max_sge` still bounds SRQ send SGEs).

---

## 4. One-sided Transport: RDMA READ

For RPCs carrying large attachments, dedicated RQs combine two-sided `SEND` with one-sided `RDMA READ`:

- Small messages remain on low-latency `SEND/RECV`;
- For eligible large attachments, the sender transmits the RPC header, `meta`, serialized payload, and source memory descriptors over `SEND`, and the receiver allocates target buffers of the exact size and pulls the attachment via `RDMA READ`.

See the [RDMA One-sided Transport Design](https://github.com/apache/brpc/discussions/3808) for the architecture, wire format, and benchmark results.

### 4.1 Enabling and Automatic Path Selection

Set `--rdma_enable_read=true` on both client and server before RDMA initialization. Dedicated RQs negotiate one-sided READ capabilities (in-flight concurrency depth, per-transfer `read_max_size`, and maximum segment count) for `baidu_std` and `fb_rpc` during the v3 handshake.

> **Note**: Initializing the first RDMA Server or dedicated-RQ Channel creates the default READ target memory pool at `--rdma_read_pool_initial_mb` (1 GiB by default). If memory allocation or MR registration fails, that `Server::Start` or `Channel::Init` fails directly (an SRQ-preferring client defers pool creation until falling back to a dedicated RQ, at which point failure aborts the handshake rather than silently downgrading to two-sided SEND).

Requests and responses select paths independently. Most workloads only need to tune `--rdma_read_min_size`. A complete attachment of `B` bytes uses `RDMA READ` when all conditions below hold; **if any check fails, the message seamlessly falls back to ordinary `SEND` before emitting a READ header** (selection implementation: [`SelectReadSuffix`](../../src/brpc/rdma/read_frame.cpp)):

| Check | Requirement | Flag / Default |
| --- | --- | --- |
| **Connection capability** | Dedicated RQ v3 handshake negotiated READ, with in-flight READ depth > 0 in this direction | `--rdma_enable_read=true` |
| **Total attachment size `B`** | `B >= max(local, peer rdma_read_min_size)`, and within local `max_body_size`, `INT32_MAX`, and peer-advertised `read_max_size` | `--rdma_read_min_size=524288` (512 KiB)<br>`--max_body_size=67108864` (64 MiB) |
| **Source MR permissions** | Every memory range covered by the attachment is registered with `REMOTE_READ` (zero `rkey` is valid; blocks marked `LOCAL_ONLY` or carrying only a legacy `lkey` cannot use READ) | See Sections 4.2 and 5 |
| **Coalesced segments `N`** | After merging contiguous ranges sharing the same `rkey`, `N <= min(1024, peer limit)` | Negotiated during handshake |
| **Segment cost** | When `S > 0`, requires `N <= 1 + ceil(B / S)` (accommodates unaligned head/tail page slices, e.g., up to 9 segments for 512 KiB; a 1 MiB attachment built from default 8 KiB blocks spans ~129 segments and falls back to SEND) | `--rdma_read_segment_cost=65536` (64 KiB; set to `0` to disable this check alone) |

### 4.2 Sender Side: Building Attachments and Backpressure

Ordinary `IOBuf::append()` writes into 8 KiB blocks with embedded 32 B headers, leaving payloads non-contiguous so large attachments fall back to `SEND`. Use either of the following two patterns so outgoing attachments qualify for `RDMA READ`:

1. **Copy into contiguous blocks from the built-in READ source pool with `MakeReadSourceAppender(block_size)`**:

   ```cpp
   #include "brpc/rdma/memory_allocator.h"

   // Pass the desired contiguous block capacity (pass total attachment size if it fits in one Arena)
   butil::IOBufAppender out = brpc::rdma::MakeReadSourceAppender(payload.size());
   if (out.append(payload.data(), payload.size()) != 0) {
       cntl.SetFailed("Cannot build request attachment");
       return;
   }
   out.move_to(cntl.request_attachment());  // Or dst.append(out.buf().movable()) to append
   ```

   When READ is disabled or the device cannot negotiate it, warmup returns zero without registering the default source pool. The appender uses ordinary `IOBuf` blocks unless you supply a custom provider.

   - **Default READ source pool sizing**: independent of the receive target pool, managed in 64 KiB pages, and unaffected by `max_body_size`:
     - `--rdma_read_source_pool_initial_mb` (default `256` MiB): registered synchronously on first use; call `brpc::rdma::WarmUpDefaultReadSourcePool()` at startup to pre-warm registration before serving traffic;
     - `--rdma_read_source_pool_mb` (default `1024` MiB): maximum capacity (set to `0` to disable the default source pool);
     - `--rdma_read_source_pool_arena_mb` (default `64` MiB): single Arena size (power of two from 1 to 2048); initial and max capacities must be multiples of Arena size, and a single block cannot exceed one Arena (for larger attachments, pass a `block_size` at most one Arena to span multiple blocks).
   - **Graceful fallback on exhaustion**: if no existing Arena has a large enough contiguous block, a new Arena is registered in the background while remaining bytes of the current write fall back to ordinary `IOBuf` blocks without failing the write. You can also pass a custom `RegisteredBlockProvider` to `MakeReadSourceAppender(block_size, provider)`.

2. **Zero-copy wrap pre-registered user memory**: obtain `{lkey, rkey}` from the four-argument `RegisterMemoryForRdma` and attach ranges via `brpc::rdma::AppendRegisteredMemory` (see [Section 5](#5-registering-external-user-memory-for-zero-copy)).

- **Sender socket watermark and source reclamation**:
  - Published READ attachment bytes count toward the sending Socket's `_unwritten_bytes`; exceeding `--socket_max_unwritten_bytes` (default 64 MiB) causes subsequent ordinary writes to return `EOVERCROWDED`.
  - Only `READ_DONE` adds the attachment size to the socket’s output byte count.
  - Upon receiving `READ_DONE` or `READ_REJECTED` (or after QP destroy / `RESET` on disconnect), bRPC subtracts the bytes and drops source `IOBuf` references outside internal locks (avoid blocking inside custom deleters, which would stall other QPs on the same poller).

### 4.3 Receiver Side: Default Target Pool and Custom Allocators

#### Default Buddy Target Pool and Rejection Error Codes

- **64 KiB page alignment and multi-segment stitching**:
  - All READ connections in a process share one `ReadTargetAllocator`. The default sharded Buddy target pool allocates **64 KiB pages** (out-of-line metadata; every segment starts on a page boundary and all segments except the last have page-multiple lengths).
  - It prefers a contiguous range within one Arena, stitching pages within or across Arenas via multiple local SGEs when fragmented.
  - Check `attachment.backing_block_num() == 1` before reading a received attachment through a single raw pointer. A server can echo or forward an attachment zero-copy via `cntl->response_attachment().swap(cntl->request_attachment())`.
- **Asynchronous queuing and bounded rejection**:
  - When pages are temporarily scarce, requests wait asynchronously in a near-FIFO queue for page returns or background Arena growth without blocking subsequent ordinary `SEND` RPCs on the same connection.
  - `--rdma_read_max_pending_inline_bytes` (default 64 MiB; **keep positive in production**) caps total inline bytes queued for target allocation per connection, and `--rdma_read_allocation_timeout_ms` (default 30,000 ms) bounds each wait.
  - When over budget, timed out, or rejected by a custom allocator before READ WRs are posted, the receiver replies `READ_REJECTED`; **the connection stays healthy and rejections are excluded from circuit breaker statistics**:

| Where Allocation Is Rejected | RPC Error Code | Meaning and Default Retry Behavior |
| --- | --- | --- |
| Server cannot allocate request attachment | `EREADALLOC` | Service method has not run; if retries remain, the client retries and prefers another server instance |
| Client cannot allocate response attachment | `EREADRESPALLOC` | Service method may already have executed; not retried automatically by default |

#### Custom Target Allocator Quick Reference

Both built-in target pools register memory for local writes and remote reads, including memory supplied through `memory_backend`. To manage registration yourself or use `LOCAL_ONLY` memory, implement `RegisteredBlockProvider` or `ReadTargetAllocator`.

To back target buffers with Hugepages, SPDK DMA memory, or an application cache pool, install a custom allocator via `SetReadTargetAllocator()` after RDMA initialization and **before starting the first RDMA Server or dedicated-RQ Channel** (see [`brpc/rdma/memory_allocator.h`](../../src/brpc/rdma/memory_allocator.h) for the full `ReadTargetFuture` contract):

| Scenario | How to Integrate | Behavior When Out of Space |
| --- | --- | --- |
| Use Hugepages / SPDK DMA memory while keeping multi-segment stitching, FIFO queuing, and background growth | Set `ReadTargetPoolOptions::memory_backend` and call `NewBuddyReadTargetAllocator(options)` | Built-in FIFO async queuing and background growth; rejects with `ENOBUFS` on timeout |
| Require **single-segment contiguous** target buffers (per-transfer limit bounded by one Arena) | Call `NewContiguousReadTargetAllocator(options)` to create a fixed-capacity contiguous pool | Returns `EAGAIN` immediately without stitching or queuing |
| Wrap an existing synchronous single-block pool | Implement `RegisteredBlockProvider` (override `MaxBlockSize()` if bounded) and wrap with `MakeSyncReadTargetAllocator()` | Rejects the READ immediately with the positive `errno` returned by `Allocate()` |
| Custom multi-segment or external async allocation queue | Subclass `ReadTargetAllocator::Allocate()` to return a non-blocking `ReadTargetFuture` on the CQ thread | Return `Ready`/`Error` inline, or fulfill asynchronously via `MakeReadTargetPromise()` |

#### Using SPDK DMA Memory

The example below installs a Buddy target pool backed by SPDK DMA memory (256 MiB initial registration, growing on demand up to 4 GiB):

```cpp
#include <errno.h>
#include <memory>
#include <utility>
#include <spdk/env.h>
#include "brpc/rdma/memory_allocator.h"
#include "brpc/rdma/rdma_helper.h"

int SetSpdkReadMemory() {
    brpc::rdma::GlobalRdmaInitializeOrDie();
    brpc::rdma::ReadTargetPoolOptions options;
    options.arena_size = 64UL << 20;   // 64 MiB per arena
    options.arena_count = 4;           // 256 MiB initial
    options.max_arena_count = 64;      // 4 GiB max
    options.memory_backend = {
        [](size_t bytes) { return spdk_dma_malloc(bytes, 4096, nullptr); },
        spdk_dma_free
    };
    auto pool = brpc::rdma::NewBuddyReadTargetAllocator(options);
    if (!pool) {
        return errno;
    }
    return brpc::rdma::SetReadTargetAllocator(std::move(pool));
}
```

Usage notes:

- The `memory_backend` callbacks may run concurrently. When tearing down a region, the pool deregisters the MR before calling `free`, so keep the SPDK environment alive until the last region is freed.
- Small attachments falling back to `SEND` come from ordinary receive blocks, and slicing an `IOBuf` can shift its starting offset or tail length. Before submitting asynchronous NVMe I/O, verify controller page alignment, NVMe DMA mapping, and LBA length alignment, and hold an `IOBuf` reference until the NVMe completion callback fires.

---

## 5. Registering External User Memory for Zero-copy

Attaching unregistered external memory via `append_user_data()` fails with `ERDMAMEM` on RDMA send. Initialize RDMA first, then pick the registration API matching whether peers need `RDMA READ` access (header: [`brpc/rdma/rdma_helper.h`](../../src/brpc/rdma/rdma_helper.h)):

### 5.1 Local Send Only (SEND)

- **Recommended (supports valid zero `lkey`s)**: call `RegisterMemoryForRdma(buf, len, brpc::rdma::RdmaAccess::LOCAL_ONLY, &keys)` (returns `0` on success) and wrap blocks or subranges via `brpc::rdma::AppendRegisteredMemory(&iobuf, ptr, size, deleter, keys, brpc::rdma::RdmaAccess::LOCAL_ONLY)` (an empty `deleter` leaves lifetime management to the caller).
- **Legacy overload**: call two-argument `RegisterMemoryForRdma(buf, len)` and pass the returned `lkey` (`1..UINT32_MAX`) as `meta` to `append_user_data_with_meta` (SEND uses that key directly and disables inline on the WR; `meta` may be omitted only when wrapping the exact registration base address, whereas subranges require an explicit key).

### 5.2 Local Send and Remote Read (SEND + READ)

Call the four-argument `RegisterMemoryForRdma` overload with `RdmaAccess::REMOTE_READ` to register local write and `REMOTE_READ` permissions in one MR, then pass `{lkey, rkey}` to `brpc::rdma::AppendRegisteredMemory` (register a large region once and slice sub-blocks concurrently):

```cpp
brpc::rdma::MemoryRegistration keys;
int err = brpc::rdma::RegisterMemoryForRdma(
    region_base, region_len, brpc::rdma::RdmaAccess::REMOTE_READ, &keys);
if (err != 0) {
    // Handle registration error
}

// Wrap any subrange inside the registered region for both RDMA READ and SEND
brpc::rdma::AppendRegisteredMemory(
    &cntl.request_attachment(), sub_ptr, sub_len, my_sub_block_deleter,
    keys, brpc::rdma::RdmaAccess::REMOTE_READ);
```

### 5.3 Safe Deregistration and Reclamation

Once all sub-blocks in a registered region have been returned and all in-flight transfers using it have completed, call `brpc::rdma::ReleaseRegisteredMemory(region_base, free_region)` to deregister the MR and free the underlying memory:

- **Do not hold locks acquired by `free_region`**: while RDMA is active, bRPC offloads `ibv_dereg_mr` to a background `bthread` (or a detached `pthread` if `bthread` scheduling fails) and invokes `free_region(region_base)` on success; after RDMA shutdown, deregistration and `free_region` **run synchronously on the calling thread**.
- **Failure pinning protection**: if scheduling or `ibv_dereg_mr` fails, bRPC logs an error and retains the kernel-pinned virtual address range and deleter closure in place rather than freeing pinned pages early or retrying indefinitely; reuse the address range only after `free_region` runs.

---

## 6. Compatibility and Security Boundaries

- **Trust domain boundary**:
  - With the default `--rdma_enable_read=false`, the ordinary RDMA `block_pool` registers MRs for local access only.
  - With `--rdma_enable_read=true`, MRs in the ordinary `block_pool`, the default READ source pool, and the default READ target pool include `IBV_ACCESS_REMOTE_READ`. Because hardware `rkey` authorization applies to an entire MR, publishing a block's `rkey` physically permits the peer to read other blocks within the same MR. **Enable one-sided READ only when both peers belong to the same trust domain.**
- **Protocol authentication constraints for one-sided READ**:
  - One-sided READ frames require `InputMessageHandler::verify` to be null or set to the protocol's built-in verifier (`baidu_std` servers can still supply a custom `Authenticator` via `ServerOptions.auth` as usual).
  - If a custom low-level `verify` callback is installed, the receiver closes the connection with `EPROTONOSUPPORT` upon encountering a READ frame (two-sided SEND and TCP are unaffected).

---

## 7. Configuration Parameters Reference

### 7.1 Device Selection, Handshake, and Debugging

| Flag | Default | Description |
| --- | --- | --- |
| `rdma_device` | `""` | IB / RoCE NIC device name; empty selects the first `ACTIVE` device automatically |
| `rdma_port` | `1` | NIC port number (typically `1` for RoCE) |
| `rdma_gid_index` | `-1` | Local GID table index; `-1` selects the highest available index |
| `rdma_ece` | `false` | Enable end-to-end ECE (Enhanced Connection Establishment) negotiation in the v3 handshake; degrades automatically if unsupported |
| `rdma_trace_verbose` | `false` | Log verbose RDMA handshake and connection state transitions |
| `rdma_client_handshake_version` | `3` | **Deprecated** (retained for CLI compatibility); clients always try v3 first and fall back to v2 as needed |

### 7.2 Dedicated RQ, Polling Mode, and Ordinary Memory Pool

| Flag | Default | Description |
| --- | --- | --- |
| `rdma_sq_size` | `128` | Send Queue (SQ) depth for dynamically created dedicated QPs (does not apply to SRQ) |
| `rdma_rq_size` | `128` | Receive Queue (RQ) depth for dynamically created dedicated QPs (does not apply to SRQ) |
| `rdma_prepared_qp_size` | `128` | SQ / RQ depth of dedicated QPs pre-created at startup |
| `rdma_prepared_qp_cnt` | `1024` | Number of dedicated QPs pre-created per process; set to `0` to allocate on demand |
| `rdma_max_sge` | `0` | Maximum SGEs per send WR; `0` uses the NIC's supported limit (applies to both dedicated RQ and SRQ) |
| `rdma_cqe_poll_once` | `32` | Maximum CQEs retrieved per CQ poll on dedicated RQs |
| `rdma_recv_block_type` | `"default"` | Two-sided receive buffer block size: `default` (8 KiB), `large` (64 KiB), or `huge` (2 MiB) |
| `rdma_recv_zerocopy` | `true` | Enable zero-copy on two-sided receive |
| `rdma_zerocopy_min_size` | `512` | Minimum fragment size in bytes for receive zero-copy (smaller fragments are copied to recycle receive blocks quickly) |
| `rdma_use_polling` | `false` | Enable CQ polling mode (dedicated RQ only; clients do not request SRQ when enabled) |
| `rdma_poller_num` | `1` | Number of poller threads in polling mode |
| `rdma_poller_yield` | `false` | Whether poller threads voluntarily yield the CPU on each iteration |
| `event_dispatcher_edisp_unsched` | `false` | Whether `EventDispatcher` (for both TCP and RDMA) is marked unschedulable |
| `rdma_disable_bthread` | `false` | Dispatch two-sided messages inline and use `BTHREAD_ATTR_PTHREAD` for pollers. One-sided RDMA READ receive waits and asynchronous Buddy pool wakeups still use normal bthreads to avoid blocking the CQ |
| `rdma_memory_pool_initial_size_mb` | `1024` | Initial size of the ordinary `IOBuf` registered memory pool (MB) |
| `rdma_memory_pool_increase_size_mb` | `1024` | Dynamic expansion increment of the ordinary `IOBuf` registered memory pool (MB) |
| `rdma_memory_pool_max_regions` | `3` | Maximum number of regions in the ordinary `IOBuf` registered memory pool |
| `rdma_memory_pool_buckets` | `4` | Number of buckets used to reduce lock contention in the ordinary `IOBuf` pool |
| `rdma_memory_pool_tls_cache_num` | `128` | Number of blocks cached per thread (TLS) in the ordinary `IOBuf` pool |
| `rdma_memory_pool_user_specified_memory` | `false` | Let the application supply backing memory for the ordinary pool manually via `ExtendBlockPoolByUser()` |

### 7.3 One-sided RDMA READ

| Flag | Default | Description |
| --- | --- | --- |
| `rdma_enable_read` | `false` | Enable one-sided RDMA READ negotiation and transfers on dedicated RQs (must be set on both peers before initialization) |
| `rdma_read_min_size` | `524288` | Minimum attachment size in bytes eligible for one-sided READ (positive, set before initialization). The handshake uses the larger of the two values. |
| `rdma_read_segment_cost` | `65536` | Sender segment cost `S` in bytes (default 64 KiB), requiring coalesced segments `N <= 1 + ceil(B / S)`; `0` disables this check |
| `rdma_read_source_pool_initial_mb` | `256` | Capacity registered synchronously on first use of the default READ source pool (MiB) |
| `rdma_read_source_pool_mb` | `1024` | Maximum capacity of the default READ source pool (MiB); `0` disables the default source pool |
| `rdma_read_source_pool_arena_mb` | `64` | Single Arena size of the default READ source pool (MiB, power of two from 1 to 2048) |
| `rdma_read_pool_initial_mb` | `1024` | Initial registered capacity of the default READ target pool (MiB) |
| `rdma_read_pool_mb` | `4096` | Maximum capacity of the default READ target pool (MiB) |
| `rdma_read_max_pending_inline_bytes` | `67108864` | Per-connection cap on total inline bytes of READs queued waiting for target memory (default 64 MiB; keep positive in production) |
| `rdma_read_allocation_timeout_ms` | `30000` | Maximum wait time in milliseconds for a queued READ target allocation before rejecting with `ENOBUFS` |

### 7.4 Shared Receive Queue (SRQ)

Except for the process-wide switches `rdma_connect_srq` and `rdma_accept_srq`, all queue and pool capacities below apply **per SRQ worker**:

| Flag | Default | Description |
| --- | --- | --- |
| `rdma_connect_srq` | `false` | Prefer SRQ on outgoing client v3 handshakes (effective in event mode only) |
| `rdma_accept_srq` | `true` | Accept new incoming SRQ handshakes on the server (modifiable at runtime via `/flags` without affecting established connections) |
| `rdma_srq_workers` | `4` | Maximum number of SRQ workers per `bthread` tag |
| `rdma_srq_depth` | `2048` | Target number of receive WRs posted per worker SRQ (also sets shared RX CQ capacity) |
| `rdma_srq_pool_blocks` | `16384` | Maximum receive pool blocks per worker (must exceed `rdma_srq_depth`) |
| `rdma_srq_pool_grow_blocks` | `256` | Number of blocks added per background expansion step when free blocks run low |
| `rdma_srq_pool_growth_retry_ms` | `100` | Retry interval in milliseconds after a failed background allocation or MR registration |
| `rdma_srq_pool_hugepages` | `false` | Align receive pool memory to 2 MiB and advise the kernel to back it with Transparent Huge Pages (THP) |
| `rdma_srq_window` | `512` | Logical send credit window advertised per SRQ connection (in data WRs) |
| `rdma_srq_sq_size` | `128` | Per-connection SQ depth in SRQ mode (includes reserved control slots) |
| `rdma_srq_tx_cq_size` | `8192` | Total capacity of each worker's shared TX CQ (must exceed `rdma_srq_control_reserve`) |
| `rdma_srq_control_reserve` | `64` | Slots reserved in the shared TX CQ for standalone `grant` control messages |
| `rdma_srq_max_sge` | `4` | Maximum SGEs per send WR in SRQ mode (also bounded by `rdma_max_sge` and NIC limits) |
| `rdma_srq_inline_size` | `128` | Requested `IBV_SEND_INLINE` bytes when creating QPs in SRQ mode |
