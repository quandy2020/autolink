# Autolink WebSocket Bridge

Bridge 把 Autolink 的话题、连接图、服务、参数和资源提供给 WebSocket 客户端。默认监听 `ws://127.0.0.1:8765/`，路径为 `/`，子协议为 `autolink.websocket.v1`。连接后先读 `serverInfo.capabilities`，只调用服务端实际开放的操作。

## 启动

`autolink bridge` 与 `autolink_bridge` 共用同一实现和同一组参数。

```bash
autolink bridge --topic-whitelist '/channel/.*'
autolink_bridge --call-service-whitelist 'example/.*' \
  --parameter-whitelist 'navigation/.*' --descriptor-set messages.pb
```

话题使用带前导 `/` 的规范名。服务匹配原生服务名，参数匹配 `节点名/参数名`。

### Autoviz

目标话题须已有 Writer。下面只开放本机连接。

```bash
autolink_bridge --topic-whitelist '/(camera|lidar|navigation)/.*'
autoviz --bridge-url ws://127.0.0.1:8765/ \
  --bridge-latest-topic /camera/image \
  --bridge-latest-topic /lidar/points
```

1. 地址取 `--bridge-url`。WSS 且要求认证时增加 `--bridge-token-file`。
2. 在远程频道列表确认话题，再打开对应面板。频道缺失时检查 Writer 是否已被发现，以及话题白名单。
3. 服务、参数和资源各自配置白名单，连通后用一项测试操作验证。

Autoviz 侧由 `RemoteBridgeClient`（`autoviz/bridge/`）实现，按 `serverInfo.capabilities` 选择操作。协议对照见 [远程 Bridge 客户端](../../../../autoviz/docs/architecture/remote-bridge.md)。Service 面板使用二进制 protobuf 调用；JSON `callService` 由同一客户端 API 提供。无 `clientPublishAck` 时发布走二进制 opcode `0x01`。

### 构建

CMake 启用 `AUTOLINK_BUILD_TOOLS` 并关闭 `AUTOLINK_BUILD_CLI` 时，只生成独立 Bridge，配置阶段不查找 Curses。Bazel 目标为 `//:autolink_bridge`。两个入口都用宿主机 `patch`，给固定版本的 CivetWeb 加上帧长度和读写期限补丁。

### Foxglove

`--protocol foxglove` 只协商 `foxglove.websocket.v1`。下表类型在公告和转发时转成仓库内的 Protobuf，且固定为 `protobuf`。其余话题保持原编码。下文按默认的 `autolink` 协议说明。

| 源类型 | 公告 schema |
|---|---|
| `tf2_msgs/TFMessage` | `foxglove.FrameTransforms` |
| `sensor_msgs/PointCloud2` | `foxglove.PointCloud` |
| `sensor_msgs/LaserScan` | `foxglove.LaserScan` |
| `sensor_msgs/Image`、`CompressedImage` | `foxglove.RawImage`、`foxglove.CompressedImage` |
| `sensor_msgs/CameraInfo` | `foxglove.CameraCalibration` |
| `sensor_msgs/NavSatFix` | `foxglove.LocationFix` |
| `map_msgs/OccupancyGrid` | `foxglove.Grid` |
| `nav_msgs/Path`、`geometry_msgs/PoseArray` | `foxglove.PosesInFrame` |
| `geometry_msgs/PoseStamped` | `foxglove.PoseInFrame` |
| `nav_msgs/Odometry` | `foxglove.Odometry` |
| `sensor_msgs/JointState` | `foxglove.JointStates` |
| `visualization_msgs/Marker`、`MarkerArray` | `foxglove.SceneUpdate` |
| `autolink.proto.Log` | `foxglove.Log` |

打包点超过 4 MiB 的 `PointCloud2` 按 `point_step` 等间隔抽稀后再编码，字段布局不变，单帧落在 16 MiB 二进制上限内。`foxglove.Odometry` 含位姿和机体速度。Foxglove 3D 面板不绘制该 schema；位姿使用同帧的 `PoseInFrame` 或 `SceneUpdate`。`/autolink/rosout` 在此协议下由 Log 面板读取。

## 配置

