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

# RDMA 用户指南

bRPC 基于 `libibverbs`（RDMA RC 模式）提供低延迟、高吞吐的零拷贝 RPC 传输，支持双边 `SEND/RECV`（专用 RQ 与共享接收队列 SRQ）以及面向大 attachment 的单边 `RDMA READ`。

---

## 1. 快速上手

### 1.1 环境要求与限制

- **系统与编译要求**：
  - 仅支持 Linux，需安装对应的 RDMA 网卡驱动与 `libibverbs`；
  - 编译标准默认只需 **C++14**（若同时开启 `fb_rpc` / FlatBuffers 支持，或使用依赖 Abseil 的高版本 Protobuf，则需 **C++17**）。
- **支持的协议**：
  - `baidu_std`；
  - `fb_rpc`（需开启 FlatBuffers 编译选项）。

### 1.2 编译方式

- **使用 `config_brpc.sh`**：

  ```bash
  sh config_brpc.sh --with-rdma --headers="/usr/include" --libs="/usr/lib64 /usr/bin"
  make -j

  cd example/rdma_performance && make
  ```

- **使用 CMake**：

  ```bash
  cmake -B build -DWITH_RDMA=ON && cmake --build build -j

  cmake -S example/rdma_performance -B example/rdma_performance/build
  cmake --build example/rdma_performance/build -j
  ```

- **使用 Bazel**：

  ```bash
  bazel build --define=BRPC_WITH_RDMA=true //:brpc
  bazel build --define=BRPC_WITH_RDMA=true example:rdma_performance_server example:rdma_performance_client
  ```

### 1.3 最小接入示例

建议在进程启动早期、并发分配 `IOBuf` 之前调用 `brpc::rdma::GlobalRdmaInitializeOrDie()`，使全局 `IOBuf` 直接使用已注册的 RDMA 内存池；随后将 `ServerOptions` 和 `ChannelOptions` 的 `socket_mode` 设为 `brpc::SOCKET_MODE_RDMA`：

```cpp
#include "brpc/channel.h"
#include "brpc/server.h"
#include "brpc/rdma/rdma_helper.h"

int main(int argc, char* argv[]) {
    GFLAGS_NAMESPACE::ParseCommandLineFlags(&argc, &argv, true);

    // 1. 在并发使用 IOBuf 前初始化 RDMA 环境与全局注册内存池
    brpc::rdma::GlobalRdmaInitializeOrDie();

    // 2. 服务端开启 RDMA
    brpc::Server server;
    // server.AddService(...);
    brpc::ServerOptions server_opt;
    server_opt.socket_mode = brpc::SOCKET_MODE_RDMA;
    server.Start(8002, &server_opt);

    // 3. 客户端开启 RDMA
    brpc::Channel channel;
    brpc::ChannelOptions chan_opt;
    chan_opt.socket_mode = brpc::SOCKET_MODE_RDMA;
    channel.Init("127.0.0.1:8002", &chan_opt);
    // ...
}
```

