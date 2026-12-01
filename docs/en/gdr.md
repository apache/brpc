# Compile

GPU Direct RDMA. GDR is a special mode of RDMA that allows data to be received directly into the GPU’s memory through RDMA.
Because GDR requires specific drivers and hardware support, it is currently only available for compilation and execution on Linux systems.
At present, GDR only supports the Baidu STD protocol.

Building GDR requires a CUDA development environment (`cuda_runtime.h`, `libcuda` and `libcudart`).
CMake honors the `CUDA_HOME` environment variable first and falls back to common locations such as
`/usr/local/cuda`, `/usr/include` and `/usr/lib64`; if nothing is found it fails with a message asking to set `CUDA_HOME`.

To use CMake:

```bash
cmake -B build -DWITH_GDR=ON   # WITH_GDR turns WITH_RDMA on automatically
cmake --build build -j6
```

Note that `libbrpc.a` bundles butil's GDR/CUDA code, so consumers linking the static library also need
`-lcuda -lcudart` (handled automatically by CMake's `BRPC_PRIVATE_LIBS` and Bazel's `linkopts`).

To use config_brpc:

```bash
sh config_brpc.sh --with-rdma --with-gdr --headers="/usr/include" --libs="/usr/lib64 /usr/bin"
make

cd example/rdma_performance   # Example program
make
```

To use Bazel:

```bash
# Server
bazel build --define=BRPC_WITH_RDMA=true --define=BRPC_WITH_GDR=true example:rdma_performance_server
# Client
bazel build --define=BRPC_WITH_RDMA=true --define=BRPC_WITH_GDR=true example:rdma_performance_client
```

# Enabling GDR

GDR is a PER-END feature: it only decides whether data received by THIS end is placed directly into this end's
GPU memory. It neither requires the peer to enable it nor affects the peer's behavior. The server and the client
can therefore be enabled independently, or together:

| This end | Peer | Effect |
| --- | --- | --- |
| on | off | This end receives into GPU memory with zero copy; the peer works as usual |
| off | on | This end receives into ordinary host memory; the peer receives into its GPU memory with zero copy |
| on | on | Zero copy in both directions, GPU-to-GPU (recommended) |

A server enables it through `ServerOptions.socket_mode`:

```cpp
brpc::rdma::GlobalRdmaInitializeOrDie();  // RDMA must be initialized first
brpc::rdma::GlobalGdrInitializeOrDie();   // then GDR

brpc::ServerOptions options;
options.socket_mode = brpc::SOCKET_MODE_GDR;
server.Start(port, &options);
```

A client enables it through `ChannelOptions.socket_mode`; once enabled, responses received by this end also land
directly in GPU memory:

```cpp
brpc::rdma::GlobalRdmaInitializeOrDie();
brpc::rdma::GlobalGdrInitializeOrDie();

brpc::ChannelOptions chopt;
chopt.socket_mode = brpc::SOCKET_MODE_GDR;
brpc::Channel channel;
channel.Init(server_addr.c_str(), &chopt);
```

The initialization order matters: `GlobalGdrInitializeOrDie()` assumes RDMA is already initialized (GDR is a
special mode of RDMA). If `--gdr_block_size_kb` is too small (below the 1024-byte minimum block size required
by the handshake once the 32-byte iobuf block header is subtracted), GDR initialization fails immediately with a
suggested value instead of silently falling back to TCP at runtime.

Note that whether this end enables GDR is a different question from whether it can SEND a device attachment:
sending one only requires that this end's connection is a GDR connection (`SOCKET_MODE_GDR`) and is unrelated to
the peer's setting. When the peer has GDR off, the peer receives the data into host memory over plain RDMA,
and the data remains correct.

# Basic Implementation

GDR is a special form of RDMA. Before using GDR, both RDMA and GDR must be globally initialized.

GDR introduces a GPU memory pool, similar to the RDMA memory pool. Data in the GPU memory pool is also organized in blocks.

When GDR is enabled, the framework initiates WQEs on GPU memory through DoPostRecvGDR.