| 启动参数 | 默认 | 行为 |
|---|---|---|
| `--host` | `127.0.0.1` | 绑定地址 |
| `-p, --port` | `8765` | WebSocket 端口 |
| `--protocol` | `autolink` | `autolink` 或 `foxglove`，二选一 |
| `--encoding` | `protobuf` | 出站话题编码，可选 `json`。已转换的 Foxglove 话题固定为 `protobuf` |
| `--allow-raw-topics` | 关闭 | 公告并转发原生 `RawMessage`，启用 `rawTopics` |
| `--allow-raw-publish` | 关闭 | 允许在发布白名单内发布原始字节，启用 `clientPublishRaw` |
| `--name` | `autolink_bridge` | 客户端看到的服务名称 |
| `--topic-whitelist` | 全部业务话题 | 话题目录、订阅和连接图中的话题 |
| `--service-whitelist` | 全部服务 | 连接图中的服务名 |
| `--call-service-whitelist` | 关闭 | 允许远程调用的服务 |
| `--client-topic-whitelist` | 关闭 | 允许客户端发布的业务话题 |
| `--parameter-whitelist` | 关闭 | 允许访问的 `节点名/参数名` |
| `--allow-parameter-write` | 关闭 | 允许白名单内的参数写入和删除 |
| `--descriptor-set` | 无 | 含 imports 的 Protobuf `FileDescriptorSet` |
| `--asset-root` | 关闭 | 开放目录中的普通文件，支持 `asset://` 与 `package://`，单次最多 8 MiB |
| `--asset-uri-allowlist` | 根目录内全部有效 URI | 可重复。完整匹配，例如 `asset://models/.*[.]urdf` |
| `--allowed-origin` | 空 | 可重复。精确的 HTTP(S) 来源，只含协议、主机和端口 |
| `--tls-certificate` | 无 | PEM 证书链和私钥，启用 WSS |
| `--auth-token-file` | 无 | 首行至少 16 字符的令牌 |
| `--allow-browser-token` | 关闭 | 允许浏览器经 WSS 子协议提交令牌，须同时有证书、令牌和 Origin 白名单 |
| `--publish-time` | 关闭 | 发布 Autolink 时钟，出站话题帧使用同一时钟 |
| `--send-buffer-limit` | `10000000` | 每连接排队和在途数据帧的字节预算，含帧头 |
| `--send-timeout-ms` | `2000` | 单个出站帧的写入期限，100–30000 毫秒 |
| `--prioritize-control` | 关闭 | 两条队列都有积压时，约每 8 个控制帧放行 1 个数据帧。新订阅的数据须等对应确认发出 |
| `--num-threads` | `4` | CivetWeb 工作线程，1–64 |
| `--service-threads` | `2` | 服务调用线程上限，1–16，且受客户端上限约束 |
| `--max-clients` | `0` | 客户端上限。`0` 沿用工作线程数；显式值不得超过 `--num-threads` |
| `--no-connection-graph` | 未设置 | 关闭连接图 |
| `--capability` | 沿用各功能开关 | 可重复。填写后只保留所列能力；开关、白名单和认证要求仍生效 |

白名单可重复，完整名称匹配任一正则即可。`--service-whitelist` 管可见范围，`--call-service-whitelist` 管可调用范围。发布和订阅各用自己的话题白名单。

### TLS 与认证

非回环地址启用调用、参数、发布或资源时，必须同时配置 TLS 和令牌。非回环地址只开放话题和诊断时，一旦配置令牌也必须使用 TLS。回环地址可配合 SSH 隧道。

未配置令牌时，无 Origin 或 `file://` 可以连接；其他 Origin 必须与 `--allowed-origin` 精确匹配。配置令牌后，客户端提交 `Authorization: Bearer …`，此时可以省略 Origin，`file://` 同样使用该头。

浏览器令牌需要 `--allow-browser-token`、TLS，以及已允许的 HTTP(S) Origin。握手同时提供 `autolink.websocket.v1` 和 `autolink.auth.` 加无填充 Base64URL 令牌。请求已带 `Authorization` 时以该头为准。服务端回业务子协议。

TLS 需在编译时打开：CMake 使用 `-DAUTOLINK_BRIDGE_TLS=ON`，Bazel 使用 `--define=autolink_bridge_tls=true`，默认关闭。非标准 OpenSSL 目录通过 Bazel 的 `--copt=-I…` 和 `--linkopt=-L…` 指定。

### 能力

`--capability` 可选 `clientPublish`、`clientPublishRaw`、`rawTopics`、`services`、`parameters`、`parametersSubscribe`、`parameterWrite`、`connectionGraph`、`assets`、`time`、`systemInfo`、`clientCount`、`diagnostics`。话题订阅始终可用。只传 `diagnostics` 时，开放业务话题订阅和诊断。`serverInfo` 另声明细分能力，例如 `assetRanges`、`connectionGraphDelta`。

