# 编译

RDMA 功能目前仅支持在 Linux 上编译和运行，需要相应的网卡与驱动。

使用 config_brpc：

```bash
sh config_brpc.sh --with-rdma --headers="/usr/include" --libs="/usr/lib64 /usr/bin"
make

cd example/rdma_performance  # 示例程序
make
```

使用 CMake：

```bash
mkdir bld && cd bld && cmake -DWITH_RDMA=ON ..
make

cd example/rdma_performance  # 示例程序
mkdir bld && cd bld && cmake ..
make
```

使用 Bazel：

```bash
# Server
bazel build --define=BRPC_WITH_RDMA=true example:rdma_performance_server
# Client
bazel build --define=BRPC_WITH_RDMA=true example:rdma_performance_client
```

# 基本实现

RDMA 通过 verbs API 传输数据，复用 bRPC 的 Socket 接口。默认每条连接使用独立的接收队列，称为专用 RQ。`RdmaTransport` 负责 Socket 适配和 TCP 回退，`RdmaEndpoint` 负责握手和消息解析，`RqConnection` 管理每条连接的 QP 和专用 RQ/CQ。完成通知由 EventDispatcher 分发，`RqConnection::PollCq` 处理 CQ 中的完成记录，再通过 `RdmaEndpoint::Deliver` 将收到的数据交给 InputMessenger 解析。参见 [专用 RQ 实现](../../src/brpc/rdma/rq_connection.cpp)。

专用 RQ 会预先创建一批 QP/CQ，供新连接使用。连接关闭后直接销毁这些资源，不再重置 QP 后放回池中，避免旧连接的异步事件影响新连接。预先创建的资源用完后，新连接需要重新创建 QP/CQ。


bRPC 使用 RDMA RC 模式，每个 `RdmaEndpoint` 对应一个 QP。建连时先通过 TCP 交换 GID、QPN 等参数，再建立 RDMA 连接，这个握手过程复用了 bRPC 的 AppConnect 逻辑。RDMA 连接建立后，原来的 TCP 连接保持 EST 状态，不再传输业务数据。TCP 连接断开时，对应的 RDMA 连接也会置错。

客户端每次新建逻辑连接都先使用 v3 握手。如果首次尝试在收到 v3 标识前遇到对端断开、重置连接或返回 v2 标识，客户端会新建 TCP 连接并使用 v2 专用 RQ。每次逻辑建连最多发送两轮 hello，共用原始连接截止时间。v3 报文截断、解析错误或握手超时会导致建连失败。

`RqConnection` 使用 IOBuf 支持零拷贝收发。发送时，`_sbuf` 保存数据块的引用，直到确认发送完成后才释放。接收时，预先分配的 IOBuf 块由 `_rbuf` 持有，并通过接收请求提交给网卡。每个接收块的大小固定，默认使用 8 KiB 的块。单个发送工作请求（WR）的数据长度不能超过对端接收块的有效容量，较大的 RPC 按此上限分片。

`RqConnection` 通过滑动窗口限制发送量，避免发送速度超过对端的接收能力。接收端通过 ACK 归还发送额度。ACK 使用立即数传递，可以随反向数据一起发送，减少单独发送控制消息的开销。

为减少事件通知，`RqConnection` 根据数据量、窗口余量和 ACK 数量，选择哪些发送请求设置 solicited 标志，以控制对端的接收完成通知。发送端也采用批量完成通知，减少 CQE 数量。

RDMA 收发缓冲区使用前需要向网卡注册内存。注册开销较大，因此 bRPC 通过注册内存池统一管理普通 IOBuf 块，参见 [内存池实现](../../src/brpc/rdma/block_pool.cpp)。可以根据 IOBuf 的峰值用量设置初始池大小，减少运行时分配和注册内存的开销。

应用也可以自行管理发送内存。先通过 `rdma::RegisterMemoryForRdma` 注册，再调用 `IOBuf::append_user_data_with_meta`，将返回的 lkey 作为 meta 传入。参见 [内存注册接口](../../src/brpc/rdma/rdma_helper.h)。

初始化时，bRPC 会读取网卡能力并选择设备、端口和 GID 等参数。如果默认值不适合当前网络，可以通过下文的配置参数指定。参见 [RDMA 初始化实现](../../src/brpc/rdma/rdma_helper.cpp)。

