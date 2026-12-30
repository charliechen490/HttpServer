# 23: 真实 Linux 裸机预检、6 场景可复现压测套件与报告模板

**What to build:** 交付面向真实 Linux 裸机的只读环境预检工具、覆盖 6 组核心场景的可复现压测自动化套件以及正式压测报告模板，用于采集并沉淀可复核的量化性能结果。

**Blocked by:** 22: 端到端示例服务（httpserver_demo）、本地证书工具与全量三段式 Sanitizer 验收

**Status:** done

- [x] 只读裸机预检工具检查内核/CPU/内存、`ulimit -n >= 65536`、`file-max`、TCP 内核参数（`somaxconn >= 4096`、`tcp_max_syn_backlog`、`ip_local_port_range`、`tcp_tw_reuse`）、`perf_event_paranoid`、OpenSSL `>= 3.0` 与编译/压测工具链，并结合 `--version` 与符号检查防呆待测二进制不含 Sanitizer 符号；仅输出状态与修复建议，绝不静默修改宿主机参数。
- [x] 压测套件包含 `wrk` Lua 负载脚本以及慢客户端背压与在线 `SIGTERM` 脚本，覆盖全部 6 组场景：明文 HTTP/1.1 Keep-Alive 多线程扩展、HTTPS Keep-Alive TLS 1.2 vs TLS 1.3 对比、短连接高并发、`IoLoop` vs `WorkerPool` 混合卸载对比（区分 `sleep` 与 `cpu` 并同步记录同 Loop 并发 `GET /ping` P99 尾延迟）、高并发 **Session** 读写混合，以及慢客户端背压叠加在线 `SIGTERM` 优雅停机。
- [x] 一键压测运行器串联只读预检与 Release 防呆校验 → 预热（`5–10s`）→ 正式采样（`30s`），支持单机 `taskset` 核隔离与双机目标 URL 参数化，将每个场景实际执行的完整服务端 CLI 与压测命令、原始输出、`/metrics` 前后增量、CPU 利用率及多轮稳态 RSS 采样归档至忽略入库的时间戳结果目录。
- [x] 正式压测报告模板固化宿主机规格/内核/sysctl/Git 提交/构建元信息、6 场景对比表、`wrk` coordinated omission 测量说明、结合 glibc `ptmalloc2` 的多轮稳态 RSS 平台期判据（与 ASan/LSan 零泄漏交叉印证）以及热路径 `perf` CPU 火焰图分析章节。

## Comments

- 已交付 `benchmarks/preflight.sh`（严格只读、退出码区分 `0` 通过 / `1` strict 警告 / `2` 硬失败如 Sanitizer 构建或符号）、`benchmarks/scripts/`（`keepalive_ping.lua`、`short_conn.lua`、`slow_mixed.lua`、`session_mix.lua`、`slow_client_and_sigterm.sh`）、`benchmarks/run-benchmarks.sh`（支持单机 `taskset`、双机 `--target-url`、可选 `--perf`、容器/VM 非基线告警、归档命令/原始输出/`/metrics` 增量/CPU %/多轮 `VmRSS`）与 `benchmarks/REPORT_TEMPLATE.md`。
- 在 Ubuntu 24.04 开发容器内完成端到端冒烟验证（未保留或入库任何容器数据）：`bash -n` 全部通过；`preflight.sh` 在 `release` 二进制返回 `0`（元数据与符号表干净），在 `asan-ubsan` 二进制返回 `2` 且 `run-benchmarks.sh --allow-warnings` 仍硬中止；6 场景全量短时长冒烟全部 `PASS`（其中场景 5 `session_mix.lua` 完成 `login`/`me`/`rotate`/`logout` 全生命周期且 `401=0`、`503=0`；场景 6 在线 `SIGTERM` 退出码 `0`、耗时有界且零残留连接）。