参数的读、监听、写由三个能力分开控制，并共用参数白名单；写入另需 `--allow-parameter-write`。使用显式能力列表时，通用服务目录隐藏原生参数 RPC。`systemInfo` 与 `clientCount` 以 JSON 发到 `/autolink/bridge/sysinfo` 和 `/autolink/bridge/client_count`，并受话题白名单约束。

## 数据路径

```mermaid
flowchart LR
    T[Autolink 拓扑] --> A[Bridge 主线程]
    A --> R[每个被订阅话题一个 Reader]
    R --> Q[每连接发送队列]
    A --> Q
    Q --> W[发送线程]
    W --> C[WebSocket 客户端]
    C --> I[读线程]
    I --> B[控制队列]
    B --> X[控制线程]
    B --> S[服务调用线程池]
    X --> N[Writer / Parameter]
    S --> V[Autolink Service]
    X --> Q
    S --> Q
    I --> U[资源队列]
    U --> Y[资源线程]
    Y --> F[资源目录]
    Y --> Q
```

### 发现与转发

主线程约每 500 毫秒对齐一次 Writer 快照，拓扑变化也会提前唤醒，同一次唤醒内的通知合并处理。只公告通过过滤且类型描述有效的业务话题。同一轮频道合并公告；目录未变时，新连接复用已序列化的快照。最后一个 Writer 离开后撤销频道。描述符或类型变化后重新分配频道 ID。

Protobuf 公告是按依赖排序的 `FileDescriptorSet`。JSON 公告是由同一描述符生成的 JSON Schema 2020-12，与出站 ProtoJSON 的字段名和嵌套一致；64 位整数和字节以字符串表示。首个订阅创建 Reader，最后一个订阅取消或连接断开后释放。数据只排给订阅了该频道的连接。JSON 按该频道公告时的描述符转码，因此同名类型的不同版本可以同时出现在不同话题。发布和 RPC 也按各自公告的描述符校验载荷。

可调用服务在提供端、名称或 schema 变化时重新分配 ID。本机发现的单个描述符不超过 64 KiB；旧节点、RTPS 拓扑或超限描述符可按类型名发现，必要时用 `--descriptor-set` 补齐。同一轮里服务集合相同的连接共享序列化公告；同时增删时先发撤销。

### 发送

每个连接有数据队列和控制队列。默认按入队顺序发送。`--prioritize-control` 让控制帧越过排队中的数据帧，两条队列各自保持顺序。正在写出的帧结束后才选下一帧。写出时，帧头与载荷共用从取得写锁起计的 `--send-timeout-ms`；超时或短写关闭连接。

`--publish-time` 打开后，时钟帧和话题帧都读 Autolink 时钟。`MODE_MOCK` 沿用 `/clock`，时间可以停止或跳变。时钟按 200 毫秒的单调间隔调度，每连接只保留一条尚未发送的最新时钟帧；空间不足则跳过，计入 `clockFramesCoalesced`。

JSON 与 Foxglove 转码前先看有没有可接收的订阅，广播时再看发送预算。没有可接收订阅，或所有就绪连接都放不下最小帧时，跳过转码。后一种计入 `topicTranscodesSkippedByBackpressure`。新频道的 schema 在发送锁外序列化；更新目录和向已连接客户端入队公告使用同一临界区。

### 请求

服务调用与其他控制请求分线程。不同连接的服务调用可以并发，同一连接内的控制请求保持提交顺序。`fetchAsset` 使用独立工作线程，响应可以与其他控制响应交错，用请求 ID 匹配。连接关闭时丢弃尚未执行的请求；已开始的请求结束后归还输入额度。每连接最多 16 个发布端。连接 ID 在本进程内唯一，异步响应投回原连接。

### 限额

| 范围 | 上限 | 超出后 |
|---|---|---|
| 单连接出站数据 | `--send-buffer-limit`，默认 10,000,000 字节，含排队和在途帧 | 先淘汰已排队的旧数据。新帧加上在途帧仍超预算时丢弃新帧 |
| 单连接出站控制 | 32 MiB 排队预算，在途控制帧另计 | 必须投递的帧放不下时关闭连接。连接图、参数通知和服务目录可以暂缓。过大的资源响应返回背压错误 |
| 控制与服务请求 | 32 MiB，含排队和执行中的请求。全局最多 64 条，每连接最多 8 条 | 拒绝新请求，并带回原请求标识 |
| 资源请求 | 独立的 32 MiB。全局最多 16 条，每连接最多 4 条 | 拒绝新请求，并带回原请求标识 |

