# Autolink WebSocket Bridge

Bridge 把 Autolink 的实时话题、连接图和交互接口提供给独立调试客户端。服务端使用 CivetWeb、nlohmann/json 和 Autolink 原生接口。连接路径为 `/`。`--protocol` 二选一：默认 `autolink` 只接受 `autolink.websocket.v1`，`foxglove` 只接受 `foxglove.websocket.v1`。`foxglove` 时，点云、图像、激光、地图、坐标、路径、位姿和 Marker 会转成 `bridge/proto` 里的 protobuf 再公告，其余话题仍按原来的编码发出。

## 启动

`autolink bridge` 与 `autolink_bridge` 链接同一个桥接实现并使用同一组参数。CMake 中可保留 `AUTOLINK_BUILD_TOOLS=ON` 并设置 `AUTOLINK_BUILD_CLI=OFF`，只启用独立 Bridge 工具，配置时无需查找 Curses。Bazel 可直接使用 `//:autolink_bridge`。两种构建方式都用宿主机的 `patch` 命令从固定版本的 CivetWeb 生成接收和发送受限的源码。默认只在 `127.0.0.1:8765` 开放话题订阅和连接图。

```bash
autolink bridge --topic-whitelist 'channel/.*'
autolink_bridge --call-service-whitelist 'example/.*' \
  --parameter-whitelist 'navigation/.*' --descriptor-set messages.pb
```

| 启动参数 | 默认 | 行为 |
|---|---|---|
| `--host` | `127.0.0.1` | 绑定地址 |
| `-p, --port` | `8765` | WebSocket 端口 |
| `--protocol` | `autolink` | 子协议二选一：`autolink` 或 `foxglove` |
| `--encoding` | `protobuf` | 出站话题编码，可选 `json`。`foxglove` 协议下已转换的话题固定为 `protobuf` |
| `--allow-raw-topics` | 关闭 | 公告并转发原生 `RawMessage` 话题，启用 `rawTopics` 能力 |
| `--allow-raw-publish` | 关闭 | 允许客户端在发布白名单内发布原始字节，启用 `clientPublishRaw` 能力 |
| `--name` | `autolink_bridge` | 客户端看到的服务名称 |
| `--topic-whitelist` | 全部业务话题 | 影响话题目录、订阅和图中的话题 |
| `--service-whitelist` | 全部服务 | 影响连接图里的服务名称 |
| `--call-service-whitelist` | 关闭 | 允许远程调用的服务 |
| `--client-topic-whitelist` | 关闭 | 允许远程客户端发布的业务话题 |
| `--parameter-whitelist` | 关闭 | 允许查询、监听或修改的 `节点名/参数名` |
| `--allow-parameter-write` | 关闭 | 启用白名单内的参数写入和删除 |
| `--descriptor-set` | 无 | 加载包含 imports 的 Protobuf `FileDescriptorSet` |
| `--asset-root` | 关闭 | 开放指定目录中的普通文件，支持 `asset://` 和 `package://`，每次读取最多 8 MiB |
| `--asset-uri-allowlist` | 根目录内全部有效 URI | 可重复配置完整匹配规则，比如 `asset://models/.*[.]urdf` |
| `--allowed-origin` | 拒绝带 Origin 的握手 | 可重复配置精确的浏览器来源，比如 `http://127.0.0.1:3000`，不含斜杠路径 |
| `--tls-certificate` | 无 | 通过 WSS 提供服务，文件含 PEM 证书链和私钥 |
| `--auth-token-file` | 无 | 文件首行存放至少 16 字符的令牌，用于握手认证 |
| `--allow-browser-token` | 关闭 | 允许浏览器通过 WSS 子协议候选项提供令牌，须同时配置证书、令牌及 Origin 白名单 |
| `--publish-time` | 关闭 | 发布 Autolink 时钟，出站话题帧采用相同时钟 |
| `--send-buffer-limit` | `10000000` | 每连接排队和正在写出的数据帧字节预算，包含帧头和队列条目 |
| `--send-timeout-ms` | `2000` | 单个出站帧的写入期限，范围 100–30000 毫秒 |
| `--prioritize-control` | 关闭 | 两条队列都有积压时，通常每发送 8 个控制帧放行一个数据帧。新订阅的数据等到对应的确认发送后才可放行 |
| `--num-threads` | `4` | CivetWeb 工作线程数，范围 1–64 |
| `--max-clients` | `0` | WebSocket 客户端上限，`0` 沿用工作线程数限制。显式值不得超过 `--num-threads` |
| `--no-connection-graph` | 未设置 | 设置后关闭连接图 |
| `--capability` | 沿用各功能开关 | 可重复。填写时只保留选择的能力，原有开关、白名单及认证要求仍生效 |

