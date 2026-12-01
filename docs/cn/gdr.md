# 编译

GDR: GPU Direct Rdma, gdr 是rdma的一种特殊模式，其通过rdma将数据直接收到了gpu的显存上。

由于GDR对驱动与硬件有要求，目前仅支持在Linux系统编译并运行GDR功能。

目前GDR只支持baidu std protocol。

编译GDR需要CUDA开发环境（头文件`cuda_runtime.h`，库`libcuda`、`libcudart`）。
CMake会优先使用环境变量`CUDA_HOME`指定的路径，未设置时回退到`/usr/local/cuda`、`/usr/include`与
`/usr/lib64`等常见位置；找不到时直接报错并提示设置`CUDA_HOME`。

使用CMake：
```bash
cmake -B build -DWITH_GDR=ON   # WITH_GDR 会自动打开 WITH_RDMA
cmake --build build -j6
```
注意`libbrpc.a`中包含butil的GDR/CUDA代码，因此使用静态库时下游链接需要额外带上`-lcuda -lcudart`
（CMake的`BRPC_PRIVATE_LIBS`与Bazel的`linkopts`已自动处理）。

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

# 开启方式

GDR是一个**单端（per-end）**的功能：它只决定本端收到的数据是否直接落到本端GPU显存上，
不要求对端也开启，也不影响对端的行为。因此服务端与客户端可以各自独立开启，也可以同时开启：

| 本端 | 对端 | 效果 |
| --- | --- | --- |
| 开启 | 未开启 | 本端收包零拷贝进显存；对端照常收发 |
| 未开启 | 开启 | 本端收包走普通内存；对端收包零拷贝进显存 |
| 开启 | 开启 | 双向零拷贝，数据GPU到GPU直达（推荐） |

服务端通过`ServerOptions.socket_mode`开启：

```cpp
brpc::rdma::GlobalRdmaInitializeOrDie();  // 必须先初始化RDMA
brpc::rdma::GlobalGdrInitializeOrDie();   // 再初始化GDR

brpc::ServerOptions options;
options.socket_mode = brpc::SOCKET_MODE_GDR;
server.Start(port, &options);
```

客户端通过`ChannelOptions.socket_mode`开启，开启后本端收到的响应数据同样直接落入显存：

```cpp
brpc::rdma::GlobalRdmaInitializeOrDie();
brpc::rdma::GlobalGdrInitializeOrDie();

brpc::ChannelOptions chopt;
chopt.socket_mode = brpc::SOCKET_MODE_GDR;
brpc::Channel channel;
channel.Init(server_addr.c_str(), &chopt);
```

初始化顺序不能颠倒：`GlobalGdrInitializeOrDie()`依赖RDMA已经初始化完成（GDR是RDMA的特殊模式）。
`--gdr_block_size_kb`设置过小（减去32字节的iobuf block header后小于握手要求的最小block size 1024）时，
GDR初始化会直接失败并给出建议值，避免运行期握手失败后静默回退到TCP。

需要说明的是，本端是否开启GDR与能否**发送**device attachment是两件事：发送device attachment只要求
本端连接是GDR连接（`SOCKET_MODE_GDR`），与对端是否开启GDR无关；对端未开启时，收到的数据会在对端
走普通RDMA收到内存，数据仍然正确。

# 基本实现

GDR是RDMA的一种特殊形式，在使用GDR之前，必须对RDMA和GDR都进行Global Init。
GDR新增了一个显存池，类似于RDMA内存池，显存池的数据也是按照block进行组织的。
当打开GDR功能后，框架通过DoPostRecvGDR来发起显存上的WQE。

GDR在brpc的header、meta、body、attachment的基础上，新增了一个device_attachment，device_attachment专门
用来发送和接收gpu上的数据。
device_attachment上的GPU数据不进入IOBuf（IOBuf始终只承载host内存），而是由独立的GpuBuf（`src/butil/gpu/gpu_buf.h`）承载：
像IOBuf聚合不连续的host内存块一样，GpuBuf聚合不连续的GPU显存块（显存池的block或用户注册的显存区间），
每个block记录{所属分配（shared_ptr持有）、地址、长度、MR lkey}。

接收侧：GDR连接上收到的数据直接落入显存池块（零拷贝），header、meta、body（不含attachment）
通过D2H小拷贝回内存进行解析；**attachment部分（host attachment在前、device attachment在后）
全部保留在接收端的device attachment（`cntl->request_device_attachment()` /
`cntl->response_device_attachment()`，即GpuBuf）上，不做任何D2H剥离**。
用户如果需要host部分，自行调用 `GpuBuf::copy_from_gpu(host_buf, n, 0, /*to_gpu=*/false)`
把前缀拷回内存即可。