`pendingControlRequests`、`pendingAssetRequests` 及对应字节数统计排队请求。`activeControlRequests`、`activeAssetRequests` 及对应字节数统计执行中的请求。

### 超时与帧校验

| 阶段 | 期限 | 结果 |
|---|---|---|
| 接收 WebSocket 消息 | 30 秒。分片从首片起共用该期限 | 关闭连接 |
| 请求进入工作线程 | 入队后最多 3 秒。发布可用 `maxQueueMs` 缩短 | 执行前返回失败 |
| 原生服务调用 | 就绪最多 100 毫秒，应答最多 1 秒，且不超过请求剩余期限 | 返回失败。已经提交的调用须按业务状态判断能否重试 |
| 写出单个 WebSocket 帧 | `--send-timeout-ms`，默认 2000 毫秒 | 超时或短写关闭连接 |

| 检查 | 限制 | 关闭码 |
|---|---|---|
| 单个数据帧 | 文本起始帧 256 KiB；二进制起始帧和后续分片 16 MiB | `1009` |
| 重组后的消息 | 文本 256 KiB，二进制 16 MiB | `1009` |
| 帧头与分片 | 客户端帧必须带掩码。控制帧不得分片，载荷最多 125 字节 | `1002` |
| 文本编码 | 完整文本必须是合法 UTF-8 | `1007` |

服务端在读取载荷前校验帧头和单帧长度。合法 Ping 可以出现在分片之间，后续分片沿用首帧期限。JSON 的格式错误或 `op` 类型错误返回 `status`，连接继续可用。

客户端发起关闭后，服务端不再接收新的应用帧，并由发送线程回复 Close。合法关闭码和原因原样返回；空 Close 得到空回复。关闭码无效时回复 `1002`，原因不是合法 UTF-8 时回复 `1007`。停机时拒绝新握手，已有连接尝试发送 `1001`，最多等待 250 毫秒，不等待客户端应答。已完成升级但初始化失败，或发送线程尚未启动就遇到停机时，由握手线程立即回收该连接。显式客户端上限已满时拒绝新握手；并发握手在创建发送线程前再次核验额度。

信号处理只设置退出标志。主线程停掉连接和控制线程后，再释放 Reader 与 runtime。

## 客户端协议

启用 `rawTopics` 后，原生 `RawMessage` 仍受话题白名单约束，公告为 `encoding: "raw"` 且 `schema` 为空。订阅帧在 13 字节头之后是原始字节，与其他话题是否使用 JSON 无关。已知类型的 Writer 与原生 Writer 同频道时，沿用已知类型。该能力只覆盖出站订阅；客户端发布编码仍由 `supportedEncodings` 决定。

### 连接与重连

1. 首帧是 `serverInfo`。按 `capabilities` 选择操作。同一服务端实例的连接共享 `sessionId`。
2. 初始目录可以有多条 `advertise`。看到目标话题即可用其 `id` 订阅，不必等后续目录。收到 `unadvertise` 后删除对应频道和订阅路由。
3. 频道 ID 由服务端分配，订阅 ID 和客户端发布频道 ID 由客户端分配。重连后按话题名匹配新公告，并建立新订阅。

公告按约 1 MiB 分帧，超过该大小的频道单独成帧。单个频道超出控制帧预算时记日志并跳过。JSON 请求可带 `id`，用于匹配正常响应和 `status`。

### 操作

