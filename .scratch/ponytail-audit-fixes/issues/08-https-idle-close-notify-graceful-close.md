# 08: HTTPS 空闲超时与排空关闭复用 beginGracefulClose 发送 close_notify

**What to build:** 独立提交完善已完成 TLS 握手的空闲 HTTPS Keep-Alive 连接在 `idleTimeout` 与 `onServerDrain` 下的关闭路径：复用带截止时间约束的 `Connection::beginGracefulClose()`，让 TLS `close_notify` 沿既有可续写出站队列（`wireOutputBuffer_` + `driveOutbound`）发出，完整覆盖内核短写（`EAGAIN` / 单轮写预算）与对端静默不回复的场景，避免严格 OpenSSL 3 客户端收到 `SSL_R_UNEXPECTED_EOF_WHILE_READING`。

**Blocked by:** None (can start immediately; keep as an independent commit)

**Status:** done

**References:**
- `src/net/connection.cpp`（`L910` `beginGracefulClose`、`L1066` `idleDeadline_`、`L1074` `onServerDrain`）
- `tests/unit/connection_test.cpp`（`TlsConnectionHarness` 与 `DrainWindowIdleInFlightAndCloseDeadlineTightening`）
- `tests/integration/https_tls_test.cpp`
- OpenSSL 3 `SSL_shutdown(3)` 文档（双向关闭与非阻塞续写语义）

## Acceptance Criteria

- [x] 对已完成握手的 TLS 空闲连接（`transport_->state().phase == TransportPhase::kOpen` 且属于加密连接或需发送协议关闭帧，可通过既有 `TransportStep` 能力判断而不重新引入 `isEncrypted()` 分支，例如 `needsClosingWireDiscard`）：在 `idleTimeout` 到期与 `onServerDrain`（尚未超过 `drainDeadline` 时）改为进入 `beginGracefulClose()`，经 `wireOutputBuffer_` 与 `driveOutbound` 发送 `close_notify`，并受 `shutdownTimeout` 与 `drainDeadline` 共同收紧约束。
- [x] 明文空闲连接在 `idleTimeout` 与 `onServerDrain` 下继续保持既有即时关闭行为（`ConnectionUnitTest.DrainWindowIdleInFlightAndCloseDeadlineTightening` 既有明文断言保持兼容，不拖长无流量明文服务停机时间）。
- [x] 在 `tests/unit/connection_test.cpp` 使用 `TlsConnectionHarness` + 虚拟时钟覆盖 TLS 1.2 与 TLS 1.3 的三类空闲关闭场景：
  - 正常对端：`idleTimeout` 与 `onServerDrain` 均先发出合法 `close_notify` 并关闭写端，对端回复 `close_notify` + EOF 后干净关闭；
  - 短写 / `EAGAIN`：`close_notify` 发送遇写阻塞或分轮预算受限时正确注册 `kEventWrite` / continuation，可写后补发完成；
  - 对端静默不回复：推进虚拟时钟至 `shutdownTimeout` 或 `drainDeadline` 时强制清理关闭，不挂死。
- [x] 在 `tests/integration/https_tls_test.cpp` 新增真实 socket 集成测试：保持一条已完成握手的空闲 HTTPS Keep-Alive 客户端连接打开，触发 `server.stop()`，断言客户端收到干净的 TLS `close_notify`（而非 `SSL_R_UNEXPECTED_EOF_WHILE_READING`）且服务在 `drainTimeout` 内正常退出、`activeConnections() == 0`。
- [x] Linux 容器内 `connection_test`、`https_tls_test`、`graceful_shutdown_test` 在 `debug`、`asan-ubsan`、`tsan` 与 `./scripts/check.sh` 全部通过。

## Comments

- 修复前，TLS 1.2 和 TLS 1.3 的空闲连接超时用例均复现了立即关闭，真实套接字排空用例复现了 OpenSSL 3 `unexpected eof while reading`。修复后这三个回归用例均通过。
- Ubuntu 24.04 容器中，连接、HTTPS 和优雅关闭相关的 57 个用例分别在 `debug`、启用 LSan 的 `asan-ubsan` 和 `tsan` 下通过。`./scripts/check.sh --require-shellcheck` 通过。
