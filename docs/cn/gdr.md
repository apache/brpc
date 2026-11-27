# 编译

GDR: GPU Direct Rdma, gdr 是rdma的一种特殊模式，其通过rdma将数据直接收到了gpu的显存上。

由于GDR对驱动与硬件有要求，目前仅支持在Linux系统编译并运行GDR功能。

目前GDR只支持baidu std protocol。

使用config_brpc：
```bash
sh config_brpc.sh --with-rdma --with-gdr --headers="/usr/include" --libs="/usr/lib64 /usr/bin"
make

cd example/rdma_performance  # 示例程序
make
```

使用bazel:
```bash
# Server
bazel build --define=BRPC_WITH_RDMA=true --define=BRPC_WITH_GDR=true example:rdma_performance_server
# Client
bazel build --define=BRPC_WITH_RDMA=true --define=BRPC_WITH_GDR=true example:rdma_performance_client
```

# 基本实现

GDR是RDMA的一种特殊形式，在使用GDR之前，必须对RDMA和GDR都进行Global Init。
GDR新增了一个显存池，类似于RDMA内存池，显存池的数据也是按照block进行组织的。
当打开GDR功能后，框架通过DoPostRecvGDR来发起显存上的WQE。

GPU数据不进入IOBuf（IOBuf始终只承载host内存），而是由独立的GpuBuf（`src/butil/gpu/gpu_buf.h`）承载：
像IOBuf聚合不连续的host内存块一样，GpuBuf聚合不连续的GPU显存块（显存池的block或用户注册的显存区间），
每个block记录{所属分配（shared_ptr持有）、地址、长度、MR lkey}。

接收侧：GDR连接上收到的数据直接落入显存池块（零拷贝），header、meta、body（不含attachment）
通过D2H小拷贝回内存进行解析；**attachment部分（host attachment在前、device attachment在后）
全部保留在接收端的device attachment（`cntl->request_device_attachment()` /
`cntl->response_device_attachment()`，即GpuBuf）上，不做任何D2H剥离**。
用户如果需要host部分，自行调用 `GpuBuf::copy_from_gpu(host_buf, n, 0, /*to_gpu=*/false)`
把前缀拷回内存即可。

发送侧：caller预先用ibv_reg_mr注册显存区间，然后通过
`cntl->request_device_attachment().append_user_gpu_data_with_meta(data, size, mr->lkey, deleter)`
传给brpc（deleter为空表示caller自持所有权；brpc在NIC读完该区间后调用deleter）。
brpc直接从GpuBuf的block构建sge发送（使用block上的lkey），host部分照常从内存DMA发送，
同一帧内host部分在前、device部分在后，帧边界保持不变。

协议上通过RpcMeta的`device_attachment_size`（field 14）描述device attachment字节数
（计入body_size，位于host attachment之后）；device attachment不参与解析、压缩与CRC32C。


注意：
1. 在使用gdr功能时，需要将环境变量MLX5_SCATTER_TO_CQE设置为0. 这是因为gdr要求所有接收到的数据都写入post recv 时指定的 GPU 显存 buffer 中，
而MLX5_SCATTER_TO_CQE打开时，小消息直接内联写入了内存，破坏了这个要求，从而会引发操作失败。
2. 不支持在打开GDR的服务上使用baidu master service（代理转发模式）。master service会把请求原样转发给后端，
而后端通常不支持GDR，转发的GPU显存数据无法通过普通TCP链路写出；因此GDR连接上的请求会被直接拒绝
（报错"baidu_master_service is not supported with GDR"）。GDR的目标场景是客户端直连GPU服务（如训练/推理服务），
让数据GPU到GPU直达；需要代理转发的场景请直接使用普通TCP/RDMA链路。
3. GDR目前不支持rpc dump功能。rpc dump会把请求采样落盘，但落盘的writev无法读取GPU显存地址；
GDR连接上的GPU请求会被直接跳过采样（打印WARNING日志），不会被录制。
4. GDR仅要求服务端打开（接收侧行为：该端口的连接收包全走显存池块）。对端client即使未打开GDR也能正常通信
（收到的数据会被D2H回内存解析）；client带device attachment发送时要求连接为GDR连接，否则该请求以ENOSYS失败。
5. device attachment不参与CRC32C校验（checksum_with_attachment只覆盖host attachment）。

# 使用示例

发送端（client，带GPU数据）：
```cpp
// 1. 注册显存区间（一次）
void* d_data;
cudaMalloc(&d_data, size);
ibv_mr* mr = ibv_reg_mr(brpc::rdma::GetRdmaPd(), d_data, size,
                        IBV_ACCESS_LOCAL_WRITE);
// 2. 挂到request的device attachment上（每次请求）
cntl->request_device_attachment().append_user_gpu_data_with_meta(
        d_data, size, mr->lkey, /*deleter=*/nullptr);
stub.Test(&cntl, &req, &resp, done);
```

接收端（server）：
```cpp
// request_device_attachment() 含全部attachment字节（host部分在前），为
// brpc显存池块的借用视图，Done()之前有效。
const butil::GpuBuf& att = cntl->request_device_attachment();
// 在GPU上直接消费（D2D gather到一段连续显存）：
cudaMalloc(&dst, att.size());
att.copy_from_gpu(dst, att.size(), 0, /*to_gpu=*/true);
// 或者需要CPU内存时D2H取回前缀（host attachment部分）：
att.copy_from_gpu(host_buf, host_attachment_size, 0, /*to_gpu=*/false);
// 回显：直接把GpuBuf作为response的device attachment发回
cntl->response_device_attachment() = cntl->request_device_attachment();
```

# GpuBuf主要接口

* `append_user_gpu_data_with_meta(data, size, lkey, deleter)`：挂caller注册的显存区间（发送侧）；
* `append(data, n)`：从连续显存D2D拷入显存池块（对标IOBuf::append）；
* `copy_from_gpu(d, n, pos, to_gpu)`：把GpuBuf字节拷到连续缓冲（to_gpu=false为D2H，true为D2D）；
* `cutn(out, n)` / `pop_front(n)` / `size()` / `empty()` / `clear()`：常规缓冲操作。

# 参数

可配置参数说明：
* gdr_block_size_kb: 使用gdr传送数据时，block的大小（单位为KB），默认为512；
* max_gdr_regions: gdr显存池所使用Region的最大个数，每个Region大小为1GB；
