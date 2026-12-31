# HttpServer 正式性能压测报告模板

> [!WARNING]
> **基线有效性声明**：正式性能基线必须采集于**真实 Linux 裸机**。严禁将 macOS Docker VM 或虚拟化容器环境测得的吞吐/延迟数字作为正式报告数据或对外宣称指标。

---

## 1. 报告元信息

| 项目 | 值 |
| --- | --- |
| 报告日期 (UTC) | `<YYYY-MM-DDTHH:MM:SSZ>` |
| 执行人 | `<name>` |
| 环境类型 | `裸机 Linux`（严禁填写 Docker/VM） |
| Git Commit SHA | `<full sha>`（dirty: `no`） |
| 构建元信息 (`--version`) | `<httpserver x.y.z \| Build: Release \| Clang ... \| Sanitizers: none \| OpenSSL 3.x.y ...>` |
| 预检结果 (`preflight.sh`) | `PASS=<N> WARN=<N> FAIL=0`（无 Sanitizer 符号） |
| 压测拓扑 | `单机 taskset 核隔离` / `双机独立压测机` |
| 结果归档目录 | `benchmarks/results/<timestamp>/`（已纳入 `.gitignore`） |

---

## 2. 宿主机规格、内核与 sysctl 快照

| 维度 | 参数 / 规格 |
| --- | --- |
| CPU 型号 / 物理核 / 逻辑核 | `<model / cores / threads>` |
| 内存总量 | `<MemTotal>` |
| 网卡速率（双机模式） | `<e.g. 10GbE / loopback>` |
| Linux 内核 (`uname -a`) | `<kernel version>` |
| `ulimit -n` | `<>= 65536>` |
| `fs.file-max` | `<value>` |
| `net.core.somaxconn` | `<>= 4096>` |
| `net.ipv4.tcp_max_syn_backlog` | `<value>` |
| `net.ipv4.ip_local_port_range` | `<low high>` |
| `net.ipv4.tcp_tw_reuse` | `<1 or 2>` |
| `kernel.perf_event_paranoid` | `<= 1` |
| OpenSSL 版本 | `<OpenSSL 3.x.y>` |
| 编译器 / CMake / Ninja | `<clang++ / cmake / ninja>` |
| `wrk` 版本 | `<wrk 4.1.0 ...>` |

---

## 3. 测试配置与测量口径说明

- **服务端通用配置**：`--access-log=off --log-level=warn`（热路径压测关闭访问日志，防止 I/O 干扰）；`Session` Cookie `Secure` 随 TLS 自动对齐。
- **核隔离方案**：
  - 单机模式：服务端绑定 `--server-cpus=<e.g. 0-3>`，`wrk` 客户端绑定 `--client-cpus=<e.g. 4-7>`，确保互不重叠。
  - 双机模式：压测机通过 `--target-url=http(s)://<host>:<port>` 发起独立流量。
- **采样窗口**：每个场景先预热 `5–10s`，再正式采样 `30s` × `3` 轮（用于稳态 RSS 平台期校验）。
- **`wrk` Coordinated Omission 测量说明**：
  - `wrk` 采用闭环（closed-loop）并发模型发送请求；当服务端出现短时停顿（如排队、GC、锁竞争或调度抖动）时，未发出的后续请求不会按固定到达率计时，因此 `wrk` 报告的 **P99 / P999 尾延迟通常会低于真实开环（open-loop）固定速率场景**。
  - 因此报告内所有延迟数据必须结合 **同 Loop 并发 `GET /ping` 尾延迟对比**、**`/metrics` 超时/503 计数增量** 以及后续按需引入的固定速率工具（如 `wrk2`）结果综合解读，不得单独脱离上下文引用单一百分位数值。

---

## 4. 六场景量化结果对比表

### 4.1 场景 1：明文 HTTP/1.1 Keep-Alive 多线程扩展（`GET /ping`，`IoLoop`）