专用 RQ 默认采用事件驱动，设置 `rdma_use_polling=true` 可开启轮询模式。`rdma_poller_num` 控制轮询器数量，`rdma_poller_yield` 控制轮询器是否主动让出 CPU。轮询模式还支持每轮执行一个回调，可用于配合 io_uring、SPDK 等。

`event_dispatcher_edisp_unsched` 同时影响 TCP 和 RDMA 的 EventDispatcher。默认值为 `false`，EventDispatcher 可被调度，设为 `true` 时不可被调度。

# 共享接收队列（SRQ）

SRQ（Shared Receive Queue）让多个连接共享接收队列和预分配的缓冲区，减少接收资源占用。每个连接仍有独立的 RC QP 和发送队列（SQ），同一个 worker 上的连接共享 SRQ、接收完成队列（RX CQ）、发送完成队列（TX CQ）和接收内存池。

每个 bthread tag 下默认有 4 个 worker，按需创建，连接分配到其中一个 worker。每个 worker 管理一个 SRQ，收到事件时由 bthread 处理队列，不占用专门的常驻线程。

`RdmaEndpoint` 通过 [RdmaConnection 接口](../../src/brpc/rdma/rdma_connection.h) 选择 `RqConnection`（专用 RQ/CQ）或 `SrqConnection`（共享 SRQ/CQ），两条路径都通过 `RdmaEndpoint::Deliver` 将数据交给 InputMessenger 解析。

## 适用场景

SRQ 适用于海量连接、稀疏请求的 RPC 场景。例如，客户端需要连接大量分片或下游节点，但同一时刻只有少量连接在收发请求，大部分连接处于空闲状态。专用 RQ 为每条连接预留接收块和 CQ，内存随连接数增长。SRQ 将这些资源集中到 worker 上，按同时活跃的请求量配置容量。

对于单连接持续高并发、少量连接持续满载的负载，SRQ 节省的内存有限，共享资源竞争还可能影响吞吐和尾延迟。选择时，应按实际连接数、活跃比例、消息大小和突发并发，比较两种模式的内存、CPU、吞吐及 P50/P99 延迟。

## 优势

- **节省接收资源**：多个连接共享接收块和 CQ，无须为每条空闲连接单独分配接收缓冲区。QP、SQ、发送记录和 Socket 状态仍按连接分配。
- **首次发送无需申请额度**：握手时确定初始发送窗口，连接可以直接发送数据。后续通过 soft request / hard request 请求新的发送额度，由对端返回 grant。grant 可随反向数据返回，必要时单独发送控制消息。
- **支持零拷贝**：发送可直接引用已注册的 IOBuf 数据。启用 `rdma_recv_zerocopy` 后，接收片段不小于 `rdma_zerocopy_min_size` 且空闲块足够时，可以直接把接收块交给上层。小片段或空闲块不足时，将数据复制到普通 IOBuf，原接收块立即复用。这可以防止未收完的消息或长期持有的附件占满接收缓冲区。

## 限制

- **连接间有资源竞争**：同一 worker 的连接共用接收队列、TX CQ 额度和 CQ 处理能力。大量连接同时发送时，可能需要等待发送额度，或因对端暂无接收请求而触发 RNR 重试。TX CQ 额度目前不保证在连接间严格公平分配。共享 CQ 或 SRQ 的致命错误会影响该 worker 上的所有连接。
- **本地条件**。SRQ 需要 v3 握手、事件模式以及足够的网卡和驱动资源。使用 polling 模式时，即使客户端优先使用 SRQ，首轮 hello 也直接请求专用 RQ。
- **握手回退**。若客户端在发送 hello 前无法创建 SRQ，会在原 TCP 连接上尝试专用 RQ。v3 服务端仅在拒绝本轮握手时设置 `declined=true`，并将必填参数清零，以便旧客户端识别。若应答中没有该字段，客户端也会将必填参数全零，或专用 RQ 参数合法且 `qp_num=0` 的历史应答识别为拒绝。收到拒绝报文、收到有效的专用 RQ 应答，或本地 SRQ QP 激活失败时，客户端发送 `ACK=0` 结束本轮握手。本地专用 QP 分配成功后，客户端在新连接上交换 v3 专用 RQ 参数。如果分配失败，就在原连接上使用 TCP。如果第二轮也被拒绝，则在第二条连接上使用 TCP。仅支持 TCP 的服务端返回相同的拒绝报文，因此启用 SRQ 的客户端可能多建一条连接。

