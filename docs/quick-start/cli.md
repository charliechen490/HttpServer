# Quick Start：示例服务 CLI 模式

构建并运行内置示例服务 `httpserver_demo`，依次验证多 [Sub Loop](../learn/01-overview-and-reactor.md#main-loop-and-sub-loop)、[HTTPS](../learn/03-transport-and-tls.md#memory-bio-tls)、[Worker Pool](../learn/04-concurrency-and-shutdown.md#worker-pool-and-offload-quota) 卸载、[Session](../learn/05-session-and-observability.md#sharded-session-and-cookie) 与 [Prometheus 指标](../learn/05-session-and-observability.md#single-writer-metrics)端点。

## 步骤 1：构建 `httpserver_demo`

在 Linux 宿主机或开发容器内执行 Release 构建：

```bash
./scripts/dev-container.sh bash -lc '
  cmake --preset release &&
  cmake --build --preset release --target httpserver_demo
'
```

检查构建元数据（[`--version`](../api/cli.md#--version)）：

```bash
./scripts/dev-container.sh ./build/release/examples/httpserver_demo --version
```

## 步骤 2：启动 HTTP 示例服务

启用 2 个 [Sub Loop](../learn/01-overview-and-reactor.md#main-loop-and-sub-loop)（[`--io-threads`](../api/cli.md#--io-threads)）、2 个 [Worker Pool](../learn/04-concurrency-and-shutdown.md#worker-pool-and-offload-quota) 线程（[`--worker-threads`](../api/cli.md#--worker-threads)），并将慢接口卸载到 Worker Pool（[`--slow-mode`](../api/cli.md#--slow-mode)）：

> **文件描述符限制提示**：默认 [`ServerConfig::maxConnections`](../api/net.md#serverconfig)（`10000`）与 `reservedFds`（`64`）要求进程软限制 `ulimit -n >= 10064`。在默认 `ulimit -n` 为 `1024` 的 Linux 宿主机上，`httpserver_demo` 未显式传入 [`--max-connections`](../api/cli.md#--max-connections) 时会自动下调 `maxConnections` 并打印告警以保证开箱即用；高并发场景或正式压测前请先执行 `ulimit -n 65536`。

```bash
./scripts/dev-container.sh ./build/release/examples/httpserver_demo \
  --host=127.0.0.1 \
  --port=8080 \
  --io-threads=2 \
  --worker-threads=2 \
  --slow-mode=worker \
  --access-log=on
```

完整命令行参数见 [示例服务 CLI 选项](../api/cli.md)。

## 步骤 3：验证内置端点

```bash
# 1. 纯内存快路径
curl -sS http://127.0.0.1:8080/ping

# 2. 路径参数与 Query 解析
curl -sS 'http://127.0.0.1:8080/api/items/42?tag=cpp&tag=http'

# 3. Session 登录、读取、轮换与登出
curl -sS -c /tmp/cookies.txt -X POST http://127.0.0.1:8080/api/session/login \
  -H 'Content-Type: application/json' \
  -d '{"username":"alice","role":"admin"}'
curl -sS -b /tmp/cookies.txt http://127.0.0.1:8080/api/session/me
curl -sS -b /tmp/cookies.txt -c /tmp/cookies.txt -X POST http://127.0.0.1:8080/api/session/rotate
curl -sS -b /tmp/cookies.txt -X POST http://127.0.0.1:8080/api/session/logout

# 4. 卸载至 Worker Pool 的慢接口与 Prometheus 指标
curl -sS 'http://127.0.0.1:8080/api/slow?ms=50&kind=sleep'
curl -sS http://127.0.0.1:8080/metrics
```

## 步骤 4：一键启用本地 HTTPS（可选）

使用内置证书脚本生成自签 ECDSA P-256 证书，并通过 [`--tls-cert`](../api/cli.md#--tls-cert) 与 [`--tls-key`](../api/cli.md#--tls-key) 启动 HTTPS：

```bash
./scripts/gen-dev-cert.sh
./scripts/dev-container.sh ./build/release/examples/httpserver_demo \
  --host=127.0.0.1 \
  --port=8443 \
  --io-threads=2 \
  --tls-cert=.dev-certs/cert.pem \
  --tls-key=.dev-certs/key.pem \
  --tls-max-version=1.3
```

使用生成的自签证书验证请求：

```bash
curl --cacert .dev-certs/cert.pem https://127.0.0.1:8443/ping
```

按 `Ctrl+C`（`SIGINT`）或发送 `SIGTERM`，服务将进入 [Drain Window](../learn/04-concurrency-and-shutdown.md#drain-window-and-graceful-shutdown) 完成在途请求并退出。

## 下一步

- 了解示例服务背后的并发与协议架构：[概览与 Main/Sub Reactor 线程模型](../learn/01-overview-and-reactor.md)
- 查看全部 CLI 标志说明：[示例服务 CLI 选项](../api/cli.md)
- 在真实 Linux 裸机上跑 6 场景压测：[在真实 Linux 裸机上运行 6 场景压测](../guides/benchmarks-on-linux.md)
