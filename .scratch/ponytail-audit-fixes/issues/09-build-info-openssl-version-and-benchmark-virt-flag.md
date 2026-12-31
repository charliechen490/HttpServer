# 09: formatBuildInfo 输出 OpenSSL 版本与压测报告虚拟化标记对齐

**What to build:** 独立补齐两处信息准确性与文档一致性缺口：一是让 `formatBuildInfo()` 按 `docs/api/net.md` 承诺拼出运行期 OpenSSL 版本并清理仅单测使用的 `detail::opensslVersionText()` 冗余内部导出；二是对齐 `benchmarks/run-benchmarks.sh` 与 `benchmarks/preflight.sh` 的虚拟化/容器检测逻辑，避免 KVM/云主机压测报告漏打非裸机基线警告。

**Blocked by:** None (can start immediately; keep as an independent commit)

**Status:** done

**References:**
- `src/build_info.cpp`（`L60-L85` `formatBuildInfo`、`detail::opensslVersionText`）
- `include/httpserver/build_info.h`（`L20-L24`）
- `docs/api/net.md`（`L352-L360` `formatBuildInfo` 文档）
- `tests/unit/build_info_test.cpp`
- `benchmarks/run-benchmarks.sh`（`L211-L223`）、`benchmarks/preflight.sh`（`L103-L137`）

## Acceptance Criteria

- [x] `formatBuildInfo()` 在末尾追加运行期 OpenSSL 版本（如 `" | " + OpenSSL_version(OPENSSL_VERSION)`），同时保持 `Build: <type>` 与 `Sanitizers: <san>` 字段格式不变以兼容 `benchmarks/preflight.sh` 解析。
- [x] 删除头文件 `include/httpserver/build_info.h` 与 `src/build_info.cpp` 中零生产调用的 `detail::opensslVersionText()`，`tests/unit/build_info_test.cpp` 改为直接断言 `formatBuildInfo()` 包含 `"OpenSSL 3."`。
- [x] 消除 `benchmarks/run-benchmarks.sh` 中的删减版容器/虚拟机重复检测：直接复用 `preflight.sh` 的检测结果（例如解析本次 `preflight.txt` 的虚拟化告警行或抽共用函数），确保 `systemd-detect-virt` 识别到的 KVM/QEMU/云主机同样在 `env.txt` 记录 `VIRTUALIZED=1` 并在 `summary.md` 顶部输出非正式裸机基线警告。
- [x] `./scripts/check.sh --require-shellcheck`（容器内）、`build_info_test` 与 `./scripts/smoke-benchmarks.sh` 全部通过。

## Comments

- Linux 容器中，`BuildInfoTest.FormatsRuntimeOpenSslVersion` 在修复前因缺少版本字段而失败。修复后 `ctest --preset debug -R BuildInfoTest` 通过 3/3，完整 `ctest --preset debug` 通过 193/193。
- Linux 容器中，`./scripts/check.sh --require-shellcheck` 和 `./scripts/smoke-benchmarks.sh --build` 通过。Release 预检成功解析 `Build: Release` 和 `Sanitizers: none`，`--version` 末尾包含 `OpenSSL 3.0.13 30 Jan 2024`。
- 在临时容器内隔离 Docker 与 LinuxKit 标记，模拟 `systemd-detect-virt` 返回 `kvm`、`qemu` 和 `none`。修复前 KVM 和 QEMU 只触发预检告警。修复后逐项确认 `preflight.txt` 告警、`env.txt` 的 `VIRTUALIZED=1` 和对应 `VIRT_NOTE`，以及 `summary.md` 顶部的非正式基线告警。`none` 显示 `VIRTUALIZED=0`，报告无虚拟化告警。
