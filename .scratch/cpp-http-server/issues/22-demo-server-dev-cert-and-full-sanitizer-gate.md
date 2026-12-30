# 22: 端到端示例服务（httpserver_demo）、本地证书工具与全量三段式 Sanitizer 验收

**What to build:** 装配覆盖框架全部核心能力的单可执行端到端示例服务与本地开发证书生成工具，并完整执行三段式自动化 Sanitizer 门禁验收。

**Blocked by:** 20: 挂载于 Worker Pool 的安全 StaticFileHandler, 21: 64 分片线程安全 Session 管理、安全 Cookie 与 SessionMiddleware

**Status:** ready-for-agent

- [ ] 单示例服务二进制（`nlohmann/json` 严格隔离于示例目标，核心库零依赖）完整暴露 6 组端点：纯内存 `GET /ping`、`GET /api/items/:id` + `POST /api/echo`（参数单次解码、Query 与 JSON）、挂载 `SessionMiddleware` + `CorsMiddleware` 的 `POST /api/session/login` / `GET /api/session/me` / `POST /api/session/rotate` / `POST /api/session/logout`、配置 `--static-root` 且 `workerThreads > 0` 时挂载于 **Worker Pool** 的 `GET /`（映射 `/index.html`）与 `GET /static/*filepath`、带上限保护与周期性 `isCancelled()` 检查的 `GET /api/slow?ms=N&kind=sleep|cpu`，以及 `GET /metrics`。
- [ ] 标准化 CLI 支持 `--host`、`--port`、`--io-threads`、`--worker-threads`、`--slow-mode=io|worker`、`--tls-cert`、`--tls-key`、`--tls-max-version=1.2|1.3`、`--static-root`、`--access-log=on|off`、`--log-level` 与 `--version`（打印编译期构建元信息），启用 TLS 时 Cookie `Secure` 默认自动设为 `true`（明文自动为 `false`）。
- [ ] 本地自签证书生成工具生成含 `DNS:localhost,IP:127.0.0.1` SAN 的测试证书与私钥，私钥不进入版本库。
- [ ] 在 Linux 开发容器内通过全量三段式 Sanitizer 验收门禁：`asan-ubsan` 与 `tsan` 预设在 `-Werror` 下零警告编译通过；两套构建全量 `unit` + `integration` CTest 绿灯（零自有代码抑制）；`ctest -L integration --repeat until-fail:5` 独立进程隔离复跑全部通过且关键并发/停机用例断言 `activeConnections == 0`、`outstandingWorkerTasks == 0`。
