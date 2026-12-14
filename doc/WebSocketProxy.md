# WebSocket 透明代理

GatewayServer 的 ProxyObj 可在同一端口接受普通 HTTP 和 HTTP/1.1 WebSocket Upgrade。每个客户端会话只选择一次上游。后端决定是否接受握手，成功后网关按顺序双向转发原始字节，不解码消息，不主动发送心跳，也不重连后端。

## 启用

在实际加载的 GatewayServer.conf 的 `<main>` 内加入以下配置并重启服务。开关默认关闭。启用后，所有匹配 HTTP 路由的标准 WebSocket 握手都会按 HTTP 站点规则处理，包括与 TUP 或 JSON 路径同名的请求。请检查对外开放的站点和路径。

```xml
<websocket>
    enable = 1
    connect_timeout = 3000
    handshake_timeout = 5000
    idle_timeout = 300
    max_connections = 10000
    max_send_buffer = 1048576
</websocket>
```

## 配置转发

客户端使用 `ws://` 连接网关。网关通过 HTTP/1.1 的 Upgrade 请求识别 WebSocket，同一条路由也能处理普通 HTTP 请求。可通过[管理平台](./operate.md#websocket-代理配置)或配置文件维护路由，同一条规则只需配置一次。

### 配置文件

在 `<main>` 下已有的 `<http_router>` 中加入以下站点。**配置文件中的 `proxy_pass` 必须以 `http://` 开头**，当前路由解析器不接受 `ws://` 或 `wss://`。

```xml
<chat>
    server_name = api.example.com
    location = /ws/
    proxy_pass = http://127.0.0.1:9001/chat/
</chat>
```

访问 `ws://api.example.com/ws/room?id=7` 时，网关把请求发到 `127.0.0.1:9001`，请求目标改写为 `/chat/room?id=7`。原始 Host、Cookie、Origin、Authorization、子协议和扩展协商头随握手传递。上游使用明文 TCP，路由仍填写 `http://`。客户端需要 WSS 时可在前置接入层终止 TLS 并转发 Upgrade。

### 路径改写

假设 `location = /ws/`，客户端请求 `/ws/room?id=7`。以下是三种前缀路由的转发结果。

| 配置文件中的 `proxy_pass` | 管理平台的后端路径栏 | 上游收到的请求目标 |
| --- | --- | --- |
| `http://127.0.0.1:9001` | 留空 | `/ws/room?id=7` |
| `http://127.0.0.1:9001/` | `/` | `/room?id=7` |
| `http://127.0.0.1:9001/chat/` | `/chat/` | `/chat/room?id=7` |

留空会保留原路径。填写路径时，网关用它替换匹配到的前缀，直接拼接剩余部分。请保留 `/chat/` 末尾的斜杠，否则会得到 `/chatroom`。正则路由应省略后端路径。

### 多节点负载均衡

先在管理平台创建名为 `chat_backend` 的 Upstream，加入 `192.168.1.100:9000` 和 `192.168.1.101:9000`，权重均设为 1。管理平台的路由选择 `upstream` 模式和该名称，后端路径填 `/chat/`。若用配置文件维护路由，对应写法为 `proxy_pass = http://chat_backend/chat/`。

首次开启功能或修改 `<websocket>` 参数后重启 GatewayServer。仅修改路由或上游节点时，可在各网关实例执行 `loadHttp`。新连接按更新后的规则选址，已建立的连接继续使用原节点。节点断开后需要客户端重新连接。

### 验证转发

用 WebSocket 客户端连接网关的实际域名和 ProxyObj 端口，例如 `ws://api.example.com:8002/ws/room?id=7`。确认握手返回 `101 Switching Protocols`，再从上游日志核对请求路径和查询串。若上游返回 404，先检查网关是否匹配到站点，再核对后端路径栏是否多填或少填了 `/`。

## 连接与限制

| 配置 | 默认值 | 作用 |
| --- | ---: | --- |
| connect_timeout | 3000 ms | 建立后端 TCP 连接的超时 |
| handshake_timeout | 5000 ms | 网关收到完整升级请求后，等待路由、上游连接和握手结果的总时限 |
| idle_timeout | 300 s | 升级后双向均无数据的回收时限，0 关闭此项 |
| max_connections | 10000 | 每个进程的会话上限，包含正在握手和等待回收的连接 |
| max_send_buffer | 1048576 字节 | 每个会话的握手前暂存上限及升级后向上游排队的缓冲上限 |

- 还需检查 Tars 适配器的连接数、端点超时和前置接入层的空闲超时。部署样例中 ProxyObj 的 timeout 为 60000 ms，可能先于网关的空闲计时生效。向客户端回写使用 Tars 的发送队列和 backpacketlimit，max_send_buffer 不约束该方向，也不代表整个连接的内存占用。
- 握手走现有全局黑名单、站点黑白名单、流控和选址。应用层鉴权由上游处理。流控按握手计数。访问日志记录握手结果，不记录消息。
- 握手头上限为 32 KiB。开启后，同端口超过 32 KiB 仍未读到头结束符的 GET 请求也会被断开。拒绝响应正文最多缓冲 1 MiB，支持 Content-Length、chunked 和连接关闭定界。
- 非法握手返回 400，容量耗尽返回 503。上游连接失败或 101 校验失败返回 502，等待握手超时返回 504。上游正常拒绝时保留其状态、头和正文。升级后任一端断开或发送积压超限时关闭隧道。

## 实现与验证

[WsProxy.cpp](../src/wsproxy/WsProxy.cpp) 使用 Tars 接收缓冲区的连接上下文保存会话。只有握手进入 ProxyImp，后续客户端数据在协议解析回调中按接收顺序入队。上游使用共享 TC_SocketAsyncCore，每个会话独占一个 TC_SocketAsync，关闭自动重连。连接上下文销毁时标记会话结束，上游事件循环每 100 ms 检查超时并释放连接。

[WsProtocol.cpp](../src/wsproxy/WsProtocol.cpp) 校验握手版本、Key 和上游 Accept，保留与 101 一起到达的首帧。TarsCpp 的 WebSocketProtocol 会在解析时直接回答 101，TC_HttpAsync 的 WebSocket 客户端会生成新的握手。因此透明代理使用底层字节接口。

本机用 TarsCpp 3.0.23 安装环境验证。构建需要带 TC_SocketAsync、TC_SHA 和连接上下文接口的 TarsCpp。旧版 SDK 需确认这些接口可用。运行[本地集成测试](../test/WebSocket/README.md)可验证同端口 HTTP、双向传输和异常路径。