白名单可重复配置，完整名称匹配任一正则即可。非回环地址启用调用、参数、发布或资源能力时，启动要求同时配置 TLS 和令牌。限制网络可见范围可使用回环监听配合现有 SSH 隧道。允许浏览器访问时显式配置其页面来源。原生 WebSocket 客户端可以不带 `Origin`，配置令牌后仍需提供认证头。

TLS 需要目标工具链可用的 OpenSSL 开发头文件及库。CMake 使用 `-DAUTOLINK_BRIDGE_TLS=ON`，Bazel 使用 `--define=autolink_bridge_tls=true`。两个构建入口默认关闭 TLS。TLS 产物通过 `--tls-certificate` 选择 WSS 监听。使用安装在非标准目录的 OpenSSL 时，Bazel 可分别通过 `--copt=-I目录/include` 和 `--linkopt=-L目录/lib` 指定头文件及库目录。

原生客户端使用 `Authorization: Bearer …`。开启 `--allow-browser-token` 后，浏览器可提供两个子协议候选项，分别为 `autolink.websocket.v1` 和 `autolink.auth.` 加上无填充的 Base64URL 令牌。服务端只返回 `autolink.websocket.v1` 作为协商结果。浏览器路径要求握手使用 TLS 且 Origin 在白名单中。请求包含 `Authorization` 时以该头的校验结果为准。

可选能力名称为 `clientPublish`、`parameters`（读取）、`parametersSubscribe`、`parameterWrite`（写入和删除）、`services`、`connectionGraph`、`assets` 和 `time`。话题订阅和 `diagnostics` 始终开放。`--capability diagnostics` 只开放默认的数据订阅和诊断。启用显式能力列表时，原生参数 RPC 统一通过参数接口受控，通用服务目录不公告这些 RPC。

## 数据和控制路径

```mermaid
flowchart LR
    T[Autolink 拓扑] --> A[Bridge 主线程]
    A --> R[每个被订阅的话题共享一个 Reader]
    R --> Q[独立的每连接发送队列]
    A --> Q
    Q --> W[连接发送线程]
    W --> C[WebSocket 客户端]
    C --> I[WebSocket 读线程]
    I --> B[有界控制队列]
    B --> X[Autolink 控制工作线程]
    X --> N[Writer / Service / Parameter]
    X --> Q
    I --> U[有界资源队列]
    U --> Y[资源工作线程]
    Y --> F[资源目录]
    Y --> Q
```

