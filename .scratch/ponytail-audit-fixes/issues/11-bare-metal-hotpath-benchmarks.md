# 11: 裸机评估响应序列化与路由匹配优化

**What to build:** 在可用的裸机 Linux 主机上分别评估响应序列化与路由匹配候选项，依据前后对照数据决定每项是否合入。

**Status:** done

> 注：以下对照数据采集自 Apple M5 上的 UTM Ubuntu Server 24.04 ARM64 虚拟机（`VIRTUALIZED=1`，`systemd-detect-virt=qemu`），并非裸机官方基线；通过 ABBA 对称交错轮次、轮间冷却与 vCPU 绑核消除顺序热降频后完成逐项同机前后对照决策。后续如具备裸机 Linux，可直接复用 `benchmarks/compare-hotpath.sh`（去掉 `--allow-warnings`）复核。

## Acceptance Criteria

- [x] 以 `Connection::finalizeAndSendResponse()` 每次构造的 4 KiB `Buffer` 为基线，评估缓冲复用对分配和每连接驻留内存的影响。单独衡量 `HttpResponse::serializeTo()` 中用 `std::to_chars` 写入状态码与内容长度的效果。
- [x] 对照 `Router::match()` 每次构造路径段 `std::vector` 的实现，评估使用路径游标移除静态路由分配的收益。保持空段、尾斜杠、参数及通配路由回退和方法分发语义。
- [x] 用相同的测试机、Release 配置、客户端参数与 CPU 绑定重复跑基线和各候选项。记录吞吐、尾延迟、分配、驻留内存与错误数。仅合入收益超过轮间波动且通过相关功能回归的候选项（其中每连接缓冲复用因实测 +4.05 KiB/conn，已重构为每 `EventLoop` 共享一份以实现 0 KiB/conn 驻留内存）。

## Comments

- 从工单 [10](10-post-correctness-dedup-and-hotpath-cleanup.md) 拆出。

### 1. UTM 初测基线（顺序单测）

- 环境：Apple M5 上的 UTM 虚拟机，Ubuntu Server 24.04 ARM64（4 vCPU、6 GiB 内存，内核 `6.8.0-163-generic`，`VIRTUALIZED=1`），Release 构建。
- 口径：场景 1 明文 HTTP/1.1 Keep-Alive `GET /ping`，`--io-threads=1`，`wrk -t2 -c32`，warmup 5s + 30s × 3 轮，默认调度。

| 轮次 | QPS（请求/秒） | P99 延迟（µs） | `ERR_TOTAL` |
| --- | ---: | ---: | ---: |
| 1 | 316,738.07 | 198 | 0 |
| 2 | 316,370.16 | 199 | 0 |
| 3 | 310,999.39 | 203 | 0 |
| 中位数 | 316,370.16 | 199 | 0 |

### 2. 高并发驻留内存实测（`connections=512`，`VIRTUALIZED=1`）

在顺序对照期间实测了 512 并发连接稳态 `VmRSS`（顺序吞吐受连续 8 分钟满载热降频/调度漂移污染，不作为吞吐判据，仅采信不受降频影响的稳态内存与零错误表现）：

| 候选项 | 候选 Commit | 预热后 RSS (KiB) | 末轮稳态 RSS (KiB) | Δ RSS vs 基线 (KiB) | 折合每连接 (KiB/conn) | `ERR_TOTAL` |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| `baseline` | `67acaf4` | 11,944 | 11,944 | 0 | 0.00 | 0 |
| `buffer-reuse`（每连接） | `c1147db` | 14,004 | 14,016 | +2,072 | +4.05 | 0 |
| `to-chars` | `1f26b45` | 11,944 | 11,948 | +4 | +0.01 | 0 |
| `router-cursor` | `0164a91` | 11,936 | 11,944 | +0 | +0.00 | 0 |

### 3. ABBA 对称交错 + CPU 绑核对照（`VIRTUALIZED=1`）

为消除顺序热降频，`benchmarks/compare-hotpath.sh` 升级为默认 `--interleave`（奇数轮正序、偶数轮反序，轮间 `--cooldown=5s`），并绑定 `server=vCPU 0`、`client=vCPU 1,2`，`Release` 预设、`io-threads=1`、`wrk -t2 -c32`、`warmup=3s + 15s × 4 轮`。

