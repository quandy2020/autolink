# Foxglove Bridge

把 Autolink 拓扑上的通道桥接到 Foxglove Studio（公开线协议 `foxglove.websocket.v1`）。实现全部在 `autolink/tools/bridge/`，传输层用 civetweb + nlohmann/json，**不依赖 Foxglove SDK，也不 vendoring 其源码**。

构建需 `AUTOLINK_BUILD_TOOLS=ON`。产物：

| 二进制 | 说明 |
|---|---|
| `build/bin/autolink_bridge` | 独立入口 |
| `build/bin/autolink` | 子命令 `autolink bridge`（与独立入口等价） |

Bazel：`//:autolink_bridge`、`//:autolink_cli`。

环境变量与 CLI 相同（见 [CLI](cli.md)）：

```bash
export AUTOLINK_PATH=$PWD/autolink
export LD_LIBRARY_PATH=$PWD/build/lib:$LD_LIBRARY_PATH
export PATH=$PWD/build/bin:$PATH
```

---

## 快速上手

1. 启动业务节点（或任意 Writer），例如：

```bash
./build/bin/examples/autolink_example_talker
```

2. 另开终端启动 bridge：

```bash
autolink_bridge
# 或
autolink bridge
```

3. 打开 Foxglove Studio → **Open connection** → **Foxglove WebSocket** → URL：

```text
ws://127.0.0.1:8765
```

跨机时把 `127.0.0.1` 换成运行 bridge 的主机 IP；防火墙放行端口。

4. 在 Studio 的 Topics 面板勾选通道；bridge 会按订阅懒创建 `Reader<RawMessage>` 并转发消息。

```bash
# 自定义端口 / 编码
autolink_bridge --port 8765 --encoding protobuf
autolink bridge --host 0.0.0.0 --port 9000 --encoding json --name my_robot
```

---

## 命令行

```text
autolink_bridge [OPTIONS]
autolink bridge [OPTIONS]
```

| 选项 | 默认 | 说明 |
|---|---|---|
| `--host` | `0.0.0.0` | 监听地址 |
| `-p, --port` | `8765` | WebSocket 端口 |
| `--encoding` | `protobuf` | 载荷编码：`protobuf` 或 `json` |
| `--name` | `autolink_bridge` | Foxglove `serverInfo.name` |
| `-h, --help` | | 帮助 |

`Ctrl+C` / `SIGTERM` 优雅退出。

---

## 行为说明

### 通道发现与 advertise

- 启动时从 `ChannelManager::GetWriters` 拉取已有 Writer，并监听后续拓扑变化（`ROLE_WRITER`）。
- 每个 Writer 映射为一个 Foxglove channel：

| Foxglove 字段 | 来源 |
|---|---|
| `topic` | `channel_name` |
| `schemaName` | `message_type` |
| `encoding` | CLI `--encoding` |
| `schema` | `proto_desc` 的 base64（FileDescriptorSet） |
| `schemaEncoding` | `protobuf`（有 descriptor 时） |

- 新 Writer 出现后会向已连接客户端再发 `advertise`。

### 订阅与转发

- 客户端 `subscribe` 后，对该 topic **懒创建** `Reader<RawMessage>`；最后一个订阅取消后释放 Reader。
- 时间戳：优先 `RawMessage::timestamp`，为 0 时用 `Time::Now()`（纳秒）。
- **protobuf**：原始 protobuf 字节作为 `MESSAGE_DATA` 载荷（Studio 用 schema 解码）。
- **json**：经 `ProtobufBytesToJson` 转成 UTF-8 JSON 再发送（需类型已通过 descriptor 注册）。

### 协议范围（MVP）

已实现：`serverInfo`、`advertise` / `unadvertise`、`subscribe` / `unsubscribe`、二进制 `MESSAGE_DATA`。

未实现（客户端相关 op 会被忽略）：client publish、parameters、services、connection graph、assets、TLS。

子协议：`foxglove.websocket.v1`；WebSocket 路径：`/`。

---

## 与 Studio 联调检查清单

1. `autolink doctor` 或 `autolink channel list -v` 能看到 Writer。  
2. bridge 日志出现 `Advertised channel ...`。  
3. Studio 连接 URL 与 `--host`/`--port` 一致，协议选 **Foxglove WebSocket**。  
4. protobuf 模式下消息类型有完整 `proto_desc`（多数 Autolink Writer 会带）；缺失时 Studio 可能无法解码。  
5. json 模式解码失败时看 bridge 警告（`JSON encode failed`）。

跨机示例：

```bash
# 机器人上
autolink_bridge --host 0.0.0.0 --port 8765

# 笔记本 Foxglove Studio
# ws://192.168.x.x:8765
```

---

## 依赖与源码

| 组件 | 位置 |
|---|---|
| civetweb | `thirdparty/civetweb`（git submodule，建议 v1.16） |
| nlohmann/json | `thirdparty/json` |
| 协议 / 服务 | `autolink/tools/bridge/` |
| CLI 包装 | `autolink/tools/cli/cmd_bridge.*` |

CMake 会静态编译 civetweb（`USE_WEBSOCKET`，无 SSL）。Bazel 目标：`:civetweb`、`:foxglove_bridge`、`:autolink_bridge`。