- 主线程约每半秒对齐 Writer 快照。只有通过过滤且具备有效类型描述的业务话题才公告。同一轮发现的频道合并公告，目录未变化时新连接共享序列化后的快照。最后一个 Writer 离开后撤销公告。描述符或类型变化后重新分配频道 ID。Protobuf 模式公告按依赖排序的 `FileDescriptorSet`。JSON 模式公告由同一频道的 Protobuf 描述符生成的 JSON Schema 2020-12，描述出站 ProtoJSON 的字段名、嵌套和递归结构，以及 64 位整数和字节字段的字符串表示。
- 发现层的频道 Writer 变化，以及连接图启用时的节点、可见 Reader 和服务端变化，会唤醒主线程提前读取拓扑快照。快照仍基于发现层的完整状态。同一次主线程唤醒前的通知合并处理，500 毫秒周期扫描继续校准状态。
- 首个订阅到来时唤醒主线程创建 Reader。最后一个订阅取消或连接断开时同样唤醒主线程释放 Reader。服务端按频道索引活跃订阅，只向该频道的连接排队数据。订阅变化不会提高时钟广播频率。Protobuf 载荷在队列间共享，socket 写入在各自的发送线程中处理。JSON 模式按公告时解析的描述符转码，同名类型的不同版本可以同时出现在不同话题。客户端发布和 RPC 同样按各自公告的描述符校验载荷。
- 每个连接分别维护数据队列和控制队列。正在写出的数据帧占用预算直至写入结束。若新话题帧与正在写出的数据帧合计已超过预算，直接丢弃新话题帧。其余情况下从队头淘汰最旧的排队帧直到有空间。控制帧有独立的 32 MiB 队列预算，溢出时结束该连接。默认按入队顺序合并两条队列。开启 `--prioritize-control` 后，控制帧可越过排队中的数据帧，各队列内部仍按入队顺序发送。发送线程写完当前帧后才选择下一帧。正在写出的控制帧和 socket 缓冲单独占用内存。
- 时钟广播使用单调时钟以 200 毫秒间隔调度。开启 `--publish-time` 后，时钟帧和出站话题帧均读取 Autolink 运行时时钟。运行在 `MODE_MOCK` 时沿用运行时接收的 `/clock`，时间可保持不动或向前、向后跳转。每个连接只保留一条尚未发送的最新时钟帧，占用数据队列预算。空间不足时跳过本次时钟帧。诊断字段 `clockFramesCoalesced` 统计被较新时钟替换的帧。
- 发送话题帧时，底层在同一次连接写锁内先发送 WebSocket 帧头与订阅帧头，再直接发送共享载荷。每个订阅者仍有自己的订阅 ID 和时间戳，发送线程无需拼接整条消息。
- 发送线程写出一帧时，帧头与载荷共用从取得连接写锁起计的 `--send-timeout-ms` 期限。部分写入不会重置期限。超时或短写会中断连接并唤醒接收线程，防止后续帧接在写入不完整的帧之后。
- JSON 模式在转码前确认至少一个订阅可接收当前样本，广播时再检查一次。取消最后一个订阅、撤销频道或所有订阅暂时限频时，Reader 回调可以跳过转码。
- 新频道的 Schema 在发送队列锁外序列化。更新频道目录和向已连接客户端排入公告使用同一临界区，使同时连接的客户端能通过初始快照或后续公告发现该频道。
- 每轮服务发现中，已知服务集合相同的连接共享序列化后的服务公告。若一轮同时移除并添加服务，先发送撤销公告。
- 控制队列全局最多 64 个请求和 32 MiB，每连接最多排队 8 个请求。控制线程在有待处理请求的连接之间轮转，每次处理一个请求，同一连接内保持提交顺序。正在执行的请求会占用工作线程直至结束。等待超过 3 秒的请求在执行前返回超时。连接关闭时立即移除它排队中的请求并归还额度。每连接最多拥有 16 个发布端点。连接 ID 在同一服务器实例中不复用，旧响应无法发给新连接。
- 配置资源根目录后，`fetchAsset` 使用独立工作线程和队列，全局最多排队 16 个请求，每个连接最多 4 个。资源队列也按连接轮转并检查 3 秒排队期限。资源与其他控制请求分别保持各自的提交顺序，响应可以交错，客户端通过请求 ID 匹配。诊断字段 `pendingAssetRequests` 和 `pendingAssetBytes` 单独报告等待中的资源请求。
- 可调用服务被自动公告和撤销，服务名称及请求、响应描述符一致时沿用 ID。类型或描述符变化会分配新 ID，防止旧调用使用不匹配的类型。服务对象销毁时撤销它自己的登记，宿主继续运行时也会从服务目录与连接图移除。每代服务分别持有请求端和响应端的描述符，RPC 不会借用其他端点注册的同名类型。本机发现会随服务请求端和响应端分别发布不超过 64 KiB 的描述符，自定义服务可直接被桥接器发现。旧版节点、采用 RTPS 拓扑的节点及超过上限的描述符继续按类型名发现，需要桥接器已知该类型或通过 `--descriptor-set` 加载。每次原生调用就绪等待 100 ms，应答超时 1 s。参数批量读取允许部分结果，写入逐项返回状态，参数监听轮询现有参数服务。
- 底层读取 WebSocket 帧头后，在分配载荷缓冲区前检查长度。单帧上限为文本起始帧 256 KiB、控制帧 125 字节，其余帧 16 MiB。帧头和载荷共用 30 秒接收期限，分片消息从首个分片开始共用同一期限。后续分片或穿插的控制帧不会延长期限。尚未开始读取时沿用空闲保活。完整消息的上限为文本 256 KiB、二进制 16 MiB。接收超时或消息超限时关闭连接。
- 分片二进制请求复用组装缓冲区，在队列锁外移除协议头。入队后通过移动所有权把载荷交给控制后端，减少大消息的临时副本。
- 服务端在读取载荷前校验客户端掩码、保留位、操作码、长度编码和控制帧头。检测到这类协议错误时发送 WebSocket 关闭码 `1002`。合法的 Ping 可以穿插在分片间，且不会中断消息组装。
- 客户端发起关闭后，连接停止接收新的应用帧，发送线程回复 Close 帧。合法的关闭码和原因会原样返回，空 Close 会收到空回复。关闭码无效时回复 `1002`，原因包含无效 UTF-8 时回复 `1007`。
- 服务端停机时拒绝新握手，并由现有连接的发送线程尝试发送关闭码 `1001`。停机流程最多额外等待 250 毫秒供关闭帧发送，无需等待客户端应答。随后回收控制线程、资源线程和底层连接。
- 已完成升级的连接如果初始化失败，或在发送线程启动前遇到服务停机，由握手线程立即结束该连接并回收已分配的状态。
- 显式配置客户端上限后，满额时拒绝新握手。并发握手若同时通过检查，服务端会在创建发送线程之前再次核验额度。连接关闭并移除后释放额度。
- 消息分片顺序错误时关闭码为 `1002`，分片重组超限时为 `1009`，完整文本含无效 UTF-8 时为 `1007`。合法 UTF-8 文本中的 JSON 格式错误或 `op` 类型错误会返回 `status`，连接仍可继续处理请求。
- `asset://相对路径` 从资源根目录读取。`package://包名/相对路径` 从根目录的对应包名子目录读取，可直接用于模型中的资源引用。包名只允许 ASCII 字母、数字、下划线和连字符。两种 URI 都按原始字符串匹配白名单，并拒绝父目录、符号链接和特殊文件。信号处理仅设置退出标志，主线程停止连接和控制线程后释放 Reader 与 runtime。

