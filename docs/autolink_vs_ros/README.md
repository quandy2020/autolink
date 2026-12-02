# autolink vs ROS 2

3 次重复的中位数。三组 JSON 都在 [`data/`](data/)：`autolink_`、`fastrtps_`、`cyclone_`。同进程 intra-process 另存为 `fastrtps_ipc_`、`cyclone_ipc_`，不画进图。

| | 同进程 | 跨进程 |
|---|---|---|
| autolink | INTRA | SHM |
| Fast DDS | `rmw_fastrtps_cpp`，SHM + UDP | 同左 |
| Cyclone DDS 0.10.5 | `rmw_cyclonedds_cpp` 1.3.6 | 本地 UDP（未启动 iceoryx RouDi） |

autolink 为 HYBRID，本构建关闭 RTPS。相对两套 DDS 的 15 项加速比都高于 1×，0 失败。Fast DDS 与 autolink 同一次测量；Cyclone DDS 为同机随后一次。同进程峰值 RSS 上 Cyclone 低于 autolink，Fast DDS 更高。跨进程小包投递率两套 DDS 都高于 autolink。

## 结果

### 加速比

![加速比](0_summary.png)

每项两根条：橙为相对 Fast DDS，紫为相对 Cyclone DDS。1× 为持平。15 项对两者都高于 1×。4 个 client 的 action 吞吐，同进程 60× / 150×，跨进程 49× / 138×。pub/sub 1 KiB 吞吐对 Fast DDS 为 17× / 14×，对 Cyclone 只有 1.7× / 1.5×。1 MiB 延迟对 Cyclone 拉到同进程 47×。此图不含 intra-process 与 RSS。

### 延迟

![Pub/Sub 延迟](1_pubsub_latency.png)

RTT/2。实线 p50，虚线 p99。同进程 16 B 的 p50：autolink 3.1 µs，Fast DDS 10.7 µs，Cyclone 8.7 µs。1 MiB：17.5 / 178 / 827 µs。跨进程 1 MiB 的 p50：198 / 608 / 822 µs；p99：274 µs / 5.8 ms / 2.0 ms。Fast DDS 的大包尾延迟最高，Cyclone 的大包 p50 最高。

![零拷贝](6_zero_copy.png)

跨进程单向 p50，3 次重复的中位数，阴影为 min–max。`Loan` / `Publish` / `Take` 在 10.5–12.5 µs 之间基本持平，与 payload 大小无关，各档中位数的差异约 ±1 µs，属于测量抖动。protobuf SHM 随 payload 线性增长：64 B 为 12.8 µs（约 1.2×），64 KiB 为 19.9 µs（1.6×），1 MiB 为 206 µs（16×），10 MiB 为 1.48 ms（约 141×）。

### 吞吐

![Pub/Sub 吞吐](2_pubsub_throughput.png)

1 KiB 同进程：412k / 24.5k / 236k msg/s（autolink / Fast DDS / Cyclone）。跨进程：402k / 28.7k / 261k。1 MiB 同进程：32.2k / 9.4k / 11.6k。跨进程 1 MiB：8.3k / 1.6k / 235 msg/s，Cyclone 未走共享内存。同进程 1 KiB 投递率：约 100% / 20% / 36%。跨进程 1 KiB：13% / 24% / 78%；1 MiB：84% / 100% / 100%。

### Service

![Service](3_service.png)

16 B RTT 同进程：7.6 / 30 / 21 µs。跨进程：9.0 / 44 / 34 µs。1 MiB 跨进程 p99：0.75 / 12 / 2.4 ms。4 个 client 同进程：545k / 31k / 100k req/s；跨进程：454k / 27k / 76k。16 个 client 时 autolink 为 486k / 608k req/s 且 0 失败。Fast DDS 降到 8.5k / 7.1k，18 次失败。Cyclone 为 55k / 56k，失败 15 / 13 次。

### Action

![Action](4_action.png)

goal→result 同进程 p50：28 / 119 / 718 µs。跨进程：41 / 156 / 727 µs。cancel ack 同进程：18 / 192 / 1480 µs。4 个 client 吞吐：46k / 754 / 305 goals/s，跨进程 40k / 815 / 289，三方 0 失败。feedback 同进程：2.2 / 66 / 27 µs。跨进程 feedback：autolink 375 µs，Fast DDS 219 µs，Cyclone 31 µs；投递率 74% / 19% / 83%。

### 参数、冷启动、序列化、内存

![参数与内存](5_params_coldstart_serialization_memory.png)

跨进程 set：24 / 76 / 55 µs。get：24 / 55 / 46 µs。冷启动同进程：0.13 / 0.81 / 0.62 ms。跨进程：0.10 / 1.78 / 1.65 ms。64 B 序列化：protobuf 41 ns，Fast DDS CDR 1.3 µs，Cyclone CDR 3.8 µs。1 MiB：67 / 63 / 64 µs。峰值 RSS 同进程：39 / 115 / 32 MiB。跨进程 client：207 / 240 / 510 MiB；server：208 / 238 / 513 MiB。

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

ROS 2 两次都用 4 线程 `MultiThreadedExecutor`、Reentrant callback group、`ROS_DOMAIN_ID=77`、`ROS_LOCALHOST_ONLY=1`。Fast DDS 为默认 `rmw_fastrtps_cpp`。Cyclone 为 `RMW_IMPLEMENTATION=rmw_cyclonedds_cpp`，未设置 `CYCLONEDDS_URI`，未启动 iceoryx RouDi。多客户端场景独立进程，轮次之间清理 SHM。

## 复现

i9-14900K，Linux 7.0.0，未绑核。容器 `--ipc=private --shm-size=8g`。Fast DDS 用镜像自带的 `rmw_fastrtps_cpp`。Cyclone 需要另装 `ros-humble-rmw-cyclonedds-cpp`，跑完把 `ros2_*.json` 分别改名为 `fastrtps_` 或 `cyclone_`。`run_benchmark.sh` 执行 `ipcrm --all`，仅能在私有 IPC 命名空间内运行。

```bash
WS=/workspace/autonomy OUT=/tmp/bench_build \
    bash src/autonomy/autolink/benchmark/build_in_container.sh
BUILD=/tmp/bench_build \
RESULTS=$WS/src/autonomy/autolink/docs/autolink_vs_ros/data REPS=3 \
    bash src/autonomy/autolink/benchmark/run_benchmark.sh
# 零拷贝（每轮起一个 server，结果写入 data/zero_copy_r<rep>.txt）
for r in 1 2 3; do
  /tmp/bench_build/zero_copy_bench --role=server & SPID=$!; sleep 2
  /tmp/bench_build/zero_copy_bench > src/autonomy/autolink/docs/autolink_vs_ros/data/zero_copy_r$r.txt
  kill $SPID; wait $SPID 2>/dev/null
done

python3 src/autonomy/autolink/benchmark/plot_results.py \
    --data src/autonomy/autolink/docs/autolink_vs_ros/data \
    --out src/autonomy/autolink/docs/autolink_vs_ros
```

service / action 的线程模型与 ROS 2 不同；ROS 2 为默认配置。机器非独占，重复间波动约 ±10–20%。
