# autolink vs ROS 2 — 通信方式性能对比

对比对象：**autolink**（本仓库，HYBRID：同进程 INTRA、跨进程 SHM，RTPS 在此构建中关闭）
与 **ROS 2 Humble 默认中间件**（`rmw_fastrtps_cpp` / Fast DDS 2.6，同进程走 Fast DDS 内部投递，跨进程 SHM+UDP）。
另外对 pub/sub 增加 ROS 2 的 **rclcpp intra-process**（`unique_ptr` 零拷贝）作为同进程的“上限”参考。

覆盖全部通信方式：pub/sub、service/client、action（含 feedback / cancel / 延迟结果）、parameter、冷启动、序列化、内存。

## 总览

![summary](0_summary.png)

> 条形 > 1 表示 autolink 更好，< 1 表示 ROS 2 更好（对数坐标）。

## 详细图表

| 图 | 内容 |
|----|------|
| ![](1_pubsub_latency.png) | Pub/Sub 单向延迟（ping-pong RTT/2），16 B / 1 KiB / 64 KiB / 1 MiB，p50 与 p99 |
| ![](2_pubsub_throughput.png) | Pub/Sub 无节流突发吞吐（msg/s、MiB/s、投递率） |
| ![](3_service.png) | Service RTT（p50/p99）与 1/4/16 客户端并发吞吐 |
| ![](4_action.png) | Action：接受/完成延迟、延迟结果、cancel、feedback 突发、1/2/4/8 客户端吞吐 |
| ![](5_params_coldstart_serialization_memory.png) | 参数 set/get、冷启动、序列化（protobuf vs CDR）、峰值 RSS |

原始数据（每个配置 3 次重复的 JSON 与日志）在 [`data/`](data/)，图中数值为 3 次重复的中位数。

## 方法

* 两个后端实现同一个抽象 `Driver`，场景代码完全共用（`benchmark/common/bench_common.hpp`），消息为同构的
  `Blob{seq, stamp, aux, data[]}`。
* **同进程 (`inproc`)**：driver 与 responder 在同一进程；**跨进程 (`xproc`)**：server 与 client 两个进程。
* Pub/Sub 延迟：driver 发 `ping`，responder 回 `pong`，延迟 = RTT/2；QoS 两侧均为 reliable、depth 1000。
* Pub/Sub 吞吐：driver 无节流连发，responder 侧计数（`CLOCK_MONOTONIC`，跨进程可比），
  以“最后一条到达时间 − 起始时间”计算速率，并统计投递率。
* Service：同步 1 对 1 RTT；吞吐为 N 个客户端（每客户端一个 node）闭环压测 2 s。
* Action：串行 goal→result 延迟、20 ms 作业完成→result 延迟、cancel ack / cancel→CANCELED、200 条 feedback 突发、
  N 客户端闭环 goal 吞吐。
* Parameter：`ParameterServer/Client`（autolink）对 `AsyncParametersClient`（ROS 2）。
* 冷启动：新建 node + client 到首次成功调用的耗时。
* 多客户端场景（service/action 吞吐）各自放在单独进程中运行，避免客户端累积影响后续场景；每个配置跑 3 轮，
  每个进程之间清理 SHM/IPC 状态。
* ROS 2：`MultiThreadedExecutor`（4 线程）、Reentrant callback group；`ROS_DOMAIN_ID=77` + `ROS_LOCALHOST_ONLY=1`
  隔离其它 DDS 参与者。

## 环境

* Intel i9-14900K（32 逻辑核），Linux 7.0.0，Docker 容器 `--ipc=private --shm-size=8g`（与线上 SpaceHero 栈隔离）。
* 未绑核、未调频；autolink 为本轮优化后的 Release 构建（`libautolink.so`），benchmark 使用 `-O2`。
* 复现：

```bash
# 容器内
WS=/workspace/autonomy OUT=/tmp/bench_build bash src/autonomy/autolink/benchmark/build_in_container.sh
BUILD=/tmp/bench_build RESULTS=$WS/src/autonomy/autolink/docs/autolink_vs_ros/data REPS=3 \
    bash src/autonomy/autolink/benchmark/run_benchmark.sh     # QUICK=1 REPS=1 做冒烟测试
# 宿主机（matplotlib）
python3 src/autonomy/autolink/benchmark/plot_results.py \
    --data src/autonomy/autolink/docs/autolink_vs_ros/data --out src/autonomy/autolink/docs/autolink_vs_ros
```

> `run_benchmark.sh` 会 `ipcrm --all` 清理共享内存，只能在私有 IPC 命名空间的容器里运行。

## 结论与观察

经过本轮优化后，autolink 在 **同进程 14/15 项、跨进程 14/15 项** 指标上全面领先 ROS 2 Humble（`rmw_fastrtps_cpp`），且全部 3 轮压测 **零错误、零失败请求**（`service_throughput` / `action_throughput` `failed = 0`）：

* **小消息延迟 / RPC**：
  * Pub/Sub 16 B：同进程 **4.2 µs** vs ROS 2 12.0 µs（快 **2.85×**，优于 `ros2_ipc` 的 4.9 µs）；跨进程 **6.9 µs** vs ROS 2 23.1 µs（快 **3.34×**，优化前 51.8 µs）。
  * Service RTT 16 B：同进程 **9.2 µs** vs ROS 2 29.2 µs（快 **3.16×**）；跨进程 **6.4 µs** vs ROS 2 42.8 µs（快 **6.71×**，优化前 109 µs）。
  * Parameter set/get（跨进程）：**19.0 / 19.6 µs** vs ROS 2 76.3 / 55.5 µs（快 **2.8–4.0×**）。
