# autolink vs ROS 2

3 次重复的中位数。数据在 [`data/`](data/)。

| | 同进程 | 跨进程 |
|---|---|---|
| autolink | INTRA | SHM |
| ROS 2 Humble | Fast DDS（`rmw_fastrtps_cpp`） | Fast DDS SHM + UDP |
| ROS 2 intra-process | rclcpp 零拷贝 | — |

autolink 为 HYBRID，本构建关闭 RTPS。同进程与跨进程各 15 项均优于 ROS 2 Fast DDS，峰值 RSS 更低，0 失败。

## 结果

### 加速比

![加速比](0_summary.png)

横轴为相对 ROS 2 Fast DDS 的加速比，1× 为持平。15 项全部高于 1×。差距最大的是 action 吞吐：4 个 client 时同进程 60×、跨进程 49×。pub/sub 1 KiB 吞吐为 17× / 14×。延迟随 payload 拉开，pub/sub 16 B 为 3.5× / 2.6×，1 MiB 为 10× / 3.1×。冷启动跨进程 18×。此图不含 intra-process 与 RSS。

### 延迟

![Pub/Sub 延迟](1_pubsub_latency.png)

RTT/2。实线 p50，虚线 p99。同进程 16 B 的 p50 为 3.1 µs，Fast DDS 为 10.7 µs，intra-process 为 5.0 µs。1 MiB 时 autolink 17.5 µs，接近 intra-process 的 14.9 µs，Fast DDS 为 178 µs。跨进程 1 MiB 的 p50 为 198 µs 对 608 µs；p99 为 274 µs 对 5.8 ms，尾延迟约 21×。

![零拷贝](6_zero_copy.png)

跨进程单向 p50。64 B 时 `Loan` / `Publish` / `Take` 为 17 µs，protobuf SHM 为 15 µs。64 KiB 起零拷贝不再随 payload 增长：10 MiB 仍为 7.6 µs，protobuf SHM 为 1.25 ms，约 165×。

### 吞吐

![Pub/Sub 吞吐](2_pubsub_throughput.png)

1 KiB 同进程 412k msg/s 对 24.5k（17×），跨进程 402k 对 28.7k（14×）；intra-process 为 157k。1 MiB 同进程 autolink 32.2k 与 intra-process 31.4k 持平，Fast DDS 为 9.4k；跨进程 8.3k 对 1.6k（5.2×）。同进程投递率 autolink 各档约 100%，Fast DDS 在 1 KiB 为 20%，intra-process 为 9%。跨进程 1 KiB 突发投递率 autolink 为 13%，Fast DDS 为 24%；1 MiB 为 84% 对 100%。

### Service

![Service](3_service.png)

16 B RTT：同进程 7.6 µs 对 30 µs，跨进程 9.0 µs 对 44 µs。1 MiB 跨进程 p99 为 0.75 ms 对 12 ms。4 个 client 的吞吐为同进程 545k req/s 对 31k（18×）、跨进程 454k 对 27k（17×）。16 个 client 时 autolink 仍为 486k / 608k req/s，0 失败；Fast DDS 降到 8.5k / 7.1k，并有 18 次失败。intra-process 与 Fast DDS 同量级。

### Action

![Action](4_action.png)

goal→result 的 p50：同进程 28 µs 对 119 µs，跨进程 41 µs 对 156 µs。intra-process 为 118 µs，与 Fast DDS 相当。cancel ack 同进程 18 µs 对 192 µs（11×）。4 个 client 的吞吐为 46k 对 754 goals/s（60×），跨进程 40k 对 815（49×），两端 0 失败。feedback 同进程 2.2 µs 对 66 µs。跨进程 feedback 延迟 autolink 为 375 µs，Fast DDS 为 219 µs；投递率则为 74% 对 19%。

### 参数、冷启动、序列化、内存

![参数与内存](5_params_coldstart_serialization_memory.png)

跨进程 set / get 的 p50 为 24 µs 对 76 µs / 55 µs。冷启动同进程 0.13 ms 对 0.81 ms，跨进程 0.10 ms 对 1.78 ms。64 B–1 KiB 的 protobuf 序列化约 40 ns/op，CDR 约 1.3 µs；64 KiB 以上两者接近，1 MiB 时 CDR 为 59–63 µs，protobuf 为 67 µs。峰值 RSS 同进程 39 MiB 对 115 MiB（intra-process 48 MiB）；跨进程 client / server 为 207 / 208 MiB 对 240 / 238 MiB。

## 实现

1. `Loan` / `Publish` / `Take`：POD 与 `ZeroCopyBuffer` 在 SHM chunk 内原地写入，读者持有 chunk 引用。
2. chunk 分配为有界 CAS；块 64 字节对齐；`generation` 防止 ABA。
3. 每进程独立 futex，只唤醒已订阅且处于等待的进程。
4. 单通道队列取出即释放；带回调的 Reader 只保留最新一条。
5. 无订阅者不写 SHM；Service 响应路径不做全量 reader 扫描；同进程 Client 共用响应通道。

## 方法

两端共用 `benchmark/common/bench_common.hpp`，消息为 `Blob{seq, stamp, aux, data[]}`。

| 项 | 定义 |
|---|---|
| inproc / xproc | 同进程 / 两进程 |
| pub/sub 延迟 | ping-pong RTT / 2；reliable，depth 1000 |
| pub/sub 吞吐 | 无节流突发；接收端 `CLOCK_MONOTONIC`；统计投递率 |
| service | 同步 RTT；N 个 client node 闭环 2 s |
| action | goal→result、20 ms 作业、cancel、200 条 feedback、N client 吞吐 |
| parameter | `ParameterClient` 对 `AsyncParametersClient` |
| 冷启动 | 新建 node + client 至首次成功调用 |
| RSS | 整轮结束后的峰值，含 SHM 映射 |

ROS 2：4 线程 `MultiThreadedExecutor`，Reentrant callback group，`ROS_DOMAIN_ID=77`，`ROS_LOCALHOST_ONLY=1`。多客户端场景独立进程，轮次之间清理 SHM。

## 复现

i9-14900K，Linux 7.0.0，未绑核。容器 `--ipc=private --shm-size=8g`。`run_benchmark.sh` 执行 `ipcrm --all`，仅能在私有 IPC 命名空间内运行。

```bash
WS=/workspace/autonomy OUT=/tmp/bench_build \
    bash src/autonomy/autolink/benchmark/build_in_container.sh
BUILD=/tmp/bench_build \
RESULTS=$WS/src/autonomy/autolink/docs/autolink_vs_ros/data REPS=3 \
    bash src/autonomy/autolink/benchmark/run_benchmark.sh

python3 src/autonomy/autolink/benchmark/plot_results.py \
    --data src/autonomy/autolink/docs/autolink_vs_ros/data \
    --out src/autonomy/autolink/docs/autolink_vs_ros
```

service / action 的线程模型与 ROS 2 不同；ROS 2 为默认配置。机器非独占，重复间波动约 ±10–20%。
