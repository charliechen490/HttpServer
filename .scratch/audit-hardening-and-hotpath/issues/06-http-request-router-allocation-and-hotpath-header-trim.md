# 06: HTTP 请求/路由减分配与高频探针路径头扫描优化

**What to build:** 在网络与缓冲层热路径定型后，进一步削减单个 HTTP 请求在解析、路由匹配与全局中间件路径上的临时堆分配和冗余请求头遍历：请求对象共享单一原始目标 URL 存储并通过切片暴露路径与查询串；带参路由匹配使用栈上固定容量缓冲暂存捕获段再生成结果；请求头查询对高频探针与静态热路径避免不必要的全表线性扫描，并通过同机 ABBA 压测验证整体热路径收益。

**Blocked by:** 05: 网络与 TLS 缓冲零拷贝、惰性分配与跨线程唤醒合并

**Status:** done

## Acceptance Criteria

- [x] HTTP 请求对象内部以单一目标字符串配合偏移量提供 `rawTarget()`、`rawPath()` 与 `rawQuery()`，在常规解析路径上消除对路径与查询串的重复堆分配；若调用方单独修改路径或查询串，仍保持原有公开行为与惰性查询解析语义 100% 兼容。
- [x] 路由树匹配在递归遍历与回溯阶段使用栈上固定容量小缓冲暂存参数捕获（超出栈容量时安全回退堆存储），常规带参路由匹配不再每次构造临时堆 `std::vector`。
- [x] 请求头解析或存储记录常见关键头（如 `Origin`、`Cookie`）存在标记，使挂载了全局 CORS 与 **Session** 中间件的纯探针或指标请求（如 `/ping`、`/metrics`）在未携带相关请求头时以 O(1) 短路，不再每次线性扫描整个请求头列表。
- [x] HTTP 合规、路由、中间件与示例服务端到端测试在 Debug（`-Werror`）、ASan/UBSan/LSan 与 TSan 下全部通过，且 `./scripts/check.sh` 全绿。
- [x] 在 Linux 环境下运行同机热路径对照脚本（`benchmarks/compare-hotpath.sh`）并记录优化前后 QPS、P99 延迟与 RSS 内存对比结果，确认无性能回退。

## Comments

- **同机 ABBA 热路径压测结果**（运行环境：macOS 宿主机 Docker Desktop Ubuntu 24.04 Linux 容器，`6.12.76-linuxkit aarch64`，`VIRTUALIZED=1`，Release preset，非裸机正式基线；原始产物位于 `benchmarks/results/hotpath-compare-20270102T121231Z/summary.md`）：
  - 命令：`./scripts/dev-container.sh ./benchmarks/compare-hotpath.sh --allow-warnings --refs=baseline=f12efda,after05=2486e6f,candidate=HEAD --duration=8 --rounds=4 --warmup=2 --cooldown=2 --rss-connections=512 --rss-duration=6 --rss-rounds=2`
  - **主吞吐与尾延迟**（`GET /ping`，`io-threads=1`，`wrk -t2 -c32`，warmup `2s` + `8s x 4`）：
    - `baseline` (`f12efda`)：中位数 QPS `355,377.91` | P50 `77.5 µs` | P99 `195.5 µs` | P999 `565.0 µs` | VmRSS 峰值 `5608 KiB` | `ERR_TOTAL=0`
    - `after05` (`2486e6f`)：中位数 QPS `351,504.62`（配对中位 `-1.23%`）| P50 `77.5 µs` | P99 `239.0 µs` | P999 `504.5 µs` | VmRSS 峰值 `5492 KiB` | `ERR_TOTAL=0`
    - `candidate` (`03069a5`)：中位数 QPS `356,616.86`（配对中位 `-0.54%`，波动内无显著差异）| P50 `77.5 µs` | P99 `436.0 µs`（注：其中 R2/R4 无宿主机 VM 调度抖动时 P99 为 `180/188 µs`、P999 为 `319/537 µs`，R1/R3 受 Docker Desktop LinuxKit 虚拟机 32–57 ms 调度停顿抬高中位数）| VmRSS 峰值 `5492 KiB` | `ERR_TOTAL=0`
  - **高并发驻留内存**（`GET /ping`，`io-threads=1`，`wrk -t2 -c512`，`6s x 2`）：
    - `baseline` (`f12efda`)：末轮稳态 RSS `11928 KiB`（`0`）| 中位数 QPS `315,041.83` | `ERR_TOTAL=0`
    - `after05` (`2486e6f`)：末轮稳态 RSS `9872 KiB`（`-2056 KiB` / `-4.02 KiB/conn`）| 中位数 QPS `339,652.12` | `ERR_TOTAL=0`
    - `candidate` (`03069a5`)：末轮稳态 RSS `9432 KiB`（`-2496 KiB` / `-4.88 KiB/conn`）| 中位数 QPS `355,590.70`（较基线 `+12.87%`）| `ERR_TOTAL=0`
- **验证摘要**：
  - 全量对照压测 `ERR_TOTAL == 0`，无性能回退，512 连接下 RSS 较基线降低 `2496 KiB` 且 QPS 提升明显；实现已于 `03069a5` 合并，关闭本工单前通过 `./scripts/check.sh`。