## 客户端协议

启用 `rawTopics` 后，原生 `RawMessage` 话题遵循相同的话题白名单，频道公告使用 `encoding: "raw"` 和空 `schema`。订阅帧在 13 字节帧头后携带原始字节，即使服务端的其他话题使用 JSON。已知类型的 Writer 与原生 Writer 共用频道时沿用已知类型公告。此能力用于出站订阅，客户端发布编码仍由 `supportedEncodings` 声明。

初始频道目录可包含多条 `advertise`，客户端应逐条合并。公告以每条约 1 MiB 为目标，超过该目标的频道单独成帧。单个频道超出控制帧预算时记录日志并跳过。发送线程从共享快照依次读出 `serverInfo` 和初始目录，随后发送增量与响应。共享快照单独存储，增量公告与其他控制响应继续受每连接控制队列预算约束。

连接后收到 `serverInfo`，其中 `capabilities` 声明实际启用的能力，同一进程中的连接共享会话 ID。JSON 请求可以携带 `id`，响应回传它用于匹配请求。未授权、无效或过载请求返回 `status` 或操作专用失败帧。

| 请求 `op` | 主要字段 | 响应或效果 |
|---|---|---|
| `getDiagnostics` | 无 | `diagnostics`，含连接总数、当前连接的队列、发送和丢弃计数，以及控制请求的排队与错误计数 |
| `subscribe` | `subscriptions: [{id, channelId, minIntervalMs?}]` | 开始接收该频道的数据。带请求 `id` 时返回 `subscribeResult` |
| `unsubscribe` | `subscriptionIds: [id]` | 停止接收这些订阅的数据。带请求 `id` 时返回 `unsubscribeResult` |
| `subscribeConnectionGraph` / `unsubscribeConnectionGraph` | 订阅时可选 `delta: true` 和 `resync: true` | 开启或关闭 `connectionGraphUpdate`，可重新请求快照。带请求 `id` 时返回 `connectionGraphSubscription` |
| `advertise` | `channelId, topic, schemaName, encoding`，或 `channels: [{id, topic, schemaName, encoding}]` | 在当前连接创建发布端，返回 `clientAdvertiseResult` |
| `unadvertise` | `channelId` 或 `channelIds: [id]` | 释放当前连接的发布端，返回 `clientUnadvertiseResult` |
| `publish` | `channelId`，JSON 用 `value`，Protobuf 与 Raw 用 Base64 `data` | 按连接所声明的编码发布 |
| `listServices` | 可选正整数 `afterServiceId` 和 `limit` | `serviceCatalog` 按服务 ID 升序返回一页，含请求、响应描述符，有下一页时附带 `nextAfterServiceId` |
| `callService` | `service, encoding`，JSON 用 `value`，Protobuf 用 Base64 `data` | `serviceCallResponse` 或 `serviceCallFailure` |
| `getParameters` | 可选 `parameterNames: ["节点名/参数名"]` | `parameterValues`，缺省返回可访问参数，`partial` 标识部分结果 |
| `setParameters` | `parameters: [{name, value}]`，省略 `value` 或传 `null` 表示删除 | `setParametersResult`，逐项返回 `ok` |
| `subscribeParameterUpdates` / `unsubscribeParameterUpdates` | `parameterNames: ["节点名/参数名"]` | `parameterSubscriptions` 确认。订阅后接收 `parameterValues` |
| `fetchAsset` | `uri` 支持 `asset://目录/文件` 和 `package://包名/文件`，可选 `offset`、`length`、`encoding: "binary"` 和整数 `requestId` | 默认返回带 Base64 `data` 的 JSON，二进制模式返回资源帧 |