On top of brpc's header, meta, body and attachment, GDR adds a device_attachment, which is dedicated to sending and receiving data on the GPU. GPU data never flows into IOBuf (IOBuf always carries host memory only). It is carried by the standalone GpuBuf (`src/butil/gpu/gpu_buf.h`): just as IOBuf aggregates non-contiguous host-memory blocks, GpuBuf aggregates non-contiguous GPU-memory blocks (GPU pool blocks or caller-registered device ranges). Each block records {owning allocation (held by shared_ptr), address, length, MR lkey}.

Receive side: on a GDR connection received data lands directly in GPU pool blocks (zero copy); the header, meta and body (excluding attachments) are parsed from small D2H copies back to host memory. The attachment section (host attachment first, then device attachment) is kept ENTIRELY on the receiver's device attachment (`cntl->request_device_attachment()` / `cntl->response_device_attachment()`, a GpuBuf) with no D2H separation. A receiver that needs the host part copies the prefix back itself via `GpuBuf::copy_from_gpu(host_buf, n, 0, /*to_gpu=*/false)`.

Send side: it is RECOMMENDED that the caller pre-registers a device range with ibv_reg_mr and hands it to brpc via `cntl->request_device_attachment().append_user_gpu_data_with_meta(data, size, mr->lkey, deleter)` (a null deleter means the caller keeps ownership; brpc invokes the deleter after the NIC finishes reading the range). brpc builds the sge entries directly from the GpuBuf blocks (using the lkey carried on each block); the host part is still DMA'd from host memory. Within a frame the host part comes first, followed by the device part, so frame boundaries stay intact.

On the wire, RpcMeta's `device_attachment_size` (field 14) describes the device-attachment byte count (counted in body_size, after the host attachment). The device attachment bypasses parsing and compression. Whether it is covered by CRC32C depends on whether this end enables `checksum_with_attachment`; see item 5 below.

# Notes

1. When using GDR, the environment variable MLX5_SCATTER_TO_CQE must be set to 0. This is because GPUDirect RDMA requires that all received data be written to the GPU memory buffer specified in the post‑receive operation. However, when MLX5_SCATTER_TO_CQE is enabled, small messages are directly inlined into host memory, which violates this requirement and consequently causes operation failures. Note that `GlobalGdrInitializeOrDie()` **forcibly overrides the variable to 0** before `ibv_open_device` (libmlx5 reads it when the device context is created, so setting it later has no effect). Since it is a process-wide environment variable, ordinary RDMA connections in the same process are affected too: if your application depends on MLX5_SCATTER_TO_CQE=1, do not enable GDR in that process.
2. Using baidu master service (the proxy-forwarding mode) on a server with GDR enabled is not supported. The master service forwards each request verbatim to a backend, which is usually not GDR-capable, so the GPU-resident payload cannot be written out over a plain TCP link. Requests arriving on GDR connections are therefore rejected directly (failing with "baidu_master_service is not supported with GDR"). GDR targets clients directly connecting to GPU services (e.g. training/inference servers) so that data goes GPU-to-GPU; for scenarios that require proxy forwarding, use a plain TCP/RDMA link instead.
3. GDR does not support rpc dump yet. rpc dump samples requests to disk, but the underlying writev cannot read GPU memory addresses; GPU-resident requests on GDR connections are skipped from sampling (a WARNING is logged) and are not recorded.
4. GDR is a per-end feature that only affects what this end receives: with GDR on, a server places the data received on that port directly into the server's GPU pool blocks, and a client places the responses it receives directly into the client's GPU pool blocks. Either end can be enabled independently or both together; the end without GDR receives into ordinary host memory and the data is still correct (the receiver gets it into host memory over plain RDMA).
5. The device attachment IS covered by CRC32C (checksum_with_attachment covers both the host attachment and the device attachment, host part first). Computing/verifying the CRC D2H-copies the device bytes into host memory (for the checksum only; the frame itself is still sent zero-copy), so enabling the checksum reduces the GDR performance gain — this is expected. **Compatibility**: this checksum semantic is NOT compatible with older (pre-upgrade) peers — an old peer only checksums the host attachment, so a request carrying a device attachment with the checksum enabled always fails verification there. A GDR request with `checksum_with_attachment` may therefore only be sent to a peer that has been upgraded to this version; when the peer's version is unknown, disable the checksum (the RDMA transport already provides link-level reliability; the checksum only guards against memory bit flips).
6. Sending a device attachment requires that THIS end's connection is a GDR connection (this end uses `SOCKET_MODE_GDR`); it is unrelated to whether the peer enabled GDR. Calling `Socket::Write` with device bytes on a non-GDR connection fails the request with ENOSYS. Note also that the first request carrying a device attachment on a freshly established connection (RDMA handshake not yet finished) also fails with ENOSYS: during the handshake the data must go over TCP, which cannot read device addresses. The handshake typically completes within milliseconds; enable retries (`ChannelOptions.max_retry`, default 3) so the request is automatically resent once the handshake is done.
7. The whole body (attachments included) is still bounded by `--max_body_size`; a larger message makes the peer fail with `PARSE_ERROR_TOO_BIG_DATA` and disconnect. The GPU pool is bounded by `--max_gdr_regions`; once the regions are exhausted no new device blocks can be allocated.