| 请求 `op` | 主要字段 | 结果 |
|---|---|---|
| `getDiagnostics` | 无 | `diagnostics`：连接数、当前连接的队列与丢弃计数、控制请求的排队和错误计数 |
| `getChannelDiagnostics` | `channelId` | `channelDiagnostics`：订阅数、Reader 状态和 QoS |
| `subscribe` | `subscriptions: [{id, channelId}]`，可加 `minIntervalMs`、`latestOnly`、`maxPayloadBytes`、`encoding` | 开始接收。带请求 `id` 时返回 `subscribeResult` |
| `unsubscribe` | `subscriptionIds` | 停止接收。带请求 `id` 时返回 `unsubscribeResult` |
| `subscribeConnectionGraph` / `unsubscribeConnectionGraph` | 订阅时可加 `delta`、`resync`、`paged` | 推送或分页。带请求 `id` 时返回 `connectionGraphSubscription` |
| `advertise` | `channelId, topic, schemaName, encoding`，或 `channels` 数组 | `clientAdvertiseResult` |
| `unadvertise` | `channelId` 或 `channelIds` | `clientUnadvertiseResult` |
| `publish` | `channelId`。JSON 用 `value`，Protobuf 与 Raw 用 Base64 `data` | 按该连接声明的编码发布 |
| `listServices` | 可选 `afterServiceId`、`limit` | `serviceCatalog`，按服务 ID 升序。有下一页时带 `nextAfterServiceId` |
| `callService` | `service`，`encoding` 默认 `json`。JSON 用 `value`，Protobuf 用 Base64 `data` | `serviceCallResponse` 或 `serviceCallFailure` |
| `subscribeServiceCallEvents` / `unsubscribeServiceCallEvents` | 无 | `serviceCallEventsSubscription`，之后附带本连接的 `serviceCallEvent` |
| `getParameters` | 可选 `parameterNames` | `parameterValues`。缺省返回可访问参数，`partial` 表示不完整 |
| `setParameters` | `parameters: [{name, value}]`。省略 `value` 或传 `null` 表示删除 | `setParametersResult`，逐项 `ok` |
| `subscribeParameterUpdates` / `unsubscribeParameterUpdates` | `parameterNames` | `parameterSubscriptions`。之后接收 `parameterValues` |
| `getConnectionGraph` | `section`，可选 `limit`。续页同时传 `revision` 和 `after` | `connectionGraphPage` |
| `fetchAsset` | `uri`，可选 `offset`、`length`、`encoding: "binary"`、`requestId`、`metadataOnly` | 默认 JSON，`data` 为 Base64。二进制模式返回资源帧 |

### 订阅

频道公告里的 `channelId` 用来订阅。下例频道 ID 为 12，客户端订阅 ID 为 3。

```json
{"op":"subscribe","id":"camera-1","subscriptions":[{"id":3,"channelId":12,"latestOnly":true}]}
```

带请求 `id` 时返回 `subscribeResult`。此后二进制话题帧用订阅 ID 路由，载荷按频道公告的编码解析。一个连接对每个频道最多一个订阅，订阅 ID 在该连接内唯一。用相同的订阅 ID 和频道 ID 重发，可以更新 `minIntervalMs`；省略则沿用原设置，新订阅默认不限频。`results` 按请求顺序给出 `ok`、有效 `subscriptionId` 和失败原因。无请求 `id` 时只在出错时发 `status`。退订或频道撤销会清掉尚未交给发送线程的数据帧。

| 能力 | 订阅项 | 行为 |
|---|---|---|
| `subscriptionRateLimit` | `minIntervalMs`，0–60000 | `0` 取消限频。按服务端单调时钟在入队前判断，跳过的样本计入 `topicFramesRateLimited`。只有入队的样本才开启下一窗口 |
| `subscriptionLatestOnly` | `latestOnly: true` | 该订阅最多保留一个未发送样本。新样本替换旧样本，计入 `topicFramesCoalesced`。省略则保持当前模式 |
| `subscriptionProtobuf` | `encoding: "protobuf"` | 仅 JSON 模式、且频道带 `protobufSchema` 时可用。缺省仍是 JSON。编码在订阅建立时确定 |
| `subscriptionMaxPayload` | `maxPayloadBytes` | 正整数，最大 4294967295，只计算话题载荷，不含 13 字节头。超限样本在发送前跳过 |
| `subscriptionUpdateLimits` | 同上，重发相同 ID | 下调上限会清掉尚未发送的超限帧，计入 `topicFramesOversized`。`null` 清除上限，省略则保留 |

`jsonEncodesSkippedByRateLimit` 统计该连接因全部订阅者都处于限频窗口、因而在转码前跳过的样本。Autoviz 对 JSON 公告走原生 Protobuf 订阅；联调时优先使用服务端默认的 Protobuf 模式。

### 发布

批量创建和释放按输入顺序处理，每批最多 16 项，单项失败不影响其余有效项。`results` 给出每项的 `ok`、`channelId` 和错误原因。发布频道 ID 只在创建它的连接内有效，释放成功后可以复用。连接关闭会唤醒工作线程回收该连接剩余的发布端和参数监听；进行中的操作先结束。

`clientPublishRaw` 允许 `encoding: "raw"` 且 `schemaName: "autolink.message.RawMessage"`。载荷走二进制发布帧，或 JSON `publish` 的 Base64 `data`。已有类型化端点时拒绝创建和写入。能力列表筛选时须同时选择 `clientPublish` 与 `clientPublishRaw`。