初始化时 bRPC 会自动探测首个 `ACTIVE` 网卡、端口与可用 GID；多网卡或特定 RoCE v2 环境下可通过 `--rdma_device`、`--rdma_port`、`--rdma_gid_index` 显式指定（见 [7.1 节](#71-设备选择建连与调试)）。

---

## 2. 架构概览与模式选型

### 2.1 建连握手与自动回退

- 新建连接先通过 TCP 交换 GID、QPN、窗口深度与单边能力等参数，再将 RC QP 切换到就绪状态；
- RDMA 建连完成后，原 TCP 连接保持 `ESTABLISHED` 状态但不再传输用户数据；一旦 TCP 连接断开，对应的 RDMA 连接同步置错；
- 客户端默认发起 **v3 握手**。
  - 若对端在返回 v3 标识前断开/重置，或返回旧版 v2 标识，客户端会在原连接超时预算内自动重连并回退到 **v2 专用 RQ**（最多发送两轮 hello）；
  - 若对端仅支持 TCP，则自动回退到 TCP 传输。

### 2.2 三种传输模式选型

| 模式 | 队列与缓冲模型 | 开启方式 | 核心优势 | 注意事项 / 限制 | 适用场景 |
| --- | --- | --- | --- | --- | --- |
| **专用 RQ**<br>（双边 SEND/RECV） | 每连接独占 QP + RQ + CQ，预投递固定接收块（默认 8 KiB） | 默认开启 | 小包延迟低，连接间无共享队列争抢 | 空闲连接也占用独立 RQ/CQ 与接收块；大包分片多、易产生同连接队头阻塞 | 通用低延迟 RPC、连接数适中 |
| **共享接收队列 SRQ**<br>（双边 SEND/RECV） | 每连接独立 QP/SQ，同 worker 连接共享 SRQ、RX/TX CQ 与接收池 | 客户端 `--rdma_connect_srq=true`（服务端默认接受） | 大幅降低海量空闲连接的接收内存与 CQ 开销 | 仅支持事件模式 + v3 握手；高并发满载时同 worker 连接间存在共享资源竞争 | 海量下游连接、同一时刻仅少数连接活跃 |
| **专用 RQ + 单边 READ** | 小消息仍走 SEND/RECV；大 attachment 由接收方按实际长度分配内存后发起 `RDMA READ` | 双端 `--rdma_enable_read=true` | 高并发大包吞吐翻倍、CPU 显著降低；消除大包对同连接小 RPC 的队头阻塞；接收内存按 64 KiB 页对齐 | 仅限同一信任域使用；需预留独立的接收内存池；仅支持专用 RQ v3 握手 | 存储 / AI 训推等携带 ≥ 512 KiB 大 attachment 的场景 |

### 2.3 事件模式与轮询模式（Polling）

- **事件模式（默认，`--rdma_use_polling=false`）**：通过 `completion channel fd` 挂入 `EventDispatcher` 驱动 `PollCq`，空闲时不空转 CPU，支持专用 RQ、单边 READ 和 SRQ。
- **轮询模式（`--rdma_use_polling=true`）**：由 `--rdma_poller_num` 个轮询线程持续轮询 CQ（可通过 `--rdma_poller_yield` 控制是否主动让出 CPU），省去中断与事件唤醒开销，适合极致低延迟的专用 RQ 场景（轮询模式下客户端不会请求 SRQ）。
  - 如需将 RDMA 轮询与 SPDK、`io_uring` 等外部轮询框架融合在同一线程，可使用 `brpc::rdma::InitPollingModeWithTag(tag, callback, init_fn, release_fn)` 在每轮 CQ 轮询中执行自定义回调。

---

## 3. 双边传输：专用 RQ 与共享接收队列（SRQ）

### 3.1 专用 RQ（默认模式）

- **预建 QP 资源池**：
  - 启动时按 `--rdma_prepared_qp_cnt`（默认 1024）和 `--rdma_prepared_qp_size`（默认 128）预先创建一批专用 QP/CQ，加速建连；预建资源耗尽后新连接按 `--rdma_sq_size` / `--rdma_rq_size` 动态创建；
  - 事件模式下每个预建条目占用 `1 QP + 2 CQ + 1 fd`，轮询模式下占用 `1 QP + 1 CQ`（无 `fd` 开销）；若进程主要使用 SRQ、无需预建专用 QP，可将 `--rdma_prepared_qp_cnt` 设为 `0`；
  - 连接关闭后直接销毁 QP/CQ，不重置回池复用，避免旧连接的异步硬件事件干扰新连接。
- **零拷贝分片收发**：
  - 发送侧保存 `IOBuf` 数据块引用直至发送 CQE 完成；单条 SEND WR 长度不超过对端单个接收块的有效容量（默认 8 KiB 块扣除 32B `IOBuf::Block` 头后为 8,160 B），超出时自动分片；
  - 接收侧在启用 `--rdma_recv_zerocopy=true`（默认）且片段不小于 `--rdma_zerocopy_min_size`（默认 512 B）时直接将接收块零拷贝交给上层，小片段则拷入普通 `IOBuf` 以尽快复用接收块。
- **滑动窗口与通知合并**：
  - 发送量受对端 RQ 窗口限制，接收端通过 32 位 `imm_data` 随反向数据捎带归还信用（无反向流量时达到阈值再单独发 ACK）；
  - 发送端按数据量、剩余窗口与累积 ACK 动态决定是否为 WR 置位 `IBV_SEND_SOLICITED`，并批量请求本地发送 CQE，减少中断与队列处理开销。
- **普通 `IOBuf` 注册内存池**：
  - 由 [`block_pool`](../../src/brpc/rdma/block_pool.cpp) 管理 8 KiB / 64 KiB / 2 MiB 三档块，建议根据峰值并发将 `--rdma_memory_pool_initial_size_mb` 设为充足容量，减少运行期动态扩容带来的多段地址查找开销。

### 3.2 共享接收队列（SRQ）

#### 开启与回退机制

- **启用方式**：保持事件模式（`--rdma_use_polling=false`），在客户端设置 `--rdma_connect_srq=true`；服务端默认 `--rdma_accept_srq=true` 接受入站 SRQ 握手（支持在 `immutable_flags=false` 时通过 `/flags` 在线关闭，关闭后已有 SRQ 连接不受影响）。
- **自动回退**：若客户端在轮询模式下运行、本地无法创建 SRQ，或收到服务端拒绝（`declined=true`），会自动回退尝试 **v3 专用 RQ**；若专用 RQ 仍失败或被拒，最终回退到 **TCP**（对纯 TCP 服务端建连时可能多尝试一条 TCP 连接）。

#### 资源模型、优势与限制

每个 `bthread` tag 下默认按需创建最多 4 个 SRQ worker（`--rdma_srq_workers`）。连接建立后固定绑定到一个 worker，收到完成事件时由 `bthread` 调度处理，不占用独立常驻线程：

- **主要优势**：
  - **节省空闲连接内存**：同 worker 连接共享 SRQ、RX CQ、TX CQ 和接收池，仅 QP/SQ 与 Socket 状态按连接分配；
  - **首包免申请额度**：握手阶段直接确定初始发送窗口（`--rdma_srq_window`），后续通过 soft / hard request 申请并通过反向数据捎带或独立控制帧补充 `grant`；
  - **自适应零拷贝**：空闲备用块充足且片段达到 `--rdma_zerocopy_min_size` 时直接零拷贝上交；备用块紧张时自动退回拷贝并立即回收接收块，防止慢消费者耗尽共享接收池。
- **主要限制**：
  - **同 worker 资源竞争**：多连接突发并发发送时共用 SRQ 接收深度与 TX CQ 额度（目前不做连接间严格公平调度），极端拥塞时可能等待 `grant` 或触发 RNR 重试；
  - **故障域共享**：共享 SRQ 或共享 CQ 发生致命硬件错误时，会影响绑定在该 worker 上的全部连接。

#### 容量规划与调参要点

默认 8 KiB 接收块下，单个 worker 预投递 2,048 个接收块（约 16 MiB），接收池上限 16,384 块（约 128 MiB），4 个 worker 合计上限约 **512 MiB**（不含 QP/CQ 元数据与普通 `IOBuf` 内存池）。调整 SRQ 参数时需遵守以下约束：

- `rdma_srq_pool_blocks` **必须大于** `rdma_srq_depth`：需留出足够备用块供上层零拷贝持有，否则会频繁退回内存拷贝（已扩容分段目前不会自动缩容）；
- `rdma_srq_window` 是单连接逻辑发送额度，不等于物理预留块数：应按同时活跃连接的突发总流量规划 `rdma_srq_depth`，只调大窗口容易加剧 SRQ 压力；
- `rdma_srq_tx_cq_size` **必须大于** `rdma_srq_control_reserve`；
- `--rdma_sq_size`、`--rdma_rq_size` 和 `--rdma_cqe_poll_once` **仅作用于专用 RQ**，不控制 SRQ（SRQ 请使用 `--rdma_srq_*` 系列参数，全局 `--rdma_max_sge` 仍限制 SRQ 发送 SGE 上限）。

---

## 4. 单边传输：RDMA READ

针对携带大块 attachment 的 RPC，专用 RQ 支持混合使用双边 `SEND` 与单边 `RDMA READ`：

- 小消息继续走低延迟 `SEND/RECV`；
- 满足条件的大 attachment 由发送方通过 `SEND` 发送协议头、`meta`、序列化 payload 及源内存 descriptors，接收方按准确长度分配目标内存后发起 `RDMA READ` 拉取数据。

完整架构设计、协议帧格式与性能实测见 [RDMA 单边传输设计](https://github.com/apache/brpc/discussions/3808)。

### 4.1 开启方式与自动选路

在客户端与服务端初始化 RDMA 前同时设置 `--rdma_enable_read=true`，专用 RQ 会在 v3 握手中为 `baidu_std` 和 `fb_rpc` 协商单边 READ 能力（包括在途并发深度、单笔最大长度 `read_max_size` 与最大 segment 数）。

> **注意**：首个 RDMA Server 或专用 RQ Channel 初始化时即会按 `--rdma_read_pool_initial_mb`（默认 1 GiB）创建默认接收内存池；若内存分配或 MR 注册失败，对应的 `Server::Start` 或 `Channel::Init` 会直接失败（优先请求 SRQ 的客户端推迟到回退专用 RQ 时建池，此时失败会终止握手而不会静默退回双边 SEND）。

请求和响应各自独立选路。日常调优通常只需关注 `--rdma_read_min_size`，完整 attachment（总字节数记为 `B`）同时满足下表全部条件时自动走 `RDMA READ`，**任一条件不满足则在发出帧头前无损退回普通 `SEND`**（详见 [`SelectReadSuffix`](../../src/brpc/rdma/read_frame.cpp)）：

| 检查项 | 选路要求 | 相关参数 / 默认值 |
| --- | --- | --- |
| **连接能力** | 专用 RQ v3 握手成功协商 READ，且当前方向在途 READ 深度 > 0 | `--rdma_enable_read=true` |
| **附件总长 `B`** | `B >= max(本端, 对端 rdma_read_min_size)`，且不超过本端 `max_body_size`、`INT32_MAX` 与对端通告的 `read_max_size` | `--rdma_read_min_size=524288`（512 KiB）<br>`--max_body_size=67108864`（64 MiB） |
| **源 MR 权限** | Attachment 覆盖的所有内存块均具备 `REMOTE_READ` 权限（允许合法的零值 `rkey`；显式 `LOCAL_ONLY` 或仅带旧式 `lkey` 的块不可走 READ） | 见 4.2 节与第 5 节 |
| **合并后段数 `N`** | 地址连续且 `rkey` 相同的相邻区间合并后，`N <= min(1024, 对端上限)` | 握手自动协商 |
| **分段成本** | 当 `S > 0` 时要求 `N <= 1 + ceil(B / S)`（允许首尾跨页残段，如 512 KiB 最多允许 9 段；普通 8 KiB 块拼成的 1 MiB 约 129 段，会自动退回 SEND） | `--rdma_read_segment_cost=65536`（64 KiB，设为 `0` 可单独关闭此项） |

### 4.2 发送侧：构造 Attachment 与水位控制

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

2. **零拷贝包装用户自有已注册内存**：调用四参数 `RegisterMemoryForRdma` 获取 `{lkey, rkey}` 后，用 `brpc::rdma::AppendRegisteredMemory` 挂入 attachment（详见 [第 5 节](#5-用户自有内存注册与零拷贝)）。

- **发送端连接水位与源内存回收**：
  - 已发布 READ 的 attachment 字节数会计入当前 Socket 的 `_unwritten_bytes`；超过 `--socket_max_unwritten_bytes`（默认 64 MiB）时后续普通写入返回 `EOVERCROWDED` 反压；
  - 只有收到 `READ_DONE` 后，attachment 字节数才会计入 Socket 的输出流量。
  - 收到对端 `READ_DONE`、`READ_REJECTED` 或连接关闭并完成 QP 销毁 / `RESET` 后，框架扣回字节数并在锁外释放源 `IOBuf` 引用（自定义 deleter 请勿长时间阻塞，以免拖慢同一轮询器上的其他 QP）。

### 4.3 接收侧：默认接收内存池与自定义分配器

#### 默认 Buddy 接收内存池与流控错误码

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

#### 自定义接收分配器速查

两种内置接收内存池都由 bRPC 统一注册本地写和远端读权限，包括通过 `memory_backend` 提供的内存。若需自行管理注册或使用 `LOCAL_ONLY` 内存，请实现 `RegisteredBlockProvider` 或 `ReadTargetAllocator`。

如需接入大页、SPDK DMA 或自有缓存池，可在 RDMA 初始化后、**启动首个 RDMA Server 或专用 RQ Channel 前**调用 `SetReadTargetAllocator()` 安装自定义分配器（完整接口契约与异步 `ReadTargetFuture` 用法见 [`memory_allocator.h`](../../src/brpc/rdma/memory_allocator.h)）：

| 需求场景 | 接入方式 | 空间不足时的行为 |
| --- | --- | --- |
| 替换底层内存为 Hugepage / SPDK DMA，同时保留多段拼接、FIFO 等待与后台扩容 | 配置 `ReadTargetPoolOptions::memory_backend`，调用 `NewBuddyReadTargetAllocator(options)` | 内置 FIFO 异步排队与后台扩容，超时以 `ENOBUFS` 拒绝 |
| 要求接收结果必须是**单段连续内存**（且单笔上限受单个 Arena 大小约束） | 调用 `NewContiguousReadTargetAllocator(options)` 创建固定容量连续池 | 无足够大连续块时立即返回 `EAGAIN`（不拼接、不排队） |
| 接入用户现有的同步单块对象池 | 实现 `RegisteredBlockProvider`（可覆盖 `MaxBlockSize()` 通告单块上限），用 `MakeSyncReadTargetAllocator()` 包装 | 按 `Allocate()` 返回的正 `errno` 立即拒绝该笔 READ |
| 接入用户自定义多段或外部异步分配队列 | 直接继承实现 `ReadTargetAllocator::Allocate()`，在 CQ 线程非阻塞返回 `ReadTargetFuture` | 同步返回 `Ready`/`Error`，或通过 `MakeReadTargetPromise()` 异步唤醒 |

#### 使用 SPDK DMA 内存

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

---

## 5. 用户自有内存注册与零拷贝

未向网卡注册的外部内存如果直接通过 `append_user_data()` 挂入 `IOBuf`，在 RDMA 发送时会直接报 `ERDMAMEM` 失败。请先初始化 RDMA，再根据是否需要允许对端发起 `RDMA READ` 选择注册接口（头文件 [`brpc/rdma/rdma_helper.h`](../../src/brpc/rdma/rdma_helper.h)）：

### 5.1 仅用于本地发送（SEND）

- **推荐方式（兼容合法的零值 `lkey`）**：调用 `RegisterMemoryForRdma(buf, len, brpc::rdma::RdmaAccess::LOCAL_ONLY, &keys)` 注册本地权限，成功返回 `0`，再通过 `brpc::rdma::AppendRegisteredMemory(&iobuf, ptr, size, deleter, keys, brpc::rdma::RdmaAccess::LOCAL_ONLY)` 包装块或子区间（空 `deleter` 表示由调用方自行管理生命周期）。
- **兼容旧接口**：调用双参数 `RegisterMemoryForRdma(buf, len)` 获取 `lkey`，作为 `meta`（`1..UINT32_MAX`）传给 `append_user_data_with_meta`（框架会直接使用该 `lkey` 并对该 WR 关闭 inline；若直接包装注册基址也可省略 `meta` 由发送侧查表，但包装子区间必须显式传入 key）。

### 5.2 同时支持远端读取（SEND + READ）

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

### 5.3 安全注销与内存回收

当该注册区域内的所有子块均已归还、且相关在途收发全部完成后，使用 `brpc::rdma::ReleaseRegisteredMemory(region_base, free_region)` 注销 MR 并释放底层内存：

- **切勿持锁调用**：RDMA 运行期间框架会将 `ibv_dereg_mr` 卸载到后台 `bthread`（若 `bthread` 创建失败则回退到后台 `pthread`），并在注销成功后调用 `free_region(region_base)`；当 RDMA 已停用后，注销和 `free_region` 会**在当前调用线程同步执行**，因此调用前不得持有 `free_region` 内部可能获取的锁；
- **注销失败保护**：若后台调度与 `ibv_dereg_mr` 失败，框架会打印错误日志并原地保留该段被内核锁定的虚拟地址与回调闭包，既不提前释放物理内存也不无限重试；调用方必须等 `free_region` 实际执行后才能复用该地址。

---

## 6. 兼容性、安全边界

- **信任域安全边界**：
  - 默认 `--rdma_enable_read=false` 时，普通 RDMA `block_pool` 仅以本地权限注册，不暴露远端访问能力；
  - 开启 `--rdma_enable_read=true` 后，普通 `block_pool`、默认发送内存池和接收内存池的 MR 均包含 `IBV_ACCESS_REMOTE_READ`。由于 `rkey` 的硬件授权粒度是整个 MR，对端拿到某个块的 `rkey` 后在物理上可读取同一 MR 内的其他内存块，**请仅在通信双方处于同一信任域时开启单边 READ**。
- **单边 READ 的协议认证限制**：
  - 单边 READ 帧要求协议的 `InputMessageHandler::verify` 为空或使用协议内置校验函数（`baidu_std` 服务端仍可通过 `ServerOptions.auth` 正常接入自定义 `Authenticator`）；
  - 若替换了底层自定义 `verify` 函数，接收端遇到 READ 帧会以 `EPROTONOSUPPORT` 关闭连接（双边 SEND 与 TCP 无此限制）。

---

## 7. 配置参数速查表

### 7.1 设备选择、建连与调试

| 参数 | 默认值 | 说明 |
| --- | --- | --- |
| `rdma_device` | `""` | 指定使用的 IB / RoCE 网卡名称；为空时自动选择第一个处于 `ACTIVE` 状态的设备 |
| `rdma_port` | `1` | 网卡端口号（RoCE 通常固定为 `1`） |
| `rdma_gid_index` | `-1` | 本地 GID 表索引；`-1` 表示自动选择最大的可用索引 |
| `rdma_ece` | `false` | 在 v3 握手中启用端到端 ECE（Enhanced Connection Establishment）协商；对端或本地库不支持时自动降级 |
| `rdma_trace_verbose` | `false` | 打印详细的 RDMA 建连握手与状态切换日志 |
| `rdma_client_handshake_version` | `3` | **已废弃**（仅保留命令行兼容），客户端始终先发起 v3 握手并按需回退 v2 |

### 7.2 专用 RQ、轮询模式与普通内存池

| 参数 | 默认值 | 说明 |
| --- | --- | --- |
| `rdma_sq_size` | `128` | 动态创建的专用 QP 发送队列（SQ）深度（不控制 SRQ） |
| `rdma_rq_size` | `128` | 动态创建的专用 QP 接收队列（RQ）深度（不控制 SRQ） |
| `rdma_prepared_qp_size` | `128` | 进程启动时预建专用 QP 的 SQ / RQ 深度 |
| `rdma_prepared_qp_cnt` | `1024` | 每进程预建的专用 QP 数量；设为 `0` 可跳过预建、改为按需创建 |
| `rdma_max_sge` | `0` | 单条发送 WR 允许的最大 SGE 数；`0` 表示采用网卡支持的上限（同时约束专用 RQ 与 SRQ） |
| `rdma_cqe_poll_once` | `32` | 专用 RQ 每次轮询 CQ 最多读取的 CQE 数 |
| `rdma_recv_block_type` | `"default"` | 双边接收缓冲块大小类型：`default`（8 KiB）、`large`（64 KiB）、`huge`（2 MiB） |
| `rdma_recv_zerocopy` | `true` | 是否开启双边接收零拷贝 |
| `rdma_zerocopy_min_size` | `512` | 触发接收零拷贝的最小片段字节数（小于该值则拷贝以尽快回收接收块） |
| `rdma_use_polling` | `false` | 开启 CQ 轮询模式（仅用于专用 RQ，开启后客户端不请求 SRQ） |
| `rdma_poller_num` | `1` | 轮询模式下的轮询器数量 |
| `rdma_poller_yield` | `false` | 轮询模式下轮询线程每轮是否主动让出 CPU |
| `event_dispatcher_edisp_unsched` | `false` | 控制 TCP 与 RDMA 的 `EventDispatcher` 是否不可被调度 |
| `rdma_disable_bthread` | `false` | 启用后直接处理普通双边消息，轮询线程使用 `BTHREAD_ATTR_PTHREAD`。单边 RDMA READ 接收等待和 Buddy 内存池异步唤醒仍使用普通 `bthread`，避免阻塞 CQ |
| `rdma_memory_pool_initial_size_mb` | `1024` | 普通 `IOBuf` 注册内存池初始大小（MB） |
| `rdma_memory_pool_increase_size_mb` | `1024` | 普通 `IOBuf` 注册内存池每次动态扩容大小（MB） |
| `rdma_memory_pool_max_regions` | `3` | 普通 `IOBuf` 注册内存池允许的最大区域（region）数量 |
| `rdma_memory_pool_buckets` | `4` | 普通 `IOBuf` 注册内存池用于分散锁竞争的 bucket 数量 |
| `rdma_memory_pool_tls_cache_num` | `128` | 普通 `IOBuf` 注册内存池每个线程本地缓存（TLS）的块数 |
| `rdma_memory_pool_user_specified_memory` | `false` | 由用户通过 `ExtendBlockPoolByUser()` 手动提供普通内存池底层内存（如自定义大页） |

### 7.3 单边 RDMA READ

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

### 7.4 共享接收队列（SRQ）

除 `rdma_connect_srq` 与 `rdma_accept_srq` 为进程级开关外，其余队列与池容量参数均按**每个 SRQ worker** 计算：

| 参数 | 默认值 | 说明 |
| --- | --- | --- |
| `rdma_connect_srq` | `false` | 客户端出站 v3 握手优先请求 SRQ（仅在事件模式下生效） |
| `rdma_accept_srq` | `true` | 服务端是否接受新的入站 SRQ 握手（支持运行时通过 `/flags` 修改，不影响已建连接） |
| `rdma_srq_workers` | `4` | 每个 `bthread` tag 下的最大 SRQ worker 数 |
| `rdma_srq_depth` | `2048` | 每个 worker 预投递到 SRQ 的接收 WR 数量（同时作为共享 RX CQ 容量） |
| `rdma_srq_pool_blocks` | `16384` | 每个 worker 接收池的最大块数上限（须大于 `rdma_srq_depth`） |
| `rdma_srq_pool_grow_blocks` | `256` | 运行期空闲块不足时后台每次扩容的块数 |
| `rdma_srq_pool_growth_retry_ms` | `100` | 后台扩容分配或注册 MR 失败后的重试间隔（毫秒） |
| `rdma_srq_pool_hugepages` | `false` | 尝试按 2 MiB 对齐接收池内存并建议内核启用透明大页（THP） |
| `rdma_srq_window` | `512` | 每条 SRQ 连接通告给对端的逻辑发送窗口额度（单位：数据 WR） |
| `rdma_srq_sq_size` | `128` | SRQ 模式下每条连接的独立 SQ 深度（含控制帧预留槽位） |
| `rdma_srq_tx_cq_size` | `8192` | 每个 worker 共享 TX CQ 的总容量（须大于 `rdma_srq_control_reserve`） |
| `rdma_srq_control_reserve` | `64` | 共享 TX CQ 中为独立 `grant` 控制消息预留的槽位数 |
| `rdma_srq_max_sge` | `4` | SRQ 模式下单条发送 WR 允许的最大 SGE 数（同时受 `rdma_max_sge` 与网卡上限约束） |
| `rdma_srq_inline_size` | `128` | SRQ 模式下创建 QP 请求的 `IBV_SEND_INLINE` 字节数 |