发送侧：建议caller预先用ibv_reg_mr注册显存区间，然后通过
`cntl->request_device_attachment().append_user_gpu_data_with_meta(data, size, mr->lkey, deleter)`
传给brpc（deleter为空表示caller自持所有权；brpc在NIC读完该区间后调用deleter）。
brpc直接从GpuBuf的block构建sge发送（使用block上的lkey），host部分照常从内存DMA发送，
同一帧内host部分在前、device部分在后，帧边界保持不变。

协议上通过RpcMeta的`device_attachment_size`（field 14）描述device attachment字节数
（计入body_size，位于host attachment之后）；device attachment不参与解析与压缩。
是否参与CRC32C取决于本端是否开启`checksum_with_attachment`，详见下方"注意"第5条。


# 注意

1. 在使用gdr功能时，需要将环境变量MLX5_SCATTER_TO_CQE设置为0. 这是因为gdr要求所有接收到的数据都写入post recv 时指定的 GPU 显存 buffer 中，
而MLX5_SCATTER_TO_CQE打开时，小消息直接内联写入了内存，破坏了这个要求，从而会引发操作失败。
   注意：brpc在`GlobalGdrInitializeOrDie()`中会在`ibv_open_device`之前**强制将该变量覆盖为0**
   （libmlx5在创建设备context时读取该变量，晚了就不生效）。由于它是进程级环境变量，同进程内的
   普通RDMA连接同样会受影响。若业务依赖MLX5_SCATTER_TO_CQE=1，请不要在同一进程内开启GDR。
2. 不支持在打开GDR的服务上使用baidu master service（代理转发模式）。master service会把请求原样转发给后端，
而后端通常不支持GDR，转发的GPU显存数据无法通过普通TCP链路写出；因此GDR连接上的请求会被直接拒绝
（报错"baidu_master_service is not supported with GDR"）。GDR的目标场景是客户端直连GPU服务（如训练/推理服务），
让数据GPU到GPU直达；需要代理转发的场景请直接使用普通TCP/RDMA链路。
3. GDR目前不支持rpc dump功能。rpc dump会把请求采样落盘，但落盘的writev无法读取GPU显存地址；
GDR连接上的GPU请求会被直接跳过采样（打印WARNING日志），不会被录制。
4. GDR是单端功能，只影响本端接收：服务端打开后，该端口上收到的数据直接落入服务端显存池块；
客户端打开后，收到的响应数据同样直接落入客户端显存池块。两端可以各自独立打开，也可以同时打开，
未打开的一端收包走普通内存，数据仍然正确（由接收方走普通RDMA收到内存）。
5. device attachment参与CRC32C校验（checksum_with_attachment覆盖host attachment和device attachment，
   顺序为先host后device）。计算/校验CRC时device字节会被D2H拷贝到host内存（仅为校验，帧本身仍零拷贝发送），
   因此开启checksum后GDR的性能收益会下降，这是预期行为。
   **兼容性**：该校验语义与未升级的老版本（master）不兼容——老版本只校验host attachment部分，
   收到带device attachment且开启checksum的请求时必然校验失败。因此**开启`checksum_with_attachment`的
   GDR请求只能发给同样升级到本版本的peer**；对端版本不确定时请关闭checksum（GDR链路本身已有RDMA的
   transport级可靠性，checksum主要防内存位翻转）。
6. 发送device attachment要求**本端连接**是GDR连接（本端`SOCKET_MODE_GDR`），与对端是否打开GDR无关；
   在非GDR连接上调用`Socket::Write`携带device字节时，该请求以ENOSYS失败。
   另外注意：连接刚建立、RDMA握手尚未完成时，带device attachment的首个请求也会以ENOSYS失败
   （握手期间数据只能走TCP，而TCP路径无法读取显存地址）。握手通常在毫秒级完成，建议开启重试
   （`ChannelOptions.max_retry`，默认3次）让请求跨过握手窗口后自动重发成功。
7. 整个body（含attachment）仍受`--max_body_size`限制，超过时对端以`PARSE_ERROR_TOO_BIG_DATA`断开；
   显存池总量受`--max_gdr_regions`限制，区域用尽时新连接/新请求无法再分配显存块。

# 使用示例