`clientPublishSchema` 允许公告附带 `schema` 和可选的 `schemaEncoding: "protobuf"`。`schema` 是包含 `schemaName` 及其全部依赖的 Base64 `FileDescriptorSet`，输入和转换后的拓扑描述各不超过 64 KiB，最多 64 个文件。白名单内尚无类型定义的话题可以用这份描述符进入拓扑；已有定义时，提交的文件必须一致。`encoding` 仍决定消息是 JSON 还是 Protobuf。

`clientPublishAck` 使用二进制 `0x03`，每次发布带无符号 32 位请求 ID。成功返回 `publishResult`，失败返回 `status`，二者都带回 `channelId` 和原 `id`。确认表示原生 Writer 已接受写入。帧头与载荷合计最多 16 MiB。拓扑变化后会重新校验已有发布端；发现冲突时拒绝写入，冲突消失后该发布端可以继续使用。

`clientPublishDeadline` 允许 JSON `maxQueueMs` 或二进制 `0x04` 指定 1–3000 毫秒排队期限，从入队时的单调时钟起算。过期请求在调用 Writer 前返回带原请求 ID 的 `status`。该期限只约束队列等待。

### 服务

`advertiseServices` 与 `unadvertiseServices` 增量维护可调用服务。新增服务按批公告，单批描述符约 1 MiB；超过 16 MiB 的单个服务不进目录。`listServices` 使用同样的分页，把 `nextAfterServiceId` 作为下一页的 `afterServiceId`，直到响应该字段消失。翻页期间的变化仍走增量公告。

提供端变化时撤销旧 ID 并分配新 ID，即使服务名和 schema 相同。二进制调用应使用最新 ID。能解析出两个调用标识时，`serviceCallFailure` 带回原 `serviceId` 和 `callId`。提交前若发现提供端或 schema 已变，`reason` 为 `serviceChanged`；已经提交的调用仍等待应答。

`serviceCallEvents` 订阅本连接的调用事件，含 `outcome`、`queueMs`，以及已开始执行时的 `executionMs`，单位为会话单调时钟的毫秒。慢连接可能丢弃事件，次数见 `serviceCallEventsDropped`；调用结果仍由响应或失败帧报告。应答的原生载荷和转码后的 JSON 各自不超过 16 MiB。JSON 转码超限时返回 `serviceCallFailure`，连接保持可用。

### 参数

类型为布尔、有符号 64 位整数、双精度和字符串。超出 JavaScript 安全整数范围的值用 `type: "int64"` 和十进制字符串。双精度用 `type: "float64"`；负零、NaN 和无穷大写作 `"-0"`、`"NaN"`、`"Infinity"`、`"-Infinity"`。Protobuf 参数用 `type: "protobuf"`、`schemaName` 和 Base64 `value`。监听中 `value: null` 表示不可见或已删除。

`parameterUnset` 表示支持删除。删除沿用写入开关和参数白名单，调用目标节点的 `unset_parameter`。删除不存在的参数也算成功。旧节点没有该服务时，该项 `ok: false`，其他参数操作继续。

服务调用和参数操作共用入队时确定的 3 秒截止时间。批量读取、写入或空列表订阅另有执行开始后 2 秒的上限。单次原生 RPC 的就绪等待和应答等待都按剩余时间缩短。读取超时返回已取得的部分结果。写入逐项报告；等待应答超时的写入仍可能已被目标节点执行。

按名称读取单个参数时优先调用 `get_parameter`，必要时回退到 `list_parameters`。批量读取只访问命中的节点。多个节点都能解释同一个全名时，归属取最长的节点名。

`parameterNames: []` 把当时已发现的白名单参数加入监听；之后新增的参数需要再次订阅。每连接最多 64 项。`partial: true` 表示白名单、容量或发现超时使订阅不完整。用空列表退订会清空该连接的全部参数监听。

支持原生参数事件的节点在本地修改、RPC 写入或删除时发事件。Bridge 按需订阅，并用发布端标识和写入版本丢掉迟到的旧值。参数事件主题只在 Bridge 内部使用。同时保留按节点轮转的状态读取，供初始快照、旧节点和漏事件后的同步。待处理事件最多 128 条或 4 MiB，超出时丢掉最早的记录。多个连接监听同一参数时共享读取和 JSON 转换。节点离线、确认不存在或收到删除事件时，发送不可见或删除通知。