## 使用方法

启用 RDMA 后，在客户端设置 `rdma_connect_srq=true` 即可优先请求 SRQ。两端均使用事件模式（默认）。服务端默认接受 SRQ 请求，按需创建或复用 worker。如需拒绝新的 SRQ 请求，在服务端设置 `rdma_accept_srq=false`。参见 [SRQ 开关与参数](#srq-开关与参数)。

## 容量规划

`rdma_recv_block_type` 控制接收块大小，默认每块 8 KiB。按默认配置，每个 worker 用于 SRQ 接收的 2048 个缓冲区约占 16 MiB，接收池最多占用约 128 MiB，4 个 worker 合计最多约 512 MiB。这些数值只计算接收块内存，元数据、QP/SQ/CQ 和普通 IOBuf 内存池等开销需要另外计算。

初始化时按 `rdma_srq_depth` 预分配接收块，并分配一批备用块。运行中空闲块不足时，后台按段扩容。`rdma_srq_pool_blocks` 是容量上限，不表示启动时的分配量，也不限制 RPC 消息大小或进程总内存。已分配的分段目前不会因空闲自动释放。复制接收数据所用的 IOBuf 来自普通内存池，由 `rdma_memory_pool_*` 参数管理。

调整参数时需要注意：

- `rdma_srq_pool_blocks` 必须大于 `rdma_srq_depth`。留足备用块，才能在业务或解析器持有接收数据时继续零拷贝。备用块不足时会改用复制。
- `rdma_srq_window` 表示每条连接的发送额度，不对应为该连接预留的物理接收块。接收深度应按同时活跃连接的突发流量设置，单纯增大发送窗口可能加重接收队列压力。
- `rdma_srq_tx_cq_size` 必须大于 `rdma_srq_control_reserve`。可提交的发送请求数还受每连接 SQ 和发送窗口限制，只增加其中一个参数不一定提高吞吐。
- 增加 `rdma_srq_workers` 可以让更多 worker 分担不同连接的处理工作，但也会增加 SRQ、CQ 和接收池的内存开销。同一连接始终由一个 worker 处理。

`rdma_sq_size`、`rdma_rq_size` 和 `rdma_cqe_poll_once` 用于专用 RQ，不控制 SRQ。SRQ 每次查询 TX CQ 或 RX CQ 最多读取 32 个 CQE。全局 `rdma_max_sge` 仍会限制 SRQ 发送的 SGE 数。接收深度、CQ 容量、SGE 和 inline 大小还受网卡及驱动能力限制。

# 单边 RDMA READ

针对携带大块 attachment 的 RPC，专用 RQ 支持混合使用双边 `SEND` 与单边 `RDMA READ`：

- 小消息继续走低延迟 `SEND/RECV`；
- 满足条件的大 attachment 由发送方通过 `SEND` 发送协议头、`meta`、序列化 payload 及源内存 descriptors，接收方按准确长度分配目标内存后发起 `RDMA READ` 拉取数据。

完整架构设计、协议帧格式与性能实测见 [RDMA 单边传输设计](https://github.com/apache/brpc/discussions/3808)。

## 开启方式与自动选路

在客户端与服务端调用 `brpc::rdma::GlobalRdmaInitializeOrDie()` 前同时设置 `--rdma_enable_read=true`。事件模式和轮询模式均支持 READ。专用 RQ 会在 v3 握手中为 `baidu_std` 和 `fb_rpc` 协商单边 READ 能力（包括在途并发深度、单笔最大长度 `read_max_size` 与最大 segment 数）。

> **注意**：首个 RDMA Server 或专用 RQ Channel 初始化时即会按 `--rdma_read_pool_initial_mb`（默认 1 GiB）创建默认接收内存池；若内存分配或 MR 注册失败，对应的 `Server::Start` 或 `Channel::Init` 会直接失败（优先请求 SRQ 的客户端推迟到回退专用 RQ 时建池，此时失败会终止握手而不会静默退回双边 SEND）。

请求和响应各自独立选路。日常调优通常只需关注 `--rdma_read_min_size`，完整 attachment（总字节数记为 `B`）同时满足下表全部条件时自动走 `RDMA READ`，**任一条件不满足则在发出帧头前无损退回普通 `SEND`**（详见 [`SelectReadSuffix`](../../src/brpc/rdma/read_frame.cpp)）：

| 检查项 | 选路要求 | 相关参数 / 默认值 |
| --- | --- | --- |
| **连接能力** | 专用 RQ v3 握手成功协商 READ，且当前方向在途 READ 深度 > 0 | `--rdma_enable_read=true` |
| **附件总长 `B`** | `B >= max(本端, 对端 rdma_read_min_size)`，且不超过本端 `max_body_size`、`INT32_MAX` 与对端通告的 `read_max_size` | `--rdma_read_min_size=524288`（512 KiB）<br>`--max_body_size=67108864`（64 MiB） |
| **源 MR 权限** | Attachment 覆盖的所有内存块均具备 `REMOTE_READ` 权限（允许合法的零值 `rkey`；显式 `LOCAL_ONLY` 或仅带旧式 `lkey` 的块不可走 READ） | 见下文发送侧和用户自有内存注册示例 |
| **合并后段数 `N`** | 地址连续且 `rkey` 相同的相邻区间合并后，`N <= min(1024, 对端上限)` | 握手自动协商 |
| **分段成本** | 当 `S > 0` 时要求 `N <= 1 + ceil(B / S)`（允许首尾跨页残段，如 512 KiB 最多允许 9 段；普通 8 KiB 块拼成的 1 MiB 约 129 段，会自动退回 SEND） | `--rdma_read_segment_cost=65536`（64 KiB，设为 `0` 可单独关闭此项） |

## 发送侧：构造 Attachment 与水位控制

普通 `IOBuf::append()` 默认写入带 32B 块头的 8 KiB 块，各块有效数据地址不连续，大附件会因段数过多退回 `SEND`。要让发送侧稳定走 `RDMA READ`，推荐使用以下两种方式之一构造 attachment：

1. **使用 `MakeReadSourceAppender(block_size)` 从内置发送内存池取连续大块**（拷贝写入）：

   ```cpp
   #include "brpc/rdma/memory_allocator.h"

   // 传入期望的连续块字节数（不超过单个 Arena 时可直接传 attachment 总长）
   butil::IOBufAppender out = brpc::rdma::MakeReadSourceAppender(payload.size());
   if (out.append(payload.data(), payload.size()) != 0) {
       cntl.SetFailed("Cannot build request attachment");
       return;
   }
   out.move_to(cntl.request_attachment());  // 若需在已有内容后追加，用 dst.append(out.buf().movable())
   ```

   未开启 READ 或设备不具备 READ 协商能力时，预热函数直接返回 0，不注册默认发送内存池。未指定自定义内存提供者时，追加器使用普通 `IOBuf` 块。

   - **默认发送内存池配置**：与接收内存池相互独立，按 64 KiB 页管理，容量不受 `max_body_size` 影响：
     - `--rdma_read_source_pool_initial_mb`（默认 256 MiB）：首次使用时同步注册的初始容量；可在启动阶段调用 `brpc::rdma::WarmUpDefaultReadSourcePool()` 提前完成预热注册；
     - `--rdma_read_source_pool_mb`（默认 1024 MiB）：最大容量上限（设为 `0` 可禁用默认发送内存池）；
     - `--rdma_read_source_pool_arena_mb`（默认 64 MiB）：单个 Arena 大小（1～2048 之间的 2 的幂），初始容量与上限均须为其整数倍，单个申请块不能超过一个 Arena（超大附件请传入不超过 Arena 大小的 `block_size` 分多块写入）。
   - **空间不足自动兜底**：若当前 Arena 无足够连续块，后台会异步扩容新 Arena，本次剩余数据自动改写普通 `IOBuf` 块，不会导致写入报错；也可向 `MakeReadSourceAppender(block_size, provider)` 传入自定义的 `RegisteredBlockProvider`。

2. **零拷贝包装用户自有已注册内存**：调用四参数 `RegisterMemoryForRdma` 获取 `{lkey, rkey}` 后，用 `brpc::rdma::AppendRegisteredMemory` 挂入 attachment（详见 [用户自有内存注册与零拷贝](#用户自有内存注册与零拷贝)）。

- **发送端连接水位与源内存回收**：
  - 已发布 READ 的 attachment 字节数会计入当前 Socket 的 `_unwritten_bytes`；超过 `--socket_max_unwritten_bytes`（默认 64 MiB）时后续普通写入返回 `EOVERCROWDED` 反压；
  - 只有收到 `READ_DONE` 后，attachment 字节数才会计入 Socket 的输出流量。
  - 收到对端 `READ_DONE`、`READ_REJECTED` 或连接关闭并完成 QP 销毁 / `RESET` 后，框架扣回字节数并在锁外释放源 `IOBuf` 引用（自定义 deleter 请勿长时间阻塞，以免拖慢同一轮询器上的其他 QP）。

## 接收侧：默认接收内存池与自定义分配器

### 默认 Buddy 接收内存池与流控错误码

- **64 KiB 页对齐与多段拼接**：
  - 进程内所有 READ 连接共用同一个 `ReadTargetAllocator`。默认分片 Buddy 接收内存池按 **64 KiB 页**分配（元数据外置，起始地址按页对齐，除末段外每段长度均为页大小的整数倍）；
  - 优先在单 Arena 内分配连续页；出现碎片时自动在单 Arena 或跨 Arena 拼接多段，单条或多条 READ WR 通过多个本地 SGE 写入；
  - 用户若需用单个连续指针访问收到的 attachment，请先检查 `attachment.backing_block_num() == 1`；服务端也可直接通过 `cntl->response_attachment().swap(cntl->request_attachment())` 零拷贝原样回显或转发。
- **缺页异步排队与拒绝保护**：
  - 接收内存池暂时缺页时，请求进入近似 FIFO 队列异步等待归还或后台扩容，不阻塞同连接后续普通 `SEND` 消息的处理；
  - `--rdma_read_max_pending_inline_bytes`（默认 64 MiB，**生产环境请保持正值**）限制单连接排队等待分配的请求 inline 字节总和，`--rdma_read_allocation_timeout_ms`（默认 30,000 ms）限制单笔最长等待时间；
  - 超出预算、等待超时或被自定义分配器拒绝时，接收端在投递 READ WR 前回传 `READ_REJECTED`，**原连接保持可用且不计入熔断统计**：

| 分配拒绝发生位置 | RPC 错误码 | 含义与默认重试行为 |
| --- | --- | --- |
| 服务端无法分配请求 attachment | `EREADALLOC` | 服务端方法尚未执行；若客户端配置了重试次数，默认优先换其他节点重试 |
| 客户端无法分配响应 attachment | `EREADRESPALLOC` | 服务端方法可能已执行完毕；默认不自动重试 |

### 自定义接收分配器速查

两种内置接收内存池都由 bRPC 统一注册本地写和远端读权限，包括通过 `memory_backend` 提供的内存。若需自行管理注册或使用 `LOCAL_ONLY` 内存，请实现 `RegisteredBlockProvider` 或 `ReadTargetAllocator`。

如需接入大页、SPDK DMA 或自有缓存池，可在 RDMA 初始化后、**启动首个 RDMA Server 或专用 RQ Channel 前**调用 `SetReadTargetAllocator()` 安装自定义分配器（完整接口契约与异步 `ReadTargetFuture` 用法见 [`memory_allocator.h`](../../src/brpc/rdma/memory_allocator.h)）：

| 需求场景 | 接入方式 | 空间不足时的行为 |
| --- | --- | --- |
| 替换底层内存为 Hugepage / SPDK DMA，同时保留多段拼接、FIFO 等待与后台扩容 | 配置 `ReadTargetPoolOptions::memory_backend`，调用 `NewBuddyReadTargetAllocator(options)` | 内置 FIFO 异步排队与后台扩容，超时以 `ENOBUFS` 拒绝 |
| 要求接收结果必须是**单段连续内存**（且单笔上限受单个 Arena 大小约束） | 调用 `NewContiguousReadTargetAllocator(options)` 创建固定容量连续池 | 无足够大连续块时立即返回 `EAGAIN`（不拼接、不排队） |
| 接入用户现有的同步单块对象池 | 实现 `RegisteredBlockProvider`（可覆盖 `MaxBlockSize()` 通告单块上限），用 `MakeSyncReadTargetAllocator()` 包装 | 按 `Allocate()` 返回的正 `errno` 立即拒绝该笔 READ |
| 接入用户自定义多段或外部异步分配队列 | 直接继承实现 `ReadTargetAllocator::Allocate()`，在 CQ 线程非阻塞返回 `ReadTargetFuture` | 同步返回 `Ready`/`Error`，或通过 `MakeReadTargetPromise()` 异步唤醒 |

### 使用 SPDK DMA 内存

以下示例将 SPDK DMA 内存作为 Buddy 接收内存池的底层后端（初始注册 256 MiB，按需扩容至 4 GiB）：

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
    options.arena_count = 4;           // 初始 256 MiB
    options.max_arena_count = 64;      // 上限 4 GiB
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

使用注意事项：

- `memory_backend` 的分配与释放回调可能并发执行；内存池销毁时会先注销 MR 再调用 `free`，请确保 SPDK 环境在最后一个区域释放前保持有效；
- 回退走普通 `SEND` 的小附件来自普通接收块，且 `IOBuf` 切片可能改变首段偏移或末段长度；向 NVMe 控制器提交异步 I/O 前，仍需检查各段地址的页边界、DMA 映射与 LBA 长度对齐，并在 NVMe 完成回调前一直持有该 `IOBuf` 引用。

## 用户自有内存注册与零拷贝

未向网卡注册的外部内存如果直接通过 `append_user_data()` 挂入 `IOBuf`，在 RDMA 发送时会直接报 `ERDMAMEM` 失败。请先初始化 RDMA，再根据是否需要允许对端发起 `RDMA READ` 选择注册接口（头文件 [`brpc/rdma/rdma_helper.h`](../../src/brpc/rdma/rdma_helper.h)）：

### 仅用于本地发送（SEND）

- **推荐方式（兼容合法的零值 `lkey`）**：调用 `RegisterMemoryForRdma(buf, len, brpc::rdma::RdmaAccess::LOCAL_ONLY, &keys)` 注册本地权限，成功返回 `0`，再通过 `brpc::rdma::AppendRegisteredMemory(&iobuf, ptr, size, deleter, keys, brpc::rdma::RdmaAccess::LOCAL_ONLY)` 包装块或子区间（空 `deleter` 表示由调用方自行管理生命周期）。
- **兼容旧接口**：调用双参数 `RegisterMemoryForRdma(buf, len)` 获取 `lkey`，作为 `meta`（`1..UINT32_MAX`）传给 `append_user_data_with_meta`（框架会直接使用该 `lkey` 并对该 WR 关闭 inline；若直接包装注册基址也可省略 `meta` 由发送侧查表，但包装子区间必须显式传入 key）。

### 同时支持远端读取（SEND + READ）

调用四参数 `RegisterMemoryForRdma` 传入 `RdmaAccess::REMOTE_READ` 一次注册本地写与 `REMOTE_READ` 权限，并将返回的 `{lkey, rkey}` 交给 `brpc::rdma::AppendRegisteredMemory`（整段大区域只需注册一次，内部子块可并发切片复用）：

```cpp
brpc::rdma::MemoryRegistration keys;
int err = brpc::rdma::RegisterMemoryForRdma(
    region_base, region_len, brpc::rdma::RdmaAccess::REMOTE_READ, &keys);
if (err != 0) {
    // 处理注册失败
}

// 包装该注册区域内的任意子区间，可同时用于 RDMA READ 和 SEND
brpc::rdma::AppendRegisteredMemory(
    &cntl.request_attachment(), sub_ptr, sub_len, my_sub_block_deleter,
    keys, brpc::rdma::RdmaAccess::REMOTE_READ);
```

### 安全注销与内存回收

当该注册区域内的所有子块均已归还、且相关在途收发全部完成后，使用 `brpc::rdma::ReleaseRegisteredMemory(region_base, free_region)` 注销 MR 并释放底层内存：

- **切勿持锁调用**：RDMA 运行期间框架会将 `ibv_dereg_mr` 卸载到后台 `bthread`（若 `bthread` 创建失败则回退到后台 `pthread`），并在注销成功后调用 `free_region(region_base)`；当 RDMA 已停用后，注销和 `free_region` 会**在当前调用线程同步执行**，因此调用前不得持有 `free_region` 内部可能获取的锁；
- **注销失败保护**：若后台调度与 `ibv_dereg_mr` 失败，框架会打印错误日志并原地保留该段被内核锁定的虚拟地址与回调闭包，既不提前释放物理内存也不无限重试；调用方必须等 `free_region` 实际执行后才能复用该地址。

## 兼容性、安全边界

- **信任域安全边界**：
  - 默认 `--rdma_enable_read=false` 时，普通 RDMA `block_pool` 仅以本地权限注册，不暴露远端访问能力；
  - 开启 `--rdma_enable_read=true` 后，普通 `block_pool`、默认发送内存池和接收内存池的 MR 均包含 `IBV_ACCESS_REMOTE_READ`。由于 `rkey` 的硬件授权粒度是整个 MR，对端拿到某个块的 `rkey` 后在物理上可读取同一 MR 内的其他内存块，**请仅在通信双方处于同一信任域时开启单边 READ**。
- **单边 READ 的协议认证限制**：
  - 单边 READ 帧要求协议的 `InputMessageHandler::verify` 为空或使用协议内置校验函数（`baidu_std` 服务端仍可通过 `ServerOptions.auth` 正常接入自定义 `Authenticator`）；
  - 若替换了底层自定义 `verify` 函数，接收端遇到 READ 帧会以 `EPROTONOSUPPORT` 关闭连接（双边 SEND 与 TCP 无此限制）。

# 参数

可配置参数如下：
* `rdma_trace_verbose`：打印 RDMA 建连日志，默认 `false`。
* `rdma_client_handshake_version` 已废弃，保留以兼容旧启动参数。客户端始终先尝试 v3。
* `rdma_recv_zerocopy`：启用接收零拷贝，默认 `true`。
* `rdma_zerocopy_min_size`：接收零拷贝的最小片段大小，默认 512 B。
* `rdma_recv_block_type`：接收缓冲区的块类型，可选 `default`（8 KiB）、`large`（64 KiB）或 `huge`（2 MiB），默认 `default`。
* `rdma_prepared_qp_size`：预先创建的 QP 队列大小，默认 128。
* `rdma_prepared_qp_cnt` 控制**每个进程**预建的专用 QP 数量，默认 1024。事件模式下，每个条目占用 1 个 QP、2 个 CQ 和 1 个 completion channel fd。默认资源池合计占用 1024 个 QP、2048 个 CQ 和 1024 个 fd。polling 模式下，每个条目占用 1 个 QP 和 1 个收发共用的 CQ，completion channel fd 开销为零。此前通过启用 SRQ 跳过专用 QP 预建的部署，可在升级时将该参数设为 0，继续按需分配专用 QP。
* `rdma_max_sge`：每个发送请求允许的最大 SGE 数，默认 0，表示使用设备支持的上限。
* `rdma_sq_size`：SQ 大小，默认 128。
* `rdma_rq_size`：RQ 大小，默认 128。
* `rdma_cqe_poll_once`：每次从 CQ 获取的最大 CQE 数，默认 32。
* `rdma_gid_index`：本地 GID 表的索引，默认 -1，表示选择最大的可用索引。
* `rdma_port`：IB 设备的端口号，默认 1。
* `rdma_device`：IB 设备名称，默认为空，表示使用第一个 active 的设备。
* `rdma_memory_pool_initial_size_mb`：内存池初始大小，单位为 MB，默认 1024。
* `rdma_memory_pool_increase_size_mb`：内存池每次扩容的大小，单位为 MB，默认 1024。
* `rdma_memory_pool_max_regions`：内存池的最大分段数，默认 3。
* `rdma_memory_pool_buckets`：内存池用于分散锁竞争的 bucket 数量，默认 4。
* `rdma_memory_pool_tls_cache_num`：每个线程缓存的块数，默认 128。
* `rdma_use_polling`：启用 RDMA 轮询模式，默认 `false`。
* `rdma_poller_num`：轮询器数量，默认 1。
* `rdma_poller_yield`：轮询器是否主动让出 CPU，默认 `false`。
* `event_dispatcher_edisp_unsched`：控制 EventDispatcher 是否不可被调度，默认 `false`。设为 `true` 时不可被调度。
* `rdma_disable_bthread` 默认为 `false`。启用后直接处理普通双边消息，轮询线程使用 `BTHREAD_ATTR_PTHREAD`。单边 READ 接收等待和内存池异步唤醒仍使用普通 bthread，避免阻塞 CQ。

## 单边 RDMA READ 参数

| 参数 | 默认值 | 说明 |
| --- | --- | --- |
| `rdma_enable_read` | `false` | 开启专用 RQ 上的单边 RDMA READ 协商与收发（需通信双端在初始化前同时开启） |
| `rdma_read_min_size` | `524288` | 触发单边 READ 的最小 attachment 字节数（初始化前设置，必须为正数，握手取双端较大值） |
| `rdma_read_segment_cost` | `65536` | 发送端分段成本阈值 `S`（字节，默认 64 KiB），要求合并后段数 `N <= 1 + ceil(B / S)`；设为 `0` 关闭该检查 |
| `rdma_read_source_pool_initial_mb` | `256` | 默认 READ 发送内存池首次使用时同步注册的容量（MiB） |
| `rdma_read_source_pool_mb` | `1024` | 默认 READ 发送内存池最大容量上限（MiB）；设为 `0` 禁用默认发送内存池 |
| `rdma_read_source_pool_arena_mb` | `64` | 默认 READ 发送内存池单个 Arena 大小（MiB，取 1～2048 之间的 2 的幂） |
| `rdma_read_pool_initial_mb` | `1024` | 默认 READ 接收内存池初始注册容量（MiB） |
| `rdma_read_pool_mb` | `4096` | 默认 READ 接收内存池最大容量上限（MiB） |
| `rdma_read_max_pending_inline_bytes` | `67108864` | 单条连接上排队等待分配目标内存的 READ 请求 inline 字节总上限（默认 64 MiB，生产环境请保持正值） |
| `rdma_read_allocation_timeout_ms` | `30000` | 单笔 READ 接收内存分配排队的最长等待时间（毫秒，超时以 `ENOBUFS` 拒绝） |

## SRQ 开关与参数

以下 SRQ 配置在进程启动时设置，`rdma_accept_srq` 也支持运行时修改。除另有说明外，容量均按**每个 worker**计算。

* `rdma_connect_srq` 控制出站连接请求的接收队列，默认 `false`（专用 RQ）。设为 `true` 时优先请求 SRQ。
* `rdma_accept_srq` 控制整个进程对新入站 SRQ 握手的准入，默认 `true`。设为 `false` 后，服务端在分配 SRQ 资源前静默回复 `declined=true`。v2 和 v3 的专用 RQ 请求仍按原流程协商。已有 worker 和接收池继续供已建立的 SRQ 连接使用。服务端在每次新的入站 SRQ 握手时读取一次开关。若 `immutable_flags=false`，可通过 `/flags` 在线修改。
* `rdma_srq_workers`：每个 bthread tag 的 worker 数量，默认 4。
* `rdma_srq_depth`：SRQ 中接收请求（WR）的目标数量，也用于配置 RX CQ 容量，默认 2048。
* `rdma_srq_pool_blocks` 限制每个 SRQ worker 可持有的接收块总数，默认 16384。已投递到 SRQ 的块、空闲块和上层持有的零拷贝接收块都计入上限。备用块不足时，worker 改用复制方式接收数据。
* `rdma_srq_window`：每条连接告知对端的发送窗口，初始及收到 grant 后使用此值，单位为数据 WR，默认 512。
* `rdma_srq_sq_size`：每连接 SQ 深度，包含控制消息预留槽位，默认 128。
* `rdma_srq_tx_cq_size`：创建共享 TX CQ 时指定的容量，默认 8192。
* `rdma_srq_control_reserve`：TX CQ 中为独立 grant 控制消息预留的额度，默认 64。
* `rdma_srq_max_sge`：每个发送 WR 的最大 SGE 数，还受全局 `rdma_max_sge` 和设备能力限制，默认 4。
* `rdma_srq_inline_size`：创建 QP 时请求的 inline 字节数，默认 128。