二进制资源请求使用无符号 32 位 `requestId`，允许 `0`。可识别的二进制请求即使因 URI 无效、资源不可用、功能禁用、队列满或等待超时而失败，也返回相同 ID 的资源失败帧。无法识别请求 ID 时返回 JSON `status`。

声明 `assetRanges` 时，可同时提供零基字节偏移 `offset` 和 1 到 8 MiB 的请求字节数 `length`。读取到文件末尾时返回实际可读的字节，偏移恰好在末尾时返回空数据。范围请求的 JSON 响应附带 `offset` 和 `totalSize`，二进制响应继续携带原请求 ID 和数据。

声明 `assetVersions` 时，成功的 JSON 资源响应还会返回 `version`。客户端分段读取时可将它作为后续 JSON 或二进制请求的 `ifVersion`。版本依据文件身份、大小和高精度时间戳计算。版本不匹配或读取时检测到修改，会返回资源失败，客户端可重新读取首段获取新版本。

诊断中的 `topicFramesSent` 和 `topicBytesSent` 是当前连接成功写出的累计话题帧数和负载字节数，字节数包含 13 字节订阅头。`dataDropped` 和 `dataDroppedBytes` 统计因背压丢弃的帧和相应的计费字节。`queuedDataFrames`、`queuedControlFrames` 及对应字节数统计仍在队列中的帧，`inFlightDataBytes` 表示发送线程持有的数据帧的计费字节数。

`failedFrameWrites` 是服务端所有连接的累计发送失败次数，涵盖帧写入超时、短写和其他传输错误。连接关闭后仍可从其他客户端查询这个计数。

一个连接对每个频道最多建立一个订阅，活跃订阅 ID 在该连接内唯一。重发相同的订阅 ID 和频道 ID 时，可用 `minIntervalMs` 更新该订阅的最小入队间隔。省略该字段沿用已有设置，新订阅默认不限频。批量响应的 `results` 按请求顺序逐项报告 `ok`、有效的 `subscriptionId` 和失败原因。无请求 `id` 时，仅在出错时发送 `status`。取消订阅或撤销频道时会清理尚未交给发送线程的数据帧。

具备 `subscriptionRateLimit` 能力的服务端接受 0 至 60000 毫秒的整数间隔。`0` 恢复不限频。限频按服务端单调时钟在入队前判断，间隔内的样本直接跳过，计入 `topicFramesRateLimited`。`jsonEncodesSkippedByRateLimit` 统计该连接因所有订阅者均暂时限频而在转码前跳过的样本，是前一个计数的子集。限频与队列背压独立，其他客户端及同一连接的其他订阅各自计时。

具备 `subscriptionLatestOnly` 能力时，可在订阅项中设置 `latestOnly: true`。该订阅最多保留一个尚未发送的样本。能够入队的新样本会替换该订阅的旧样本，计入 `topicFramesCoalesced`，并按新样本的入队顺序发送。发送中的样本正常完成。省略该字段时保留当前模式，新订阅默认按顺序排队。切换到最新样本模式时，会清理该订阅已有的待发送样本。

JSON 模式声明 `subscriptionProtobuf` 时，带 `protobufSchema` 的频道可在订阅项中指定 `encoding: "protobuf"`，直接接收原生字节。`protobufSchema` 是同一频道的 Base64 `FileDescriptorSet`，原有 JSON Schema 和缺省订阅保持 JSON。编码在订阅建立时确定，切换编码需先退订。只有存在可接收当前样本的 JSON 订阅时，服务端才执行 JSON 转码。