发送端（client，带GPU数据）：
```cpp
// 0. 客户端开启GDR：本端收到的响应数据直接落入本端显存；
//    发送device attachment同样要求本端连接是GDR连接
brpc::rdma::GlobalRdmaInitializeOrDie();
brpc::rdma::GlobalGdrInitializeOrDie();
brpc::ChannelOptions chopt;
chopt.socket_mode = brpc::SOCKET_MODE_GDR;
brpc::Channel channel;
channel.Init(server_addr.c_str(), &chopt);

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

`append_user_gpu_data_with_meta`挂上的区间在请求发送期间必须保持有效且不被改写（brpc不会拷贝，
而是让NIC直接读取该显存）；deleter在NIC读完该区间后由brpc调用，传`nullptr`表示由caller自行管理生命周期。
示例程序`example/rdma_performance`的对应参数为`--use_rdma --use_gdr --attachment_size`（服务端`--use_gdr`）。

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

**借用视图的生命周期（与IOBuf attachment的契约一致）**：访问器返回的**引用**
仅在Done()之前有效（Controller被Reset或析构即失效），不要把引用存到Done()之外。
需要延后使用时请**拷贝**GpuBuf（与拷贝IOBuf同样安全）：拷贝通过shared_ptr共享底层
block并保持其处于已分配状态，因此block不会被显存池复用、字节不会被改写，直到
该拷贝析构为止。

# GpuBuf主要接口

* `append_user_gpu_data_with_meta(data, size, lkey, deleter)`：挂caller注册的显存区间（发送侧），
  `lkey`即该MR的local key（caller注册MR时查得），成功返回0；
* `append(data, n)`：从连续显存D2D拷入显存池块（对标IOBuf::append），成功返回0，失败返回-1；
* `copy_from_gpu(d, n, pos, to_gpu)`：把`[pos, pos+n)`这段字节拷到连续缓冲`d`
  （to_gpu=false为D2H到内存，true为D2D到显存），返回实际拷贝字节数；
* `cutn(out, n)`：把头部n字节零拷贝移到`out`，返回实际移动字节数；
* `pop_front(n)` / `size()` / `empty()` / `clear()` / `blocks()`：常规缓冲操作与block视图。

`GpuBuf`支持拷贝构造/拷贝赋值（浅拷贝：共享底层block，由`shared_ptr`保证block存活），
因此可以直接把request的attachment赋给response，如上面的回显示例。

# 参数

可配置参数说明：
* gdr_block_size_kb: 使用gdr传送数据时，block的大小（单位为KB），默认为512；
  该值减去32字节的iobuf block header后必须不小于握手要求的最小block size 1024（即至少2KB），否则初始化失败；
* max_gdr_regions: gdr显存池所使用Region的最大个数，默认为32，每个Region大小为1GB（即显存池上限32GB）。
  另有一个固定32MB的pinned host内存池（block固定为512B），用于接收侧解析header/meta的小块D2H回拷，
  不受上面两个参数影响。

# 四种组合模式

client端与server端可独立选择是否开启GDR（都要求开启RDMA），四种组合全部可用，收发语义如下：

| 模式 | client | server | 发送能力 | 接收行为 |
|---|---|---|---|---|
| 1 | RDMA | RDMA | 双方仅host attachment | host attachment（与不开启GDR时一致） |
| 2 | RDMA+GDR | RDMA | client可发host+device attachment；server仅host attachment | server收到的host+device字节合并进host attachment；client收到的全部进device attachment |
| 3 | RDMA | RDMA+GDR | client仅host attachment；server可发host+device attachment | client收到的host+device字节合并进host attachment；server收到的全部进device attachment |
| 4 | RDMA+GDR | RDMA+GDR | 双方均可发host+device attachment | 双方收到的host+device字节全部进本端device attachment |

即：**发送能力由发送端自身是否开启GDR决定；接收行为由接收端自身是否开启GDR决定**，与对端配置无关，
无需任何协商。`example/rdma_performance/run_server.sh`与`run_client.sh`是覆盖以上四种模式
（含回显、checksum、GPU上消费等场景）的完整压测脚本，可直接参考使用：

```bash
cd example/rdma_performance
sh run_server.sh  # 二选一启动server（脚本内含开/关GDR两种配置，注释切换）
sh run_client.sh  # 依次跑TCP/RDMA/GDR、1/8线程、回显、checksum、GPU消费各轮压测
```

注意脚本中的机器相关参数（`--rdma_device`、`--gpu_index`、端口、LD_LIBRARY_PATH）需按实际环境修改；
非GDR端建议配置`--rdma_recv_block_type=huge`并按需调大`--rdma_memory_pool_max_regions`（大attachment压测时
host内存池默认上限3GB可能不足，耗尽会导致连接断开）。

# 升级顺序与SRQ兼容性

开启GDR的server会拒绝SRQ（`--rdma_use_srq`）连接，因为SRQ上没有GDR接收路径：握手时即使client请求SRQ，
server也会回答`srq_protocol = 0`。新版本（本版本及之后）的client会把这个回答理解为"server想要私有RQ"，
并以私有RQ透明重试握手，因此仍能继续使用RDMA。

旧版本（升级前）的client没有这个重试逻辑：它把SRQ不匹配当作"RDMA不可用"，整条连接回退到TCP。
连接仍可用，但静默失去了RDMA（client端会打印error级别的
`Fail to negotiate with server, fallback to tcp`日志，带`local_queue_mode`/`remote_srq_protocol`上下文）。

因此，将部署升级到开启GDR的server时：

- 先（或同时）把client升级到本版本；或
- 升级server前，先在旧client上关闭`--rdma_use_srq`。
