Compile GDR:

GPU Direct RDMA. GDR is a special mode of RDMA that allows data to be received directly into the GPU’s memory through RDMA.
Because GDR requires specific drivers and hardware support, it is currently only available for compilation and execution on Linux systems.
At present, GDR only supports the Baidu STD protocol.

To use config_brpc:

sh config_brpc.sh --with-rdma --with-gdr --headers="/usr/include" --libs="/usr/lib64 /usr/bin"
make
cd example/rdma_performance   # Example program
make

To use Bazel:

# Server
bazel build --define=BRPC_WITH_RDMA=true --define=BRPC_WITH_GDR=true example:rdma_performance_server

# Client
bazel build --define=BRPC_WITH_RDMA=true --define=BRPC_WITH_GDR=true example:rdma_performance_client


Basic Implementation:

GDR is a special form of RDMA. Before using GDR, both RDMA and GDR must be globally initialized.

GDR introduces a GPU memory pool, similar to the RDMA memory pool. Data in the GPU memory pool is also organized in blocks.

When GDR is enabled, the framework initiates WQEs on GPU memory through DoPostRecvGDR.

GPU data never flows into IOBuf (IOBuf always carries host memory only). It is carried by the standalone GpuBuf (`src/butil/gpu/gpu_buf.h`): just as IOBuf aggregates non-contiguous host-memory blocks, GpuBuf aggregates non-contiguous GPU-memory blocks (GPU pool blocks or caller-registered device ranges). Each block records {owning allocation (held by shared_ptr), address, length, MR lkey}.

Receive side: on a GDR connection received data lands directly in GPU pool blocks (zero copy); the header, meta and body (excluding attachments) are parsed from small D2H copies back to host memory. The attachment section (host attachment first, then device attachment) is kept ENTIRELY on the receiver's device attachment (`cntl->request_device_attachment()` / `cntl->response_device_attachment()`, a GpuBuf) with no D2H separation. A receiver that needs the host part copies the prefix back itself via `GpuBuf::copy_from_gpu(host_buf, n, 0, /*to_gpu=*/false)`.

Send side: the caller pre-registers a device range with ibv_reg_mr and hands it to brpc via `cntl->request_device_attachment().append_user_gpu_data_with_meta(data, size, mr->lkey, deleter)` (a null deleter means the caller keeps ownership; brpc invokes the deleter after the NIC finishes reading the range). brpc builds the sge entries directly from the GpuBuf blocks (using the lkey carried on each block); the host part is still DMA'd from host memory. Within a frame the host part comes first, followed by the device part, so frame boundaries stay intact.

On the wire, RpcMeta's `device_attachment_size` (field 14) describes the device-attachment byte count (counted in body_size, after the host attachment). The device attachment bypasses parsing, compression and CRC32C.

Note:

When using GDR, the environment variable MLX5_SCATTER_TO_CQE must be set to 0. This is because GPUDirect RDMA requires that all received data be written to the GPU memory buffer specified in the post‑receive operation. However, when MLX5_SCATTER_TO_CQE is enabled, small messages are directly inlined into host memory, which violates this requirement and consequently causes operation failures.

Using baidu master service (the proxy-forwarding mode) on a server with GDR enabled is not supported. The master service forwards each request verbatim to a backend, which is usually not GDR-capable, so the GPU-resident payload cannot be written out over a plain TCP link. Requests arriving on GDR connections are therefore rejected directly (failing with "baidu_master_service is not supported with GDR"). GDR targets clients directly connecting to GPU services (e.g. training/inference servers) so that data goes GPU-to-GPU; for scenarios that require proxy forwarding, use a plain TCP/RDMA link instead.

GDR does not support rpc dump yet. rpc dump samples requests to disk, but the underlying writev cannot read GPU memory addresses; GPU-resident requests on GDR connections are skipped from sampling (a WARNING is logged) and are not recorded.

GDR only needs to be enabled on the server (it is a receive-side behavior: all connections of that port receive into GPU pool blocks). A peer client works fine even without GDR (received data is D2H'd back for parsing). A client sending a device attachment requires the connection to be a GDR connection; otherwise the request fails with ENOSYS.

The device attachment is not covered by CRC32C (checksum_with_attachment only covers the host attachment).

Usage Example:

Send side (client, with GPU data):

```cpp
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

Main GpuBuf APIs:

* `append_user_gpu_data_with_meta(data, size, lkey, deleter)`: attach a caller-registered device range (send side);
* `append(data, n)`: D2D copy from a contiguous device buffer into GPU pool blocks (the counterpart of IOBuf::append);
* `copy_from_gpu(d, n, pos, to_gpu)`: copy GpuBuf bytes into a contiguous buffer (to_gpu=false for D2H, true for D2D);
* `cutn(out, n)` / `pop_front(n)` / `size()` / `empty()` / `clear()`: common buffer operations.

Parameters

Configurable parameters:

gdr_block_size_kb: The block size (in KB) used when transferring data via GDR. Default is 512.

max_gdr_regions: The maximum number of regions used by the GDR GPU memory pool. Each region is 1 GB.