具备 `subscriptionMaxPayload` 能力时，可在订阅项中设置正整数 `maxPayloadBytes`，上限为 4294967295。该值只计算话题载荷，WebSocket 消息还包含 13 字节订阅头。服务端在发送队列前跳过超限样本，并在当前连接的 `topicFramesOversized` 中计数。省略时由发送队列预算限制，修改已建立订阅的上限需先退订。

批量创建和释放发布端按输入顺序逐项处理，每批最多 16 项，单项失败时其他有效项继续执行。`results` 列出每项的 `ok`、有效的 `channelId` 及错误原因。发布频道 ID 在创建它的连接内有效，成功释放后可复用。关闭连接会唤醒后台工作线程回收该连接的剩余发布端和参数监听。工作线程会先结束当前进行中的操作。

声明 `clientPublishRaw` 时，允许用 `encoding: "raw"` 和 `schemaName: "autolink.message.RawMessage"` 创建发布端。使用现有二进制发布帧或 JSON `publish` 的 Base64 `data` 传入字节。创建和写入前均检查已发现的读写端点，存在类型化端点时拒绝操作。启用能力列表筛选时，同时选择 `clientPublish` 和 `clientPublishRaw`。

声明 `clientPublishSchema` 能力时，发布端公告可附带 `schema` 和可选的 `schemaEncoding: "protobuf"`。`schema` 是 Base64 编码的 `FileDescriptorSet`，包含 `schemaName` 所在文件及其全部传递依赖。输入和转换后的拓扑描述各受 64 KiB 上限约束，描述符集最多 64 个文件。服务端按依赖加载描述符。对白名单内尚无已知类型定义的话题，描述符可随该发布端进入拓扑。已有原生或服务端已加载的定义时，提交的文件定义必须一致。`encoding` 仍决定发布消息使用 JSON 或 Protobuf。

参数类型支持布尔、有符号 64 位整数、双精度和字符串。超出 JavaScript 安全整数范围的值以 `type: "int64"` 和十进制字符串返回。写入 `int64` 时可使用整数或十进制字符串。双精度值返回 `type: "float64"`，负零、NaN 和无穷大使用字符串 `"-0"`、`"NaN"`、`"Infinity"`、`"-Infinity"` 表示，写入时也接受这些表示。Protobuf 参数使用 `type: "protobuf"`、`schemaName` 和 Base64 `value`。监听中收到 `value: null` 表示参数不可见或已删除。

`parameterUnset` 表示 Bridge 提供参数删除接口。删除沿用写入开关及参数白名单，通过目标节点的 `unset_parameter` 服务执行。删除已不存在的参数也视为成功。旧节点未提供该服务时，该项返回 `ok: false`，其他参数读写继续使用原有服务。

服务调用和参数操作中的原生 RPC 等待共用入队时确定的 3 秒截止时间。参数批量读取、写入或空列表订阅还受执行开始后的 2 秒上限约束。每次原生 RPC 的就绪等待和应答等待都按剩余时间缩短。读取和发现超时返回已取得的部分结果。写入逐项报告结果，等待应答超时的写入仍可能已被目标节点执行。此期限约束原生调用等待，响应序列化和网络发送另行耗时。

按名称只读取一个参数时，Bridge 优先调用目标节点的 `get_parameter`。仅提供列表服务的节点，以及单项接口未完成且仍有时间的情况，可通过 `list_parameters` 读取。批量读取只访问命中的节点，空列表查询仍枚举已发现的参数节点。

用 `parameterNames: []` 订阅时，服务端将请求执行时发现的白名单内参数加入现有监听。之后新增的参数可通过再次订阅发现。每个连接最多同时监听 64 项。订阅确认列出接受的参数，`partial: true` 表示白名单、容量或发现超时等条件阻止了完整订阅。用 `parameterNames: []` 退订时，服务端清空当前连接的所有参数监听并返回移除的名称。

参数轮询按节点轮转。某个节点只有一个被监听的参数时，优先调用单参数读取接口，并在同一轮的等待预算内回退到列表接口。多个连接监听同一参数时共享读取和 JSON 转换结果，并各自接收首次快照和后续变更。原生 RPC 暂时失败时保留上一次值。节点已离线，或接口确认参数不存在时，才发送不可见或删除的通知。