* **大消息（1 MiB）**：
  * Pub/Sub 1 MiB：同进程 **140 µs** vs ROS 2 189 µs（快 **1.35×**；`rclcpp intra-process` 指针零拷贝为 21.8 µs）；跨进程 **488 µs**（p99 655 µs）vs ROS 2 336 µs（但 ROS 2 p99 达 10.6 ms，尾部抖动大）。
  * Service RTT 1 MiB：同进程 **148 µs** vs ROS 2 423 µs（快 **2.86×**）；跨进程 **490 µs** vs ROS 2 902 µs（快 **1.84×**，ROS 2 p99 为 11.6 ms）。
  * Pub/Sub 1 MiB 吞吐：跨进程 autolink **2.6k msg/s（2.6 GiB/s）** 优于 ROS 2（1.7k msg/s）；同进程 autolink 因仍存在消息拷贝为 3.5k msg/s，低于 ROS 2（11.2k）与 `ros2_ipc`（52.5k）。
* **小消息突发吞吐**：1 KiB 同进程 **551k msg/s（100% 投递）** vs ROS 2 25.6k msg/s（快 **21.5×**）；跨进程 **445k msg/s** vs ROS 2 27.4k msg/s（快 **16.3×**）。
* **Service 多客户端并发**：1 / 4 / 16 客户端同进程 **178k / 589k / 620k req/s**（优化前 36k / 11k / 2.6k），跨进程 **129k / 480k / 620k req/s**（优化前 7.2k / 11k / 2.9k），均 **0 失败**；ROS 2 在 16 客户端时跌至 8.7k / 7.9k req/s 且每轮出现约 18 次超时。
* **Action**：
  * 延迟：同进程 goal→result **26.6 µs** vs ROS 2 116 µs（**4.35×**），cancel **21.5 µs** vs 221 µs（**10.3×**）；跨进程 goal→result **45.8 µs** vs 144 µs（**3.15×**），cancel **23.7 µs** vs 229 µs（**9.7×**）。
  * 吞吐：1 / 2 / 4 / 8 客户端同进程 **38k / 56k / 47k / 33k goals/s**，跨进程 **28k / 50k / 48k / 37k goals/s**，均 **0 失败**，领先 `rclcpp_action` **11.5×–60.3×**。
* **冷启动**：新建 node + client 到首次成功调用——同进程 **0.14 ms** vs ROS 2 1.51 ms（**10.8×**），跨进程 **0.10 ms** vs ROS 2 0.88 ms（**8.4×**，优化前 1000.6 ms）。
* **内存**：峰值 RSS 较优化前大幅下降（server 跨进程从 4.4 GiB 降至 **1.1 GiB**，同进程从 1.6 GiB 降至 **0.96 GiB**），仍高于 ROS 2（0.1–0.33 GiB），主要源于 autolink SHM 固定块池映射。

### 本轮关键优化

1. **SHM 通知机制 Futex 化**（`transport/shm/condition_notifier.{hpp,cpp}`）：用 Linux `futex(FUTEX_WAIT/WAKE)` + 短自适应自旋替代 50 µs 固定轮询 `sleep_for`，消除每次跨进程 SHM 通信的 ~50 µs 延迟底噪；`seqs[]` 改为 `std::atomic<uint64_t>` release/acquire。
2. **消除无对端 SHM 冗余写入与重复历史重发**（`transport/transmitter/hybrid_transmitter.hpp`、`node/writer.hpp`）：无 SHM 订阅者时跳过 SHM 写入；`Enable(attr)` 幂等化，避免重复触发 `TransmitHistoryMsg`。
3. **Service/Client 路由与冷启动重构**（`service/service.hpp`、`service/client.hpp`）：
   * `Service` 启动即通配启用 `request_receiver_`，并移除 `SendResponse` 热路径上每次调用都扫描所有 reader + `Enable` 的逻辑（此前在 16 客户端下触发 N 次异步历史重发导致吞吐崩溃与 SHM 耗尽）。
   * `Client` 侧引入进程内共享 `ClientResponseRouter<Response>`，同进程多客户端共用一个 `Receiver`，按 `spare_id` O(1) 分发响应，消除 N 倍重复反序列化与锁竞争。
4. **Action 高并发竞态修复**（`action/client_goal_handle.hpp`、`action/client.hpp`）：`SetResultCallback` 补齐已终态即刻回调；`SetResult` 提前至 `StopAndCleanup` 之前，消除高并发下 `UnknownGoalHandleError` 竞态窗口。

## 已知限制

* 不是所有差异都来自中间件设计：autolink 的 service/action 基于自有 channel，ROS 2 基于 DDS request/reply，
  二者线程模型也不同；ROS 2 使用默认配置（仅 executor 4 线程），未做调优。
* 多客户端场景中 ROS 2 service 16 客户端每轮约 18 次超时（计入 `failed`，见 JSON）；autolink 全部场景 0 失败。
* 测试机非独占（虽然 benchmark 在隔离容器中运行），未绑核，数值有 ±10–20 % 的波动（见 `data/` 里 3 次重复）。
* 峰值 RSS 在整轮运行后读取，仅用于量级对比。
