# 指南：在真实 Linux 裸机上运行 6 场景压测

在真实 Linux 宿主机上完成只读环境预检、Release 构建防呆与 6 组高并发压测，采集可复现的原始数据并填入正式报告。

## 前置知识

- [Main Loop 与 Sub Loop](../learn/01-overview-and-reactor.md#main-loop-and-sub-loop)
- [Worker Pool、Offload Quota 与协作式取消](../learn/04-concurrency-and-shutdown.md#worker-pool-and-offload-quota)
- [单写者运行期指标与 Prometheus 输出](../learn/05-session-and-observability.md#single-writer-metrics)

## 步骤 1：构建无 Sanitizer 的 Release `httpserver_demo`

```bash
cmake --preset release
cmake --build --preset release --target httpserver_demo
./build/release/examples/httpserver_demo --version
```

确认 [`--version`](../api/cli.md#--version) 输出中 `sanitizers=none`。

## 步骤 2：运行只读裸机预检

执行 `benchmarks/preflight.sh` 检查内核参数（`ulimit -n`、`somaxconn`、`tcp_max_syn_backlog`、`ip_local_port_range`、`perf_event_paranoid`）、OpenSSL 3、工具链，并校验待测二进制不含 Sanitizer 符号：

```bash
./benchmarks/preflight.sh --binary ./build/release/examples/httpserver_demo
```

预检脚本严格只读，不修改宿主机配置：退出码 `0` 表示通过（未加 `--strict` 时告警仍返回 `0`），配合 `--strict` 时退出码 `1` 表示存在告警项，`2` 表示硬失败（如检测到 Sanitizer 符号）。

## 步骤 3：生成测试证书并执行 6 场景压测

```bash
./scripts/gen-dev-cert.sh
./benchmarks/run-benchmarks.sh \
  --binary ./build/release/examples/httpserver_demo \
  --tls-cert .dev-certs/cert.pem \
  --tls-key .dev-certs/key.pem
```

（压测脚本的 [`--tls-cert`](../api/cli.md#--tls-cert) 与 [`--tls-key`](../api/cli.md#--tls-key) 也可省略，脚本会自动生成临时测试证书。）

压测运行器依次执行预热与 30 秒采样，覆盖全部 6 组场景：

1. 明文 HTTP/1.1 Keep-Alive 多 [Sub Loop](../learn/01-overview-and-reactor.md#main-loop-and-sub-loop) 扩展性
2. HTTPS Keep-Alive（[TLS 1.2 vs TLS 1.3](../learn/03-transport-and-tls.md#memory-bio-tls) 对比，通过 [`--tls-max-version`](../api/cli.md#--tls-max-version) 切换）
3. 短连接高并发（`Connection: close`）
4. [`ExecMode::kIoLoop`](../api/router-and-middleware.md#execmode) vs [`ExecMode::kWorkerPool`](../api/router-and-middleware.md#execmode) 混合卸载对比（[`--slow-mode`](../api/cli.md#--slow-mode) 搭配同 Loop `/ping` P99 尾延迟）
5. 高并发 [Session](../learn/05-session-and-observability.md#sharded-session-and-cookie) 登录/读取/轮换/登出混合
6. 慢客户端背压叠加在线 `SIGTERM` [优雅停机](../learn/04-concurrency-and-shutdown.md#drain-window-and-graceful-shutdown)

可选参数：

- `--server-cpus <list>` / `--client-cpus <list>`：单机 `taskset` 核隔离
- `--target-url <url>`：双机压测指向远端服务端
- `--perf`：采集 `perf` 采样数据用于 CPU 火焰图分析

## 步骤 4：归档并填写正式压测报告

原始命令行、输出、`/metrics` 前后增量、CPU 利用率与多轮 `VmRSS` 采样会保存在时间戳结果目录中（已列入 `.gitignore`）。对照 [benchmarks/REPORT_TEMPLATE.md](../../benchmarks/REPORT_TEMPLATE.md) 整理数据并产出正式报告。

日常开发在容器内验证压测脚本本身时，运行快速冒烟脚本（不作为性能基线）：

```bash
./scripts/dev-container.sh ./scripts/smoke-benchmarks.sh --build
```
