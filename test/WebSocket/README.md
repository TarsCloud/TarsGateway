# WebSocket 代理测试

## GatewayServer 端到端测试

在项目根目录用已安装的 TarsCpp 编译网关并运行测试。使用新的构建目录可避免沿用旧的 TARS_SSL 缓存。

```sh
cmake -S . -B build-ws
cmake --build build-ws --target GatewayServer -j 4
python3 test/WebSocket/gateway.py build-ws/bin/GatewayServer
```

测试使用 Python 3 标准库启动本地模拟上游和真实网关，监听临时回环端口，加载临时配置文件中的路由。无需注册中心和 MySQL 服务。无数据库时网关可能记录数据库连接错误。测试分别关闭和开启 WebSocket，覆盖普通 HTTP、握手分段、路径改写、凭证透传、合并首帧、原始字节双向转发、断开、拒绝响应、超时、连接隔离和容量回收。

## 独立的 Tars 接入验证

在项目根目录执行。以下命令适用于本机 macOS 安装的 TarsCpp 和静态 OpenSSL 库。

```sh
prefix=/usr/local/tars/cpp
out=$(mktemp -d)
clang++ -std=c++11 -Wno-deprecated -I"$prefix/include" test/WebSocket/Probe.cpp \
  -L"$prefix/lib" -ltarsservant -ltarsutil "$prefix/thirdparty/lib/libssl.a" \
  "$prefix/thirdparty/lib/libcrypto.a" -liconv -lpthread -ldl -o "$out/probe" &&
python3 test/WebSocket/probe.py "$out/probe"
```

测试启动单线程 Tars 服务，监听本机临时端口。使用固定握手样例，检查分段发送握手、同端口另一条 HTTP 连接、原始字节回显、复用握手 Current 和断开回调。回显包含客户端掩码和任意字节，只用于检查传输完整性，不能作为 WebSocket 服务端使用。