参数读取和监听接受最长 32 KiB 的 UTF-8 全名。单个参数条目最多 256 KiB，按序列化后的 JSON 大小计算，包括字段名、转义和 Base64 编码。超限条目保留 `name`，以 `value: null` 和 `error` 报告。批量读取遇到超限条目或名称时返回 `partial: true`，并继续处理其他参数，直到达到 8 MiB 的条目预算或读取时限。监听在条目状态变化时发送通知，包括值从超限恢复后。

服务端通过 `advertise`、`unadvertise` 增量维护话题目录，通过 `advertiseServices`、`unadvertiseServices` 增量维护可调用服务。新增服务每轮公告一批，单批描述符以约 1 MiB 为目标，较大的服务描述单独成批。超过 16 MiB 的单个服务描述不进入目录。`listServices` 使用同样的批大小目标，客户端将返回的 `nextAfterServiceId` 作为下一页的 `afterServiceId`，直到响应不再包含该字段。每页读取当前目录，翻页期间的变化继续通过增量公告反映。

二进制调用失败时，只要能解析两个调用标识，`serviceCallFailure` 就会携带原 `serviceId` 和 `callId`。发布失败的 `status` 会携带能解析出的 `channelId`。请求头错误、编码不支持或能力未启用均可在原连接上收到反馈。

声明 `clientPublishAck` 时，客户端可用 `0x03` 二进制发布帧，并为每次发布提供无符号 32 位请求 ID。成功返回 `publishResult` 和 `ok: true`，失败返回 `status`，两者都携带可解析的 `channelId` 和原请求 `id`。确认表示原生 Writer 已接受写入。帧头与载荷合计最多 16 MiB。

声明 `clientPublishDeadline` 时，发布请求可以通过 JSON 的 `maxQueueMs` 或 `0x04` 二进制发布帧指定 1–3000 毫秒排队期限。期限按服务端入队时的单调时钟计算，过期请求在调用 Writer 前返回带原请求 ID 的 `status`。该期限只约束服务端队列等待时间。

服务应答的原生载荷和转码后的 JSON 分别受 16 MiB 上限约束。JSON 转码使应答超过上限时，服务端返回 `serviceCallFailure`，客户端仍可继续使用同一连接。

连接图包含节点、话题发布者、订阅者和服务提供者。启用话题或服务图白名单时，节点列表只包含可见边上的节点。具备 `connectionGraphDelta` 能力时，客户端可用 `delta: true` 订阅。首帧或切换模式后的首帧带 `snapshot: true`，客户端用该帧替换本地图。增量帧带 `snapshot: false`，`nodes` 只列出新节点，关系行替换对应名称的 ID 集合。话题仍存在但一侧关系清空时，该侧会发送空 ID 列表。客户端应用 `removedNodes`、`removedTopics` 和 `removedServices` 删除已消失的项。默认订阅使用全量更新。

连接图订阅和模式切换会唤醒主线程。已有活跃图订阅时，新订阅者复用最近一次拓扑快照；从无人订阅切换为有订阅时，主线程先读取当前拓扑。周期性刷新继续发送后续变更。

声明 `connectionGraphResync` 能力时，更新包含会话内的 `revision`，增量还包含 `baseRevision`。客户端只在本地版本与基准版本一致时应用增量。需要重新同步时，可重发 `subscribeConnectionGraph`，保留所需的 `delta` 模式并设置 `resync: true`。服务端清理该连接排队中的旧图更新，确认请求后发送完整快照。

每个连接最多排队一条尚未开始发送的图更新。若此时拓扑再次变化，服务端以最新完整快照替换排队中的更新。收到 `snapshot: true` 时，客户端直接替换本地图，即使该连接已启用增量模式。已开始发送的帧正常完成，其他控制帧保留原顺序。`getDiagnostics` 的 `graphFramesCoalesced` 记录该连接合并旧图更新的次数。

声明 `connectionGraphServiceCallers` 时，快照和增量中的 `calledServices` 列出服务名和登记的调用节点 `callerIds`。提供者与调用方独立更新。增量中的空 `callerIds` 表示最后一个调用端已注销。调用关系依据拓扑登记，未发出调用的客户端也可以出现在图中。

二进制帧按小端编码。

