# 02: 启动期 Fail-Fast 配置校验、TLS 加密私钥非阻塞拒绝与 TCP_NODELAY

**What to build:** 补齐服务启动期的快速失败防护与传输层低延迟默认配置：加载 TLS 私钥时禁用 OpenSSL 交互式终端口令提示，使加密 PEM 私钥立即报错返回而不阻塞启动线程；对 **Main Loop** 接收的新 **Connection** 启用 `TCP_NODELAY`，消除 HTTPS 优雅关闭 `close_notify`、`100 Continue` 与连续小包写出下的约 40ms Nagle + Delayed ACK 尾延迟毛刺；启动期配置校验拒绝非正监听队列长度与全部负数超时参数。

**Blocked by:** None (can start immediately)

**Status:** done

## Acceptance Criteria

- [x] TLS 上下文初始化在加载 PEM 私钥前安装非交互空口令回调，传入带口令保护的加密私钥文件时立即返回失败并填充明确错误信息，绝不阻塞等待 `/dev/tty` 输入。
- [x] 所有新接收的客户端 **Connection** 套接字启用 `TCP_NODELAY`，确保短连接、TLS 握手/关闭告警及 `100 Continue` 等多段小包写出不触发 Nagle 延迟合并。
- [x] 启动期配置校验对 `listenBacklog <= 0` 以及任意负数超时配置（`drainTimeout`、`handshakeTimeout`、`headerTimeout`、`bodyTimeout`、`idleTimeout`、`shutdownTimeout`、`writeStallTimeout`）执行 Fail-Fast 拒绝并返回明确错误原因。
- [x] 新增单元/集成测试：使用临时生成的加密 PEM 私钥验证启动非阻塞失败、验证客户端连接套接字已开启 `TCP_NODELAY`、验证非法 `listenBacklog` 与负数超时在启动阶段被拒绝。
- [x] 同步核对网络/TLS 公开参考文档与实现一致，Linux 容器内通过 Debug（`-Werror`）、ASan/UBSan/LSan、TSan 及 `./scripts/check.sh`。

## Comments

- **实现摘要**：
  - `src/transport/tls_context.cpp`：在 `SSL_CTX_use_PrivateKey_file` 前安装非交互空口令回调（`noPassphraseCallback`），并利用调用期栈上标记区分加密私钥被拒与其他加载错误（调用返回后立即重置 userdata 为 `nullptr`），确保加密 PEM 私钥立即返回明确错误而不阻塞 `/dev/tty`。
  - `src/net/socket_ops.cpp`：`acceptNonBlocking` 在接收客户端连接后立即 best-effort 启用 `TCP_NODELAY`。
  - `src/net/server.cpp`：`Server::validateConfig` 新增 `listenBacklog <= 0` 与 7 项超时配置（`drainTimeout`、`handshakeTimeout`、`headerTimeout`、`bodyTimeout`、`idleTimeout`、`shutdownTimeout`、`writeStallTimeout`）负数校验并输出包含字段名的错误原因；保持 `0ms` 禁用/立即语义不变。
  - 同步更新 `docs/api/net.md`、`docs/api/transport.md`、`docs/learn/03-transport-and-tls.md` 与 `docs/INDEX.md`。
- **验证结果**：
  - `./scripts/check.sh --require-shellcheck`（容器内）：全部 6 项静态检查与 5 项文档检查（19 页 / 111 项 Reference）全部通过。
  - Debug（`-Werror`）：`220/220` 全部通过。
  - `asan-ubsan`（`detect_leaks=1` + UBSan）：全量 `220/220` 及 TLS/Reactor/Server/SocketOps `27/27` `--repeat until-fail:3` 全部通过。
  - `tsan`（`halt_on_error=1`）：全量 `220/220` 及 TLS/Reactor/Server/SocketOps `27/27` `--repeat until-fail:3` 全部通过。
