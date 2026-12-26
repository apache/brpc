# Build

RDMA currently builds and runs only on Linux and requires a compatible NIC and driver.

Using config_brpc:

```bash
sh config_brpc.sh --with-rdma --headers="/usr/include" --libs="/usr/lib64 /usr/bin"
make

cd example/rdma_performance  # Example
make
```

Using CMake:

```bash
mkdir bld && cd bld && cmake -DWITH_RDMA=ON ..
make

cd example/rdma_performance  # Example
mkdir bld && cd bld && cmake ..
make
```

Using Bazel:

```bash
# Server
bazel build --define=BRPC_WITH_RDMA=true example:rdma_performance_server
# Client
bazel build --define=BRPC_WITH_RDMA=true example:rdma_performance_client
```

# Basic Implementation

RDMA transfers data through the verbs API while reusing bRPC's Socket interface. By default, each connection has its own receive queue, referred to here as a dedicated RQ. `RdmaTransport` handles Socket integration and TCP fallback, `RdmaEndpoint` handles the handshake and message parsing, and `RqConnection` manages each connection's QP and dedicated RQ/CQ. EventDispatcher dispatches completion notifications. `RqConnection::PollCq` processes CQ entries and passes received data to InputMessenger through `RdmaEndpoint::Deliver`. See the [dedicated RQ implementation](../../src/brpc/rdma/rq_connection.cpp).

The dedicated RQ implementation precreates a batch of QPs and CQs for new connections. These resources are destroyed when a connection closes, rather than resetting the QP and returning it to the pool. This prevents asynchronous events from an old connection from affecting a new one. Once the precreated resources are used up, new connections create their own QPs and CQs.

bRPC uses RDMA RC mode, with one QP per `RdmaEndpoint`. Connection setup first exchanges parameters such as GID and QPN over TCP, then establishes the RDMA connection. This handshake reuses bRPC's AppConnect mechanism. After RDMA is established, the TCP connection remains in the EST state but no longer carries application data. Closing the TCP connection also fails the corresponding RDMA connection.

Each new logical connection starts with handshake v3. If the server closes or resets the first connection before returning v3 magic, or replies with v2 magic, the client reconnects with v2 and a dedicated RQ. Each logical connection uses at most two hello exchanges, both under the original connection deadline. A truncated v3 frame, a parse error, or a handshake timeout fails the connection.

`RqConnection` uses IOBuf to support zero-copy sends and receives. On send, `_sbuf` retains references to data blocks until completion is confirmed. On receive, `_rbuf` holds preallocated IOBuf blocks, which are submitted to the NIC through receive requests. Receive blocks have a fixed size, using 8 KiB blocks by default. A single send work request (WR) cannot exceed the usable capacity of the peer's receive block. Larger RPCs are split into fragments that fit this limit.

`RqConnection` uses a sliding window to limit sends so that the sender does not exceed the peer's receive capacity. The receiver returns send credits through ACKs. ACKs use immediate data and can accompany data sent in the reverse direction, reducing the need for separate control messages.

To reduce notifications, `RqConnection` selects which send requests carry the solicited flag based on data volume, remaining window capacity, and ACK count. This controls receive completion notifications at the peer. The sender also uses batched completion reporting to reduce the number of CQEs.

RDMA buffers need to be registered with the NIC before use. Registration is expensive, so bRPC manages ordinary IOBuf blocks through a registered memory pool. See the [memory pool implementation](../../src/brpc/rdma/block_pool.cpp). Sizing the initial pool for peak IOBuf usage can reduce runtime allocation and registration costs.

Applications can also manage their own send buffers. Register the memory with `rdma::RegisterMemoryForRdma`, then pass the returned lkey as the meta argument to `IOBuf::append_user_data_with_meta`. See the [memory registration interface](../../src/brpc/rdma/rdma_helper.h).

During initialization, bRPC queries NIC capabilities and selects the device, port, GID, and other parameters. If the defaults do not suit the network, use the configuration parameters below to override them. See the [RDMA initialization implementation](../../src/brpc/rdma/rdma_helper.cpp).