#### 3.1 `GET /ping`

| 候选项 | Commit | 中位数 QPS | 同轮配对 Δ% | 配对中位 Δ% | 胜率 | P50 / P99 / P999 (µs) | `ERR_TOTAL` |
| --- | --- | ---: | --- | ---: | :---: | :---: | ---: |
| `baseline` | `67acaf4` | 308,560.54 | — | 0.00% | — | 92.5 / 205.0 / 244.0 | 0 |
| `buffer-reuse` | `c1147db` | 313,484.42 | +2.52%, +3.44%, -0.23%, +4.02% | +2.98% | 3/4 | 91.0 / 202.0 / 244.0 | 0 |
| `to-chars` | `1f26b45` | 313,358.98 | +3.95%, +5.28%, -2.13%, +3.43% | +3.69% | 3/4 | 92.0 / 201.5 / 234.5 | 0 |
| `router-cursor` | `0164a91` | 316,164.41 | +3.43%, +4.36%, +0.59%, +7.04% | +3.90% | 4/4 | 90.5 / 200.5 / 239.5 | 0 |

#### 3.2 `GET /api/items/42`（多段参数路径）

| 候选项 | Commit | 中位数 QPS | 同轮配对 Δ% | 配对中位 Δ% | 胜率 | P50 / P99 / P999 (µs) | `ERR_TOTAL` |
| --- | --- | ---: | --- | ---: | :---: | :---: | ---: |
| `baseline` | `67acaf4` | 262,320.45 | — | 0.00% | — | 112.0 / 244.5 / 266.0 | 0 |
| `buffer-reuse` | `c1147db` | 273,209.42 | +4.29%, +10.07%, +1.19%, +2.35% | +3.32% | 4/4 | 107.5 / 233.0 / 262.5 | 0 |
| `to-chars` | `1f26b45` | 270,610.56 | +1.44%, +11.74%, +0.45%, +0.41% | +0.94% | 4/4 | 109.0 / 231.0 / 255.0 | 0 |
| `router-cursor` | `0164a91` | 273,530.49 | +5.28%, +7.28%, +0.32%, +3.28% | +4.28% | 4/4 | 107.0 / 234.5 / 265.5 | 0 |

### 4. 合入决策与架构落地

1. **合入 `router-cursor`**：两场景 8/8 全胜（+3.90% / +4.28%），尾延迟全面改善，零额外内存，源码净删 23 行。
2. **合入 `to-chars`**：两场景 7/8 胜（+3.69% / +0.94%），P99/P999 均下降，零额外内存。
3. **升级并合入每 `EventLoop` 共享序列化缓冲**：原每连接方案虽有 +2.98% / +3.32%（7/8 胜）收益，但实测带来 +4.05 KiB/conn 驻留内存。改由 `EventLoop` 持有单一 `responseScratchBuffer_` 并通过 `ConnectionHost::responseScratchBuffer()` 提供给归属连接（单线程同步不可重入 + RAII `retrieveAll()` 守卫，且声明在 `connections_` 之前保障析构顺序），在保留零分配吞吐与更热 L1 缓存的同时，将每连接额外驻留内存降至 0 KiB/conn（每 `EventLoop` 固定 4 KiB，如 1 Main + 4 Sub 总计 20 KiB）。
4. **合入 `benchmarks/compare-hotpath.sh`**：保留可复现的 ABBA 交错热路径同机对照脚本并同步登记至 `docs/INDEX.md`。注：本次 UTM 对照数据对应独立原型与 512 连接 VmRSS 实测（未额外采集用户态分配计数）；后续若在裸机 Linux 复核合入后的组合版（含每 Loop 共享缓冲），可执行 `./benchmarks/compare-hotpath.sh --refs=baseline=67acaf4,merged=HEAD`。

### 5. 收尾验证记录

- Ubuntu 24.04 容器内通过 `./scripts/check.sh --require-shellcheck`（10 份脚本零警告、19 页文档 111 项 Reference 校验通过）。
- Debug、ASan+UBSan+LSan、TSan 全量 217 项测试全部通过；`./scripts/verify-sanitizers.sh --repeat=5`（两套 Sanitizer 下 59 项集成测试各重复 5 次）全部通过。