| 方向 | 格式 |
|---|---|
| 服务端 → 客户端 | `0x01` + 4 字节订阅 ID + 8 字节时间戳（纳秒）+ 话题载荷 |
| 服务端 → 客户端 | `0x02` + 8 字节当前时钟（纳秒），仅在启用时间发布时发送 |
| 客户端 → 服务端 | `0x01` + 4 字节发布频道 ID + 话题载荷，编码由该客户端公告决定 |
| 客户端 → 服务端 | `0x02` + 4 字节服务 ID + 4 字节调用 ID + 4 字节编码名长度 + 编码名 + 请求载荷，编码为 `protobuf` 或 `json` |
| 客户端 → 服务端 | `0x03` + 4 字节发布频道 ID + 4 字节请求 ID + 话题载荷，返回带请求 ID 的发布结果 |
| 客户端 → 服务端 | `0x04` + 4 字节发布频道 ID + 4 字节请求 ID + 4 字节 `maxQueueMs` + 话题载荷，返回带请求 ID 的发布结果 |
| 服务端 → 客户端 | `0x03` + 4 字节服务 ID + 4 字节调用 ID + 4 字节编码名长度 + 编码名 + 响应载荷 |
| 服务端 → 客户端 | `0x04` + 4 字节资源请求 ID + 1 字节结果（0 成功，1 失败）+ 4 字节错误长度 + 错误文字或原始文件字节 |

当前服务范围是 Autolink 的独立实时调试入口。云端网关和 WebRTC 转码不在本服务范围。日志录制沿用 Autolink 自带的录制工具。

实时日志可订阅 `/autolink/rosout`。内置日志使用 `autolink.proto.Log`，包含 `timestamp`、`level`、`message` 和 `name`，可通过 Bridge 的 Protobuf 或 JSON 模式读取。迁移旧版 `/rosout` 订阅时，需要同时更新话题名和类型描述。新旧节点在滚动升级期间各自发布到对应话题。启用话题白名单时须纳入 `/autolink/rosout`。

## 协议冒烟

启动一个 Protobuf Writer 和 Bridge 后，用 Python 的 `websockets` 和 `protobuf` 运行：

```bash
python3 scripts/bridge_smoke.py ws://127.0.0.1:8765 channel/chatter
```

脚本检查握手的来源、路径和子协议过滤，以及描述符、话题、图和队列诊断。浏览器来源已获允许时可加 `--origin URL` 验证正向握手。可用 `--service NAME --binary-service` 检查自动公告、分片 RPC、应答解析和无效服务 ID。加上 `--expect-response JSON` 可校验返回字段和值。用 `--asset URI FILE` 检查两种资源响应和读取边界，加上 `--asset-denied URI` 可检查白名单排除的文件。使用 `--help` 查看其余选项。

### 测量实时话题

```bash
python3 scripts/bridge_smoke.py ws://127.0.0.1:8765 channel/chatter \
  --measure-seconds 10 --measure-clients 2
```

测量连接只订阅指定话题，输出每个连接的首帧等待时间、收包速率、服务端发送和丢弃计数增量，以及末次诊断的队列状态。客户端字节数包含 13 字节订阅头。服务端计数来自采样前后两次诊断，采样区间与客户端接收区间略有差异。并发连接数应与服务端工作线程容量匹配。认证和 TLS 沿用 `--token-file`、`--origin` 和 `--tls-ca`。

### 使用现有产物验收

CMake 产物中已有 `bin/autolink_bridge` 和 `bin/examples/autolink_example_bridge_fixture` 时，可以执行：

```bash
python3 scripts/bridge_smoke.py --build-dir build
```

脚本只启动现有可执行文件。它在回环地址上运行，使用唯一的测试节点和话题名，并为令牌及资源创建临时目录。测试服务的请求和响应分别来自桥接器未链接的自定义 Protobuf 文件，桥接启动时也不提供描述符集。验收覆盖 JSON 与分片二进制 RPC 返回值、参数写入后的订阅通知、原生订阅者回传的发布内容、服务在宿主仍在线时从目录和连接图撤销、宿主退出时话题撤销，以及握手和资源白名单。独立的 JSON 桥接实例还会检查两个同名类型的不同描述符各自输出正确的字段。

TLS 产物可增加 `--tls-certificate server.pem --tls-ca ca.pem`，证书须对 `127.0.0.1` 有效。脚本对 WSS 使用同样的功能用例，同时检查拒绝无令牌的握手。使用现有 Bazel 服务端产物时，可加入 `--bridge-executable bazel-bin/autolink_bridge`，测试 Writer 仍由 `--build-dir` 指定。