# Usage Example

Send side (client, with GPU data):

```cpp
// 0. Enable GDR on the client: responses received by this end land directly
//    in this end's GPU memory. Sending a device attachment also requires
//    this end's connection to be a GDR connection.
brpc::rdma::GlobalRdmaInitializeOrDie();
brpc::rdma::GlobalGdrInitializeOrDie();
brpc::ChannelOptions chopt;
chopt.socket_mode = brpc::SOCKET_MODE_GDR;
brpc::Channel channel;
channel.Init(server_addr.c_str(), &chopt);

// 1. Register the device range (once)
void* d_data;
cudaMalloc(&d_data, size);
ibv_mr* mr = ibv_reg_mr(brpc::rdma::GetRdmaPd(), d_data, size,
                        IBV_ACCESS_LOCAL_WRITE);
// 2. Attach it to the request's device attachment (per request)
cntl->request_device_attachment().append_user_gpu_data_with_meta(
        d_data, size, mr->lkey, /*deleter=*/nullptr);
stub.Test(&cntl, &req, &resp, done);
```

The range attached by `append_user_gpu_data_with_meta` must stay valid and unmodified while the request is in
flight: brpc does not copy it, the NIC reads it directly. The deleter is invoked by brpc once the NIC is done
reading the range; passing `nullptr` means the caller keeps ownership.
The matching flags of `example/rdma_performance` are `--use_rdma --use_gdr --attachment_size`
(and `--use_gdr` on the server).

Receive side (server):

```cpp
// request_device_attachment() holds ALL attachment bytes (host part
// first) as a borrowed view over brpc's GPU pool blocks, valid until
// Done() is called.
const butil::GpuBuf& att = cntl->request_device_attachment();
// Consume directly on the GPU (D2D gather into one contiguous buffer):
cudaMalloc(&dst, att.size());
att.copy_from_gpu(dst, att.size(), 0, /*to_gpu=*/true);
// Or D2H the prefix back when CPU memory is needed (the host part):
att.copy_from_gpu(host_buf, host_attachment_size, 0, /*to_gpu=*/false);
// Echo back: hand the GpuBuf to the response's device attachment
cntl->response_device_attachment() = cntl->request_device_attachment();
```