轮询在后台执行，每轮最多四个节点，总等待预算 1.1 秒，不堵住服务、发布和参数事件。只有已有客户端监听的参数事件才入队。通知按约 1 MiB 分帧，并在 32 MiB 控制预算内给大资源响应预留 8 MiB。`parameterEventsDropped` 是全局丢弃数，`parameterUpdatesDeferred` 是当前连接因发送预算未入队的通知数。

参数全名最长 1024 字节。单个条目的序列化 JSON 最多 256 KiB。超限时保留 `name`，以 `value: null` 和 `error` 报告。批量读取可能因超限、RPC 失败、8 MiB 响应预算或期限返回 `partial: true`。

### 连接图

连接图含节点、发布者、订阅者、服务提供者和调用端。启用话题或服务白名单时，节点列表只保留可见边上的节点。

`connectionGraphDelta` 允许 `delta: true`。首帧或切换模式后的首帧带 `snapshot: true`，客户端用它替换本地图。增量帧带 `snapshot: false`：`nodes` 只列新节点，关系行替换对应名称的 ID 集合；一侧清空时发送空列表。`removedNodes`、`removedTopics`、`removedServices` 删除已消失的项。默认订阅是全量更新。

`connectionGraphResync` 使更新带 `revision`，增量还带 `baseRevision`。只在本地版本与基准一致时应用增量。重发订阅并设 `resync: true` 可丢掉该连接排队中的旧图，再收一份完整快照。每个连接最多排队一条尚未发送的图更新；再次变化时用最新快照替换。`snapshot: true` 一律整图替换。`graphFramesCoalesced` 统计合并次数。控制队列暂时放不下快照时记 `graphFramesDeferred`，`graphRetryBytes` 是等待的发送空间。

`connectionGraphPages` 允许 `paged: true`，之后用 `getConnectionGraph` 主动读取，适合超过单帧的图。`section` 取 `nodes`、`publishedTopics`、`subscribedTopics`、`advertisedServices` 或 `calledServices`。节点行是 `[节点名]`，关系行是 `[话题或服务名, 节点名]`。每页最多 512 行、约 1 MiB。把 `nextAfter` 原样作为下一页的 `after`。跨页沿用首次的 `revision`；中途拓扑变化时返回错误，客户端重新读各分区。从没有订阅者恢复采集时，首个请求可能还没有快照，可重试。

`connectionGraphServiceCallers` 使 `calledServices` 带调用节点 `callerIds`。提供端和调用端独立更新。空 `callerIds` 表示最后一个调用端已注销。登记关系不要求已经发出过调用。

### 资源

| URI | 位置 |
|---|---|
| `asset://相对路径` | 资源根目录下的相对路径 |
| `package://包名/相对路径` | 资源根目录下该包名的子目录 |

包名只允许 ASCII 字母、数字、下划线和连字符。两种 URI 都按原始字符串匹配白名单，并拒绝父目录、符号链接和特殊文件。

二进制请求使用无符号 32 位 `requestId`，可以为 `0`。能识别的失败也返回同一 ID 的失败帧；识别不出 ID 时返回 JSON `status`。

`assetRanges` 允许同时给出零基 `offset` 和 1 至 8 MiB 的 `length`。读到文件尾时返回实际字节，偏移恰在末尾时返回空数据。JSON 响应附带 `offset` 和 `totalSize`。`assetVersions` 在成功的 JSON 响应中给出 `version`，后续分段可把它作为 `ifVersion`。版本依据文件身份、大小和时间戳；不匹配或读取中发现修改则失败，客户端重新读首段。`assetMetadata` 的 `metadataOnly: true` 只返回 `totalSize` 和 `version`。`assetResponseBackpressure` 在读取和入队前检查发送预算，不足时带回原请求标识；次数见 `assetResponsesBackpressured`。

### 二进制帧

多字节整数按小端。不同方向的帧可以复用操作码。

| 方向 | 格式 |
|---|---|
| 服务端 → 客户端 | `0x01` + 4 字节订阅 ID + 8 字节时间戳（纳秒）+ 话题载荷 |
| 服务端 → 客户端 | `0x02` + 8 字节时钟（纳秒），仅启用时间发布时发送 |
| 客户端 → 服务端 | `0x01` + 4 字节发布频道 ID + 载荷，编码由该客户端公告决定 |
| 客户端 → 服务端 | `0x02` + 4 字节服务 ID + 4 字节调用 ID + 4 字节编码名长度 + 编码名 + 请求载荷 |
| 客户端 → 服务端 | `0x03` + 4 字节发布频道 ID + 4 字节请求 ID + 载荷 |
| 客户端 → 服务端 | `0x04` + 4 字节发布频道 ID + 4 字节请求 ID + 4 字节 `maxQueueMs` + 载荷 |
| 服务端 → 客户端 | `0x03` + 4 字节服务 ID + 4 字节调用 ID + 4 字节编码名长度 + 编码名 + 响应载荷 |
| 服务端 → 客户端 | `0x04` + 4 字节资源请求 ID + 1 字节结果（0 成功，1 失败）+ 4 字节错误长度 + 错误文字或文件字节 |