| `ioThreads` | 线程/连接 (`-t/-c`) | QPS | P50 (us) | P90 (us) | P99 (us) | P999 (us) | 非 2xx % | CPU % | `requests_total` 增量 | `bytes_out` 增量 |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | `4 / 128` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` |
| 2 | `4 / 128` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` |
| 4 | `4 / 128` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` |

### 4.2 场景 2：HTTPS Keep-Alive TLS 1.2 vs TLS 1.3 对比（`GET /ping`）

| 协议 | QPS | 相对明文比例 | P50 (us) | P90 (us) | P99 (us) | P999 (us) | 非 2xx % | CPU % | `handshake_timeouts` 增量 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Plaintext (基线) | `<val>` | `100%` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `0` |
| TLS 1.2 (`--tls-max-version=1.2`) | `<val>` | `<val>%` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` |
| TLS 1.3 (`--tls-max-version=1.3`) | `<val>` | `<val>%` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` |

### 4.3 场景 3：HTTP/1.1 短连接高并发（`Connection: close`）

| `ioThreads` | 线程/连接 (`-t/-c`) | QPS | P50 (us) | P90 (us) | P99 (us) | P999 (us) | 非 2xx % | CPU % | `active_connections` (前/后) | `emfile_backoffs` 增量 |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- | ---: |
| 4 | `4 / 128` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<0 / 0>` | `<val>` |

### 4.4 场景 4：`IoLoop` vs `WorkerPool` 混合卸载对比（单 Sub Loop `--io-threads=1`）

> 关键观测点：同时压测慢接口 `/api/slow?ms=5&kind=sleep|cpu` 与同 Loop 快路径 `GET /ping`，量化卸载对快路径队头阻塞（Head-of-Line Blocking）的消除效果。

| 模式 | `kind` | 流类型 | QPS | P50 (us) | P90 (us) | **P99 (us)** | P999 (us) | 非 2xx % | CPU % | `rejected_503` 增量 | `worker_timeouts` 增量 |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `io` | `sleep` | `/api/slow` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `0` |
| `io` | `sleep` | 并发 `GET /ping` | `<val>` | `<val>` | `<val>` | **`<val>`** | `<val>` | `<val>` | `<val>` | `<val>` | `0` |
| `worker` | `sleep` | `/api/slow` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` |
| `worker` | `sleep` | 并发 `GET /ping` | `<val>` | `<val>` | `<val>` | **`<val>`** | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` |
| `io` | `cpu` | `/api/slow` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `0` |
| `io` | `cpu` | 并发 `GET /ping` | `<val>` | `<val>` | `<val>` | **`<val>`** | `<val>` | `<val>` | `<val>` | `<val>` | `0` |
| `worker` | `cpu` | `/api/slow` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` |
| `worker` | `cpu` | 并发 `GET /ping` | `<val>` | `<val>` | `<val>` | **`<val>`** | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` |

### 4.5 场景 5：高并发 Session 读写混合（`login` / `me` / `rotate` / `logout`）