**Lifetime of the borrowed view (same contract as the IOBuf attachments)**: the
**reference** returned by the accessor is valid only until Done() (it dies with
the Controller's Reset/destruction); do not store the reference beyond Done().
To use the data later, **copy** the GpuBuf (as safe as copying an IOBuf): the
copy shares the underlying blocks via shared_ptr and keeps them allocated, so
the blocks are never returned to the GPU pool for reuse and their bytes stay
unchanged until the copy goes away.

# Main GpuBuf APIs

* `append_user_gpu_data_with_meta(data, size, lkey, deleter)`: attach a caller-registered device range (send side); `lkey` is the local key of that MR (queried by the caller at registration). Returns 0 on success;
* `append(data, n)`: D2D copy from a contiguous device buffer into GPU pool blocks (the counterpart of IOBuf::append). Returns 0 on success, -1 on failure;
* `copy_from_gpu(d, n, pos, to_gpu)`: copy the `[pos, pos + n)` bytes into the contiguous buffer `d` (to_gpu=false for D2H to host memory, true for D2D to device memory). Returns bytes actually copied;
* `cutn(out, n)`: zero-copy move of the first n bytes to `out`. Returns bytes actually moved;
* `pop_front(n)` / `size()` / `empty()` / `clear()` / `blocks()`: common buffer operations and block view.

`GpuBuf` supports copy construction/assignment (shallow: the underlying blocks are shared and kept alive by
`shared_ptr`), so a request attachment can be assigned to a response directly, as in the echo example above.

# Parameters

Configurable parameters:

* gdr_block_size_kb: The block size (in KB) used when transferring data via GDR. Default is 512. After subtracting the 32-byte iobuf block header it must be no smaller than the 1024-byte minimum block size required by the handshake (i.e. at least 2 KB), otherwise initialization fails.
* max_gdr_regions: The maximum number of regions used by the GDR GPU memory pool. Default is 32, and each region is 1 GB (so the pool is capped at 32 GB). A separate fixed 32 MB pinned host pool (with 512-byte blocks) is used for the small D2H copies of header/meta during parsing and is not affected by either parameter.

# Four combinations of client and server

The client and the server may enable GDR independently (both require RDMA). All four combinations work, with the following semantics:

| Mode | Client | Server | Sending capability | Receiving behavior |
|---|---|---|---|---|
| 1 | RDMA | RDMA | host attachment only on both ends | host attachment (same as with GDR disabled) |
| 2 | RDMA+GDR | RDMA | client may send host+device attachment; server host only | server receives host+device bytes merged into its host attachment; client receives everything into its device attachment |
| 3 | RDMA | RDMA+GDR | client host only; server may send host+device attachment | client receives host+device bytes merged into its host attachment; server receives everything into its device attachment |
| 4 | RDMA+GDR | RDMA+GDR | host+device attachment on both ends | both ends receive host+device bytes into their device attachment |

In short: **whether an end may send device attachment is decided by that end's own GDR setting; where received bytes land is decided by the receiving end's own GDR setting.** No negotiation with the peer is needed. `example/rdma_performance/run_server.sh` and `run_client.sh` are complete benchmark scripts covering all four modes (including echo, checksum, and consume-on-GPU scenarios) and can be used as a reference:

```bash
cd example/rdma_performance
sh run_server.sh  # start one server (the script holds both GDR on/off configs, switch via comments)
sh run_client.sh  # run the TCP/RDMA/GDR, 1/8-thread, echo, checksum, consume-on-GPU rounds
```

Note that machine-specific parameters in the scripts (`--rdma_device`, `--gpu_index`, the port, LD_LIBRARY_PATH) must be adapted to your environment. On non-GDR ends consider `--rdma_recv_block_type=huge` and enlarging `--rdma_memory_pool_max_regions` as needed (with large attachments the default 3 GB host pool limit may be exhausted, which disconnects the connections).

# Upgrade ordering and SRQ compatibility

A GDR-enabled server refuses SRQ (`--rdma_use_srq`) connections because it has no GDR receive path over a shared receive queue: during the handshake it answers `srq_protocol = 0` even when the client asked for SRQ. New (this version and later) clients treat that answer as "server wants private RQ" and transparently retry the handshake with a private RQ, so they keep using RDMA.

Old (pre-upgrade) clients do not have that retry: they read the SRQ mismatch as "RDMA not available" and fall back to TCP for the whole connection. The connection still works, but RDMA is silently lost (an error-level `Fail to negotiate with server, fallback to tcp` log with `local_queue_mode` / `remote_srq_protocol` context is printed on the client).

Therefore, when upgrading a deployment to a GDR-enabled server:

- Upgrade the clients to this version **before** (or together with) the server; or
- Turn off `--rdma_use_srq` on the old clients before upgrading the server.
