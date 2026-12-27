# 概述

一些场景希望同样的请求尽量落到一台机器上，比如访问缓存集群时，我们往往希望同一种请求能落到同一个后端上，以充分利用其上已有的缓存，不同的机器承载不同的稳定working set。而不是随机地散落到所有机器上，那样的话会迫使所有机器缓存所有的内容，最终由于存不下形成颠簸而表现糟糕。 我们都知道hash能满足这个要求，比如当有n台服务器时，输入x总是会发送到第hash(x) % n台服务器上。但当服务器变为m台时，hash(x) % n和hash(x) % m很可能都不相等，这会使得几乎所有请求的发送目的地都发生变化，如果目的地是缓存服务，所有缓存将失效，继而对原本被缓存遮挡的数据库或计算服务造成请求风暴，触发雪崩。一致性哈希是一种特殊的哈希算法，在增加服务器时，发向每个老节点的请求中只会有一部分转向新节点，从而实现平滑的迁移。[这篇论文](http://blog.phpdr.net/wp-content/uploads/2012/08/Consistent-Hashing-and-Random-Trees.pdf)中提出了一致性hash的概念。

一致性hash满足以下四个性质：

- 平衡性 (Balance) : 每个节点被选到的概率是O(1/n)。
- 单调性 (Monotonicity) : 当新节点加入时， 不会有请求在老节点间移动， 只会从老节点移动到新节点。当有节点被删除时，也不会影响落在别的节点上的请求。
- 分散性 (Spread) : 当上游的机器看到不同的下游列表时(在上线时及不稳定的网络中比较常见),  同一个请求尽量映射到少量的节点中。
- 负载 (Load) : 当上游的机器看到不同的下游列表的时候， 保证每台下游分到的请求数量尽量一致。

# 实现方式

所有server的32位hash值在32位整数值域上构成一个环(Hash Ring)，环上的每个区间和一个server唯一对应，如果一个key落在某个区间内， 它就被分流到对应的server上。 

![img](../images/chash.png)

当删除一个server的，它对应的区间会归属于相邻的server，所有的请求都会跑过去。当增加一个server时，它会分割某个server的区间并承载落在这个区间上的所有请求。单纯使用Hash Ring很难满足我们上节提到的属性，主要两个问题：

- 在机器数量较少的时候， 区间大小会不平衡。
- 当一台机器故障的时候， 它的压力会完全转移到另外一台机器， 可能无法承载。

为了解决这个问题，我们为每个server计算m个hash值，从而把32位整数值域划分为n*m个区间，当key落到某个区间时，分流到对应的server上。那些额外的hash值使得区间划分更加均匀，被称为虚拟节点（Virtual Node）。当删除一个server时，它对应的m个区间会分别合入相邻的区间中，那个server上的请求会较为平均地转移到其他server上。当增加server时，它会分割m个现有区间，从对应server上分别转移一些请求过来。

由于节点故障和变化不常发生，我们选择了修改复杂度为O(n)的有序数组来存储hash ring，每次分流使用二分查找来选择对应的机器，由于存储是连续的，查找效率比基于平衡二叉树的实现高。线程安全性请参照[Double Buffered Data](lalb.md#doublybuffereddata)章节.

# 使用方式

我们内置了分别基于murmurhash3和md5两种hash算法的实现，使用要做两件事：

- 在Channel.Init 时指定*load_balancer_name*为 "c_murmurhash" 或 "c_md5"。
- 发起rpc时通过Controller::set_request_code(uint64_t)填入请求的hash code。

> request的hash算法并不需要和lb的hash算法保持一致，只需要hash的值域是32位无符号整数。由于memcache默认使用md5，访问memcached集群时请选择c_md5保证兼容性，其他场景可以选择c_murmurhash以获得更高的性能和更均匀的分布。

# 虚拟节点个数

通过-chash\_num\_replicas可设置默认的虚拟节点个数，默认值为100。对于某些特殊场合，对虚拟节点个数有自定义的需求，可以通过将*load_balancer_name*加上参数replicas=<num>配置，如：
```c++
channel.Init("http://...", "c_murmurhash:replicas=150", &options);
```

# 带权重的一致性哈希

上述算法中每台server的虚拟节点个数相同，不支持权重。如果让虚拟节点个数正比于权重，一台有k个虚拟节点的server的流量误差约为1/sqrt(k)：虚拟节点少则权重不准，多则hash ring的构建和存储开销大。因此我们另外提供了两种支持权重的算法，权重的设置方式同[wrr](client.md#wrr)，同样需要调用Controller::set_request_code。

- [c_maglev](client.md#c_maglev)：各server按权重轮流填充一张大小固定的查找表，选择时直接查表。
- [c_hrw](client.md#c_hrw)：每台server根据请求和自己的地址、权重计算一个值，选择值最大的server。

两者的区别在于：

| | c_maglev | c_hrw |
|---|---|---|
| 选择的开销 | O(1)，权重大部分不可用时为O(N) | O(N)，N为server数量 |
| server变化时的开销 | 重建查找表 | 可忽略 |
| 流量和权重的偏差 | 取整误差，少槽的server约为1/槽数 | 没有系统性偏差 |
| 单调性 | 近似满足，少量请求会在老节点间移动 | 满足 |

下表是600台权重相同的server的单次测试结果，仅供参考。其中"移动的请求"是目的地发生变化的请求的比例，新增1台和30台时理论上最少分别为0.17%和4.76%。

| | 选择 | 加入600台server | 新增1台后移动的请求 | 新增30台后移动的请求 |
|---|---|---|---|---|
| c_maglev（table_size=65537） | 0.14us | 4ms | 0.96% | 7.21% |
| c_maglev（table_size=655373） | - | - | 0.40% | 5.48% |
| c_hrw | 1.4us | 0.3ms | 0.17% | 4.78% |

## 如何选择

一般情况下推荐c_hrw：流量严格按权重分布，server变化时移动的请求最少，也没有需要调节的参数。它的代价是选择开销。权重相同时每台server约2.4ns（Xeon E5-2650 v4），可以用`QPS * server数量 * 2.4ns`估算一个client需要的CPU；不同的权重值越多开销越大，每台server的权重都不同时约19ns。下表按权重相同计算：

| 单个client的QPS | server数量 | c_hrw选择server占用的CPU | 推荐 |
|---|---|---|---|
| 500 | 600 | 约0.1%个核 | c_hrw |
| 2万 | 600 | 约3%个核 | c_hrw |
| 30万 | 600 | 约43%个核 | c_maglev |
| 10万 | 5000 | 约1.2个核 | c_maglev，并调大table_size |

使用c_maglev时应尽量一次性增删多台server，因为每次变化都会额外移动一些请求。server故障但未从命名服务中移除时，两者都只移动该server上的请求。

权重可以动态调整，不需要额外配置。如果各server权重的比例没有变化，更新完成后请求的目的地也不会变化。需要经常调整权重时推荐c_hrw，因为它移动的请求更少，也不需要重建查找表。

改变权重时，命名服务会先移除旧权重的server再加入新权重的server，和wrr一样，在这之间选择不到这些server。应避免同时改变所有server的权重，否则期间的请求可能以ENODATA失败。c_maglev需要重建查找表，这段时间更长。如果这样的channel是SelectiveChannel的子channel，这段时间内的任何一个ENODATA都会使整个子channel在下次健康检查前不可用。c_hrw能缩短这段时间但不能消除它，避免的办法是不要在一次更新中改变所有server的权重。嵌套使用两层c_maglev时两层用相同的哈希值查表，内层分布会不均匀，内层请使用c_hrw。

如果不需要相同的请求落到相同的server，请使用[wrr](client.md#wrr)等算法。两者都不限制单台server的负载，少数key占据大量流量时，对应的server可能过载，此时可以考虑[c_murmurhash_bl](client.md#c_murmurhash_bl)，但它不支持权重。