## 诊断

| 现象 | 检查 |
|---|---|
| 握手失败 | 路径、子协议、证书、令牌、Origin |
| 已公告但无数据 | `getChannelDiagnostics` 中 Reader 是否为 `active`，再看订阅结果和 QoS |
| 重连后频道 ID 变化 | 以新的 `advertise` 为准，按话题名重新订阅 |
| 高频丢帧 | `topicFramesRateLimited` 限频，`topicFramesOversized` 超限，`topicFramesCoalesced` 合并，`dataDropped` 背压 |
| 控制响应慢 | `pendingControlRequests`、`activeControlRequests`、`queuedControlBytes`。服务调用可看 `serviceCallEvent` |
| 连接断开 | 从其他连接看 `failedFrameWrites` 是否增加，并核对发送队列和写入期限 |
| 连接图或参数滞后 | `graphFramesDeferred`、`graphRetryBytes`、`parameterUpdatesDeferred`、`parameterEventsDropped` |

`topicFramesSent` 与 `topicBytesSent` 是当前连接成功写出的话题帧和字节，字节含 13 字节订阅头。`dataDropped` 与 `dataDroppedBytes` 是背压丢弃。`queuedDataFrames`、`queuedControlFrames` 及对应字节是仍在队列中的帧。`inFlightDataBytes` 与 `inFlightControlBytes` 是正在写出的帧。`failedFrameWrites` 是全部连接的累计发送失败，含超时、短写和其他传输错误，连接关闭后仍可从其他客户端查询。

## 范围与日志

本工具是 Autolink 的 WebSocket 调试入口。云端网关和 WebRTC 转码不属于这里。录制使用 Autolink 自带的录制工具。

实时日志订阅 `/autolink/rosout`，类型为 `autolink.proto.Log`，字段为 `timestamp`、`level`、`message`、`name`。从旧的 `/rosout` 迁移时同时改话题名和类型。启用话题白名单时纳入 `/autolink/rosout`。

## 验收

脚本依赖 `websockets` 和 `protobuf`。

```bash
python3 -c 'import websockets, google.protobuf'
python3 scripts/bridge_smoke.py ws://127.0.0.1:8765/ /channel/chatter
```

前一条确认依赖，后一条对已运行的 Bridge 和已公告话题做握手、频道、订阅、连接图和队列诊断。

| 附加检查 | 参数 |
|---|---|
| Origin 与认证 | `--origin URL`、`--token-file FILE`，自有 CA 时加 `--tls-ca FILE` |
| 服务应答 | `--service NAME --binary-service`，可加 `--request JSON`、`--expect-response JSON` |
| 资源字节 | `--asset URI FILE`，排除项用 `--asset-denied URI` |
| 实时话题 | `--measure-seconds 10 --measure-clients 2` |

测量只订阅指定话题，输出每连接的首帧等待、收包速率、服务端发送和丢弃增量，以及末次队列诊断。客户端字节含 13 字节头。服务端计数取采样前后两次诊断，区间与客户端接收略有差异。并发连接数应与工作线程容量匹配。

同一源码版本的 `bin/autolink_bridge` 和 `bin/examples/autolink_example_bridge_fixture` 可用：

```bash
python3 scripts/bridge_smoke.py --build-dir build
```

脚本在回环地址启动这两个程序，使用独立的节点名、话题、令牌和资源目录。测试服务自带描述符，启动 Bridge 时不提供描述符集，以检查发现是否完整。覆盖握手与传输、订阅和 schema、服务与参数、连接图和资源。通过时打印 `Autolink bridge smoke passed`。

WSS 增加 `--tls-certificate server.pem --tls-ca ca.pem`，证书须对 `127.0.0.1` 有效，并检查无令牌握手被拒绝。已有 Bazel 服务端时用 `--bridge-executable bazel-bin/autolink_bridge`，Writer 仍来自 `--build-dir`。