The dedicated RQ implementation uses event mode by default. Set `rdma_use_polling=true` to enable polling. `rdma_poller_num` controls the number of pollers, and `rdma_poller_yield` controls whether they voluntarily yield the CPU. Polling mode also supports a callback on each iteration for integration with systems such as io_uring or SPDK.

`event_dispatcher_edisp_unsched` affects EventDispatcher in both TCP and RDMA modes. It defaults to `false`, meaning EventDispatcher is schedulable. Setting it to `true` makes EventDispatcher unschedulable.

# Shared Receive Queue (SRQ)

SRQ (Shared Receive Queue) lets multiple connections share a receive queue and preallocated buffers, reducing receive resource usage. Each connection still has its own RC QP and send queue (SQ). Connections on the same worker share the SRQ, receive completion queue (RX CQ), send completion queue (TX CQ), and receive memory pool.

Each bthread tag has four workers by default, created on demand, and each connection is assigned to one worker. A worker manages one SRQ and processes its queues in a bthread when events arrive. It does not occupy a dedicated persistent thread.

`RdmaEndpoint` selects `RqConnection` (dedicated RQ/CQ) or `SrqConnection` (shared SRQ/CQ) through the [RdmaConnection interface](../../src/brpc/rdma/rdma_connection.h). Both pass data to InputMessenger through `RdmaEndpoint::Deliver`.

## Use Cases

SRQ suits RPC workloads with many connections and sparse requests. For example, a client may connect to many shards or downstream nodes while only a few connections are active at a time. With dedicated RQs, every connection reserves receive blocks and CQs, so memory use grows with the connection count. SRQ shares these resources at the worker level, allowing capacity to be sized for concurrent activity.

For sustained high concurrency on a single connection, or a few continuously busy connections, SRQ saves less memory, and contention for shared resources may affect throughput and tail latency. Compare memory use, CPU use, throughput, and P50/P99 latency under the expected connection count, active fraction, message sizes, and bursts.

## Advantages

- **Lower receive resource usage**: Connections share receive blocks and CQs, avoiding separate receive buffer allocations for every idle connection. QPs, SQs, send records, and Socket state are still allocated per connection.
- **No credit request before the first send**: The handshake establishes the initial send window, so the connection can send data immediately. Later, soft requests and hard requests ask the peer for more send credits through grants. A grant can accompany reverse-direction data or be sent as a separate control message when needed.
- **Zero-copy support**: Sends can reference registered IOBuf data directly. With `rdma_recv_zerocopy` enabled, a received fragment can be passed to the application without copying if it is at least `rdma_zerocopy_min_size` bytes and enough free blocks remain. Small fragments, or fragments received when free blocks are scarce, are copied into ordinary IOBufs so the original receive blocks can be reused immediately. This prevents incomplete messages or long-lived attachments from occupying all receive buffers.

## Limitations

- **Contention between connections**: Connections on a worker share receive capacity, TX CQ credits, and CQ processing capacity. Concurrent bursts may wait for send credits or trigger RNR retries when the peer has no receive request available. TX CQ credit allocation does not currently guarantee strict fairness between connections. A fatal error in a shared CQ or SRQ affects every connection on that worker.
- **Local requirements.** SRQ requires the v3 handshake, event mode, and sufficient NIC and driver resources. In polling mode the client requests a dedicated RQ in its first hello, even when it prefers SRQ.
- **Handshake fallback.** If the client cannot allocate an SRQ QP before its first hello, it tries a dedicated RQ on the original TCP connection. A v3 server sets `declined=true` only when refusing the handshake and zeroes the required fields for older clients. When the field is absent, the client recognizes a legacy refusal if the required fields are all zero or contain valid dedicated RQ parameters with `qp_num=0`. On a refusal, on a valid dedicated RQ reply, or when local SRQ activation fails, the client sends `ACK=0` to finish the exchange. It then allocates a dedicated QP and reconnects with v3. If allocation fails, the client uses TCP on the original connection. If the second exchange is declined, it uses TCP on the second connection. TCP-only servers send the same refusal, so clients that request SRQ may open one extra connection.

## Usage

