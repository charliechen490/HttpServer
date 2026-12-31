# 04: 按 CTest 实测耗时瘦身冗余慢速超时集成测试并完成全量门禁收口

**What to build:** 在 Linux 容器内先采集全量 CTest 耗时分布，再有据可依地精简已被 Ticket 02 确定性单测完整覆盖且高度依赖 `sleep_for` 的冗余超时集成测试变体，保留真实 `epoll_wait` + `steady_clock` 超时冒烟与核心端到端覆盖，最终以全套静态检查、ASan+UBSan+LSan / TSan 重复门禁与压测脚本冒烟完成本次架构深化闭环。

**Blocked by:** 03: 收缩 Transport 18 方法契约为正交 TransportStep Seam 并清理 Connection 协议泄漏

**Status:** done

- [x] 在修改任何集成测试前，先在 Linux 容器内运行 CTest 记录各集成测试的实际耗时基线，并在本票评审/收尾记录中留下瘦身前后耗时对比。
- [x] 仅移除已被 Ticket 02 确定性单测覆盖且通过 `sleep_for` 慢速穷举多种边界超时组合的冗余集成子用例，不得削弱真实 TCP/TLS、多 **Sub Loop**、**Worker Pool** 与三阶段优雅停机的端到端验证。
- [x] 集成测试套件中明确保留至少一组基于真实 Linux `epoll_wait` 与 `steady_clock` 触发超时的端到端冒烟用例，验证生产 `EventLoopConnectionHost` 定时器路径与真实内核时钟协同正确。
- [x] 核对并同步更新模块与测试索引文档（确保新增单元测试与内部模块路径准确反映在索引中），确认 `GLOSSARY.md` 与现有 3 份 ADR 未被破坏。
- [x] 完整跑通并全绿通过：仓库静态护栏检查（含 shellcheck）、全量 CTest、ASan+UBSan+LSan 与 TSan 重复门禁（`--repeat=5`），以及压测脚本构建冒烟检查。

## 收尾记录：CTest 瘦身前后耗时对比与全量门禁

### 1. Debug 预设全量 CTest 耗时对比（Linux 容器实测）

| 指标 | 瘦身前基线 | 瘦身后结果 | 变化 |
| --- | ---: | ---: | ---: |
| Unit 测试数 / 耗时 | 125 / 0.69s | 126 / 0.66s | +1 确定性单测 / -0.03s |
| Integration 测试数 / 耗时 | 53 / 18.43s | 52 / 11.59s | -1 冗余慢测 / **-6.84s (-37.1%)** |
| 全量 CTest 实测总耗时 | 19.30s | 12.42s | **-6.88s (-35.6%)** |

关键变更明细：
- **移除 `MultiLoopReactorTest.WriteStallTimeoutFiresWithoutProgressAndSlidesOnRealSends`（3.54s → 0s）**：其 `sleep_for(100ms)` 与 3 MiB `sleep_for(3ms)` 慢读循环已由 `ConnectionUnitTest.WriteStallTimeoutSlidesOnProgressDoesNotResetOnAppendAndExpires`（0.00s）确定性覆盖；真实 TCP/TLS `writeStallTimeout` 端到端行为仍由 `ObservabilityIntegrationTest.RecordsHeaderBodyIdleWriteStallAndDrain503Metrics` 与 `HttpsTlsTest.EnforcesHandshakeTimeoutWriteStallTimeoutAndUnexpectedEof` 覆盖。
- **瘦身 `Http11ComplianceIntegrationTest.IdleTimeoutWaitsForOutboundDrainAndHardCapBeatsErrorResponse`（3.41s → `OutboundHardCapBeatsErrorResponses` 0.13s，-3.28s）**：将 3 MiB `sleep_for(3ms)` 慢读等待出站排空子用例前移至确定性虚拟时钟单测 `ConnectionUnitTest.IdleTimeoutWaitsForOutboundDrainBeforeArming`（0.00s），保留真实 TCP `maxWriteBufferBytes` 硬上限优先于 400/408 错误响应的端到端验证。
- **保留真实内核时钟与 `epoll_wait` 超时端到端冒烟**：`MultiLoopReactorTest.EnforcesHeaderBodyAndIdleTimeouts`（0.47s，2 Sub Loop）、`HttpsTlsTest.EnforcesHandshakeTimeoutWriteStallTimeoutAndUnexpectedEof`（0.44s，TLS 1.3）、`Http11ComplianceIntegrationTest.HandlesExpect100ContinueFifoOrderingAndBodyTimeout`（0.42s）与 `ObservabilityIntegrationTest.RecordsHeaderBodyIdleWriteStallAndDrain503Metrics`（0.90s）完整保留。

### 2. 全量门禁结果

- `./scripts/check.sh --require-shellcheck`：PASSED（5/5，含 8 个脚本 `bash -n` 与 `shellcheck`）
- `ctest --preset debug --output-on-failure`：178/178 PASSED（12.42s）
- `./scripts/verify-sanitizers.sh --repeat=5`：PASSED（`asan-ubsan` 与 `tsan` 全量 + 52 项 integration 各重复 5 轮零失败/零竞争/零泄漏）
- `./scripts/smoke-benchmarks.sh --build`：PASSED（Release 防呆 + 场景 1/2/5/6 + 产物校验）