| QPS | P50 (us) | P90 (us) | P99 (us) | P999 (us) | `401` 计数 | `503` 计数 | CPU % | `active_sessions` (前/后) | `login / me / rotate / logout` 请求数 |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- | --- |
| `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `0` | `0` | `<val>` | `<before / after>` | `<l / m / r / o>` |

### 4.6 场景 6：慢客户端背压叠加在线 `SIGTERM` 优雅停机

| 指标 | 实测值 | 验收判据 |
| --- | --- | --- |
| 退出码 (`EXIT_CODE`) | `<0>` | 必须为 `0` |
| 停机耗时 (`SHUTDOWN_MS`) | `<val ms>` | 有界且不超过 `drainTimeout` + 回收余量 |
| `SIGTERM` 前峰值 `VmRSS` | `<val kB>` | 受单连接 `4 MiB` 出站硬上限约束，无 OOM 暴涨 |
| `SIGTERM` 前活跃连接 | `<val>` | 含慢速滴流 + 慢读（每连接 `POST /api/echo` 64 KiB × 48 pipelined 压测发送队列/出站缓冲）+ 在途请求 |
| 退出后端口仍接受连接 | `0` | 必须为 `0` |
| 退出后残留 `ESTABLISHED` 连接 | `0` | 必须为 `0` |
| 在途慢请求响应 | `<HTTP 200 / 503>` | 排空窗口内完成或安全拒载 |

---

## 5. 内存稳定性评估：多轮稳态 RSS 平台期判据

> [!NOTE]
> Linux glibc `ptmalloc2` 在大块释放或线程 arena 场景下会保留部分已释放堆页以复用，因此单轮压测结束后 `VmRSS` 未必立刻跌回进程启动初值。运行时内存健康判据为：**在连续多轮（建议 `>= 3` 轮）重复压测后，稳态 `VmRSS` 趋于平台期、不再随轮次单调增长**，并与三段式 Sanitizer 门禁（`ASAN_OPTIONS=detect_leaks=1` 零泄漏）交叉印证。

| 场景 | 预热后 `VmRSS` (kB) | Round 1 `VmRSS` (kB) | Round 2 `VmRSS` (kB) | Round 3 `VmRSS` (kB) | R3 - R2 增量 | 平台期结论 |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| S1 Plaintext Keep-Alive (`io=4`) | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `PASS / INVESTIGATE` |
| S2 HTTPS TLS 1.3 | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `PASS / INVESTIGATE` |
| S3 Short-Connection | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `PASS / INVESTIGATE` |
| S5 Session Mix | `<val>` | `<val>` | `<val>` | `<val>` | `<val>` | `PASS / INVESTIGATE` |

- **ASan/LSan 交叉印证**：引用 `scripts/verify-sanitizers.sh --repeat=5` 对应 Git Commit 的零泄漏、零竞态、零 UB 验收记录：`<commit / date / PASS>`。

---

## 6. `perf` CPU 火焰图热路径分析

- 采集命令（已在 `run-benchmarks.sh --perf` 内集成）：
  ```bash
  perf record -F 99 -g -p <SERVER_PID> -o perf.data
  perf script -i perf.data | ./FlameGraph/stackcollapse-perf.pl | ./FlameGraph/flamegraph.pl > flamegraph.svg
  ```
- **Top 5 热点函数 / 调用栈**：
  1. `<symbol / self% / total%>`
  2. `<symbol / self% / total%>`
  3. `<symbol / self% / total%>`
  4. `<symbol / self% / total%>`
  5. `<symbol / self% / total%>`
- **主要观察与后续优化方向**：`<例如 EpollPoller、Buffer 压缩/拷贝、HttpParser 状态扫描、OpenSSL record 层开销等>`。

---

## 7. 附录：可复现命令清单

- 原始命令与输出归档路径：`benchmarks/results/<timestamp>/`
  - 环境快照：`env.txt`、`preflight.txt`
  - 各场景命令：`scenario_<N>_*/commands.txt`
  - 原始输出：`scenario_<N>_*/raw_round_*.txt`、`raw_slow.txt`、`raw_ping.txt`
  - 指标快照与增量：`scenario_<N>_*/metrics_before.txt`、`metrics_after.txt`、`metrics_delta.txt`
  - 资源采样：`scenario_<N>_*/resources.txt`
- 复现执行示例：
  ```bash
  # 1. 只读预检（严格模式）
  ./benchmarks/preflight.sh --binary ./build/release/examples/httpserver_demo --strict

  # 2. 单机核隔离全量 6 场景压测 + perf 采样
  ./benchmarks/run-benchmarks.sh \
    --binary ./build/release/examples/httpserver_demo \
    --scenario=all \
    --warmup=5 --duration=30 --rounds=3 \
    --threads=4 --connections=128 \
    --sc1-io-threads=1,2,4 --io-threads=4 --worker-threads=4 \
    --server-cpus=0-3 --client-cpus=4-7 \
    --perf

  # 3. 双机模式示例
  ./benchmarks/run-benchmarks.sh \
    --target-url=http://<server-ip>:8080 \
    --scenario=1,3,5 \
    --warmup=5 --duration=30 --rounds=3
  ```