With RDMA enabled, set `rdma_connect_srq=true` on the client to request SRQ first. Both peers use event mode (the default). The server accepts SRQ requests by default and creates or reuses a worker on demand. To decline new SRQ requests, set `rdma_accept_srq=false` on the server. See [SRQ Flags and Parameters](#srq-flags-and-parameters).

## Capacity Planning

`rdma_recv_block_type` controls receive block size, which defaults to 8 KiB. With the default settings, each worker's 2048 SRQ receive buffers occupy about 16 MiB, and its receive pool can grow to about 128 MiB. Four workers can therefore use about 512 MiB for receive pools. These figures count only receive block memory. Metadata, QPs, SQs, CQs, and the ordinary IOBuf pool add further overhead.

Initialization preallocates `rdma_srq_depth` receive blocks plus spare blocks. When free blocks run low, a background task grows the pool in segments. `rdma_srq_pool_blocks` is a capacity limit, not the initial allocation size, an RPC message size limit, or a process memory limit. Allocated segments are not currently released automatically when idle. IOBufs used to copy received data come from the ordinary memory pool, controlled by `rdma_memory_pool_*`.

When tuning these parameters:

- `rdma_srq_pool_blocks` must exceed `rdma_srq_depth`. Leave enough spare blocks to continue receiving without copying while the application or parser holds receive data. When spare blocks run low, receives use copying instead.
- `rdma_srq_window` controls send credits per connection. It does not reserve an equivalent number of physical receive blocks for that connection. Size the receive queue for bursts from concurrently active connections. Increasing only the send window may add pressure to the receive queue.
- `rdma_srq_tx_cq_size` must exceed `rdma_srq_control_reserve`. The number of send requests that can be posted is also limited by each connection's SQ and send window. Increasing just one limit may not improve throughput.
- Increasing `rdma_srq_workers` distributes connection processing across more workers but also increases memory use for SRQs, CQs, and receive pools. Each connection remains assigned to one worker.

`rdma_sq_size`, `rdma_rq_size`, and `rdma_cqe_poll_once` apply to dedicated RQs, not SRQ. SRQ reads at most 32 CQEs per TX or RX CQ poll. The global `rdma_max_sge` setting still limits the number of SGEs in SRQ sends. Receive depth, CQ capacity, SGE count, and inline size are also constrained by NIC and driver capabilities.

# One-sided RDMA READ

For RPCs carrying large attachments, dedicated RQs combine two-sided `SEND` with one-sided `RDMA READ`:

- Small messages remain on low-latency `SEND/RECV`;
- For eligible large attachments, the sender transmits the RPC header, `meta`, serialized payload, and source memory descriptors over `SEND`, and the receiver allocates target buffers of the exact size and pulls the attachment via `RDMA READ`.

See the [RDMA One-sided Transport Design](https://github.com/apache/brpc/discussions/3808) for the architecture, wire format, and benchmark results.

## Enabling and Automatic Path Selection

Set `--rdma_enable_read=true` on both client and server before calling `brpc::rdma::GlobalRdmaInitializeOrDie()`. READ works in both event and polling modes. Dedicated RQs negotiate one-sided READ capabilities (in-flight concurrency depth, per-transfer `read_max_size`, and maximum segment count) for `baidu_std` and `fb_rpc` during the v3 handshake.

> **Note**: Initializing the first RDMA Server or dedicated-RQ Channel creates the default READ target memory pool at `--rdma_read_pool_initial_mb` (1 GiB by default). If memory allocation or MR registration fails, that `Server::Start` or `Channel::Init` fails directly (an SRQ-preferring client defers pool creation until falling back to a dedicated RQ, at which point failure aborts the handshake rather than silently downgrading to two-sided SEND).

Requests and responses select paths independently. Most workloads only need to tune `--rdma_read_min_size`. A complete attachment of `B` bytes uses `RDMA READ` when all conditions below hold; **if any check fails, the message seamlessly falls back to ordinary `SEND` before emitting a READ header** (selection implementation: [`SelectReadSuffix`](../../src/brpc/rdma/read_frame.cpp)):

| Check | Requirement | Flag / Default |
| --- | --- | --- |
| **Connection capability** | Dedicated RQ v3 handshake negotiated READ, with in-flight READ depth > 0 in this direction | `--rdma_enable_read=true` |
| **Total attachment size `B`** | `B >= max(local, peer rdma_read_min_size)`, and within local `max_body_size`, `INT32_MAX`, and peer-advertised `read_max_size` | `--rdma_read_min_size=524288` (512 KiB)<br>`--max_body_size=67108864` (64 MiB) |
| **Source MR permissions** | Every memory range covered by the attachment is registered with `REMOTE_READ` (zero `rkey` is valid; blocks marked `LOCAL_ONLY` or carrying only a legacy `lkey` cannot use READ) | See [Building attachments](#sender-side-building-attachments-and-backpressure) and [Registering external memory](#registering-external-user-memory-for-zero-copy) |
| **Coalesced segments `N`** | After merging contiguous ranges sharing the same `rkey`, `N <= min(1024, peer limit)` | Negotiated during handshake |
| **Segment cost** | When `S > 0`, requires `N <= 1 + ceil(B / S)` (accommodates unaligned head/tail page slices, e.g., up to 9 segments for 512 KiB; a 1 MiB attachment built from default 8 KiB blocks spans ~129 segments and falls back to SEND) | `--rdma_read_segment_cost=65536` (64 KiB; set to `0` to disable this check alone) |

## Sender Side: Building Attachments and Backpressure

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

2. **Zero-copy wrap pre-registered user memory**: obtain `{lkey, rkey}` from the four-argument `RegisterMemoryForRdma` and attach ranges via `brpc::rdma::AppendRegisteredMemory` (see [Registering external memory](#registering-external-user-memory-for-zero-copy)).

- **Sender socket watermark and source reclamation**:
  - Published READ attachment bytes count toward the sending Socket's `_unwritten_bytes`; exceeding `--socket_max_unwritten_bytes` (default 64 MiB) causes subsequent ordinary writes to return `EOVERCROWDED`.
  - Only `READ_DONE` adds the attachment size to the socket’s output byte count.
  - Upon receiving `READ_DONE` or `READ_REJECTED` (or after QP destroy / `RESET` on disconnect), bRPC subtracts the bytes and drops source `IOBuf` references outside internal locks (avoid blocking inside custom deleters, which would stall other QPs on the same poller).

## Receiver Side: Default Target Pool and Custom Allocators

### Default Buddy Target Pool and Rejection Error Codes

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

### Custom Target Allocator Quick Reference

Both built-in target pools register memory for local writes and remote reads, including memory supplied through `memory_backend`. To manage registration yourself or use `LOCAL_ONLY` memory, implement `RegisteredBlockProvider` or `ReadTargetAllocator`.

To back target buffers with Hugepages, SPDK DMA memory, or an application cache pool, install a custom allocator via `SetReadTargetAllocator()` after RDMA initialization and **before starting the first RDMA Server or dedicated-RQ Channel** (see [`brpc/rdma/memory_allocator.h`](../../src/brpc/rdma/memory_allocator.h) for the full `ReadTargetFuture` contract):

| Scenario | How to Integrate | Behavior When Out of Space |
| --- | --- | --- |
| Use Hugepages / SPDK DMA memory while keeping multi-segment stitching, FIFO queuing, and background growth | Set `ReadTargetPoolOptions::memory_backend` and call `NewBuddyReadTargetAllocator(options)` | Built-in FIFO async queuing and background growth; rejects with `ENOBUFS` on timeout |
| Require **single-segment contiguous** target buffers (per-transfer limit bounded by one Arena) | Call `NewContiguousReadTargetAllocator(options)` to create a fixed-capacity contiguous pool | Returns `EAGAIN` immediately without stitching or queuing |
| Wrap an existing synchronous single-block pool | Implement `RegisteredBlockProvider` (override `MaxBlockSize()` if bounded) and wrap with `MakeSyncReadTargetAllocator()` | Rejects the READ immediately with the positive `errno` returned by `Allocate()` |
| Custom multi-segment or external async allocation queue | Subclass `ReadTargetAllocator::Allocate()` to return a non-blocking `ReadTargetFuture` on the CQ thread | Return `Ready`/`Error` inline, or fulfill asynchronously via `MakeReadTargetPromise()` |

### Using SPDK DMA Memory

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

## Registering External User Memory for Zero-copy

Attaching unregistered external memory via `append_user_data()` fails with `ERDMAMEM` on RDMA send. Initialize RDMA first, then pick the registration API matching whether peers need `RDMA READ` access (header: [`brpc/rdma/rdma_helper.h`](../../src/brpc/rdma/rdma_helper.h)):

### Local Send Only (SEND)

- **Recommended (supports valid zero `lkey`s)**: call `RegisterMemoryForRdma(buf, len, brpc::rdma::RdmaAccess::LOCAL_ONLY, &keys)` (returns `0` on success) and wrap blocks or subranges via `brpc::rdma::AppendRegisteredMemory(&iobuf, ptr, size, deleter, keys, brpc::rdma::RdmaAccess::LOCAL_ONLY)` (an empty `deleter` leaves lifetime management to the caller).
- **Legacy overload**: call two-argument `RegisterMemoryForRdma(buf, len)` and pass the returned `lkey` (`1..UINT32_MAX`) as `meta` to `append_user_data_with_meta` (SEND uses that key directly and disables inline on the WR; `meta` may be omitted only when wrapping the exact registration base address, whereas subranges require an explicit key).

### Local Send and Remote Read (SEND + READ)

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

### Safe Deregistration and Reclamation

Once all sub-blocks in a registered region have been returned and all in-flight transfers using it have completed, call `brpc::rdma::ReleaseRegisteredMemory(region_base, free_region)` to deregister the MR and free the underlying memory:

- **Do not hold locks acquired by `free_region`**: while RDMA is active, bRPC offloads `ibv_dereg_mr` to a background `bthread` (or a detached `pthread` if `bthread` scheduling fails) and invokes `free_region(region_base)` on success; after RDMA shutdown, deregistration and `free_region` **run synchronously on the calling thread**.
- **Failure pinning protection**: if scheduling or `ibv_dereg_mr` fails, bRPC logs an error and retains the kernel-pinned virtual address range and deleter closure in place rather than freeing pinned pages early or retrying indefinitely; reuse the address range only after `free_region` runs.

## Compatibility and Security Boundaries

- **Trust domain boundary**:
  - With the default `--rdma_enable_read=false`, the ordinary RDMA `block_pool` registers MRs for local access only.
  - With `--rdma_enable_read=true`, MRs in the ordinary `block_pool`, the default READ source pool, and the default READ target pool include `IBV_ACCESS_REMOTE_READ`. Because hardware `rkey` authorization applies to an entire MR, publishing a block's `rkey` physically permits the peer to read other blocks within the same MR. **Enable one-sided READ only when both peers belong to the same trust domain.**
- **Protocol authentication constraints for one-sided READ**:
  - One-sided READ frames require `InputMessageHandler::verify` to be null or set to the protocol's built-in verifier (`baidu_std` servers can still supply a custom `Authenticator` via `ServerOptions.auth` as usual).
  - If a custom low-level `verify` callback is installed, the receiver closes the connection with `EPROTONOSUPPORT` upon encountering a READ frame (two-sided SEND and TCP are unaffected).

# Parameters

Configurable parameters:
* `rdma_trace_verbose`: Log RDMA connection setup details. Default: `false`.
* `rdma_client_handshake_version` is deprecated and retained for command-line compatibility. Clients always start with v3.
* `rdma_recv_zerocopy`: Enable zero-copy receives. Default: `true`.
* `rdma_zerocopy_min_size`: Minimum fragment size for zero-copy receives. Default: 512 B.
* `rdma_recv_block_type`: Receive buffer block type. Choices are `default` (8 KiB), `large` (64 KiB), and `huge` (2 MiB). Default: `default`.
* `rdma_prepared_qp_size`: Queue size of precreated QPs. Default: 128.
* `rdma_prepared_qp_cnt` sets the number of dedicated QPs precreated **per process**. The default is 1024. In event mode each entry uses one QP, two CQs, and one completion-channel fd. At the default count, the pool therefore uses 1024 QPs, 2048 CQs, and 1024 fds. In polling mode each entry uses one QP and one CQ shared by send and receive, with zero completion-channel fds. To keep allocating dedicated QPs on demand when upgrading a deployment that previously skipped precreation by enabling SRQ, set this flag to 0.
* `rdma_max_sge`: Maximum number of SGEs per send request. Default: 0, meaning the device's supported limit.
* `rdma_sq_size`: SQ size. Default: 128.
* `rdma_rq_size`: RQ size. Default: 128.
* `rdma_cqe_poll_once`: Maximum number of CQEs retrieved per CQ poll. Default: 32.
* `rdma_gid_index`: Local GID table index. Default: -1, meaning the highest available index.
* `rdma_port`: IB device port number. Default: 1.
* `rdma_device`: IB device name. Default: empty, meaning the first active device.
* `rdma_memory_pool_initial_size_mb`: Initial memory pool size in MB. Default: 1024.
* `rdma_memory_pool_increase_size_mb`: Memory pool growth increment in MB. Default: 1024.
* `rdma_memory_pool_max_regions`: Maximum number of memory pool regions. Default: 3.
* `rdma_memory_pool_buckets`: Number of memory pool buckets used to distribute lock contention. Default: 4.
* `rdma_memory_pool_tls_cache_num`: Number of blocks cached per thread. Default: 128.
* `rdma_use_polling`: Enable RDMA polling mode. Default: `false`.
* `rdma_poller_num`: Number of pollers. Default: 1.
* `rdma_poller_yield`: Whether pollers voluntarily yield the CPU. Default: `false`.
* `event_dispatcher_edisp_unsched`: Control whether EventDispatcher is unschedulable. Default: `false`. Set to `true` to make it unschedulable.
* `rdma_disable_bthread` defaults to `false`. When enabled, two-sided messages run inline and pollers use pthread attributes. READ receive waits and asynchronous pool wakeups still use normal bthreads to avoid blocking the CQ.

## One-sided RDMA READ Parameters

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

## SRQ Flags and Parameters

Configure the SRQ settings at process startup. You can also change `rdma_accept_srq` at runtime. Unless otherwise stated, capacities are **per worker**.

* `rdma_connect_srq` selects the receive queue requested on outgoing connections. The default is `false` (dedicated RQ). Set it to `true` to prefer SRQ.
* `rdma_accept_srq` controls SRQ admission for new incoming handshakes across the process. The default is `true`. Set it to `false` to silently reply with `declined=true` before allocating SRQ resources. The server continues to accept dedicated RQ requests over v2 and v3. Existing workers and receive pools remain available to established SRQ connections. The server reads this flag once per new incoming SRQ handshake and accepts runtime updates through `/flags` when `immutable_flags=false`.
* `rdma_srq_workers`: Number of workers per bthread tag. Default: 4.
* `rdma_srq_depth`: Target number of receive WRs posted to the SRQ. Also sets the requested RX CQ capacity. Default: 2048.
* `rdma_srq_pool_blocks` limits how many receive blocks each SRQ worker can hold. The default is 16384. Blocks posted to the SRQ, free blocks, and blocks held by upper layers for zero-copy receives all count toward the limit. The worker copies received data when spare blocks run low.
* `rdma_srq_window`: Send window advertised to the peer for each connection, used initially and restored by a grant. Measured in data WRs. Default: 512.
* `rdma_srq_sq_size`: SQ depth per connection, including slots reserved for control messages. Default: 128.
* `rdma_srq_tx_cq_size`: Capacity requested when creating the shared TX CQ. Default: 8192.
* `rdma_srq_control_reserve`: TX CQ credits reserved for standalone grant control messages. Default: 64.
* `rdma_srq_max_sge`: Maximum number of SGEs per send WR, also limited by the global `rdma_max_sge` setting and device capabilities. Default: 4.
* `rdma_srq_inline_size`: Inline size in bytes requested when creating a QP. Default: 128.
