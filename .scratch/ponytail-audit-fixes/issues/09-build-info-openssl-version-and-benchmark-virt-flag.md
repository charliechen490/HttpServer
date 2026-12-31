# 09: formatBuildInfo 输出 OpenSSL 版本与压测报告虚拟化标记对齐

**What to build:** 独立补齐两处信息准确性与文档一致性缺口：一是让 `formatBuildInfo()` 按 `docs/api/net.md` 承诺拼出运行期 OpenSSL 版本并清理仅单测使用的 `detail::opensslVersionText()` 冗余内部导出；二是对齐 `benchmarks/run-benchmarks.sh` 与 `benchmarks/preflight.sh` 的虚拟化/容器检测逻辑，避免 KVM/云主机压测报告漏打非裸机基线警告。

**Blocked by:** None (can start immediately; keep as an independent commit)

**Status:** ready-for-agent

**References:**
- `src/build_info.cpp`（`L60-L85` `formatBuildInfo`、`detail::opensslVersionText`）
- `include/httpserver/build_info.h`（`L20-L24`）
- `docs/api/net.md`（`L352-L360` `formatBuildInfo` 文档）
- `tests/unit/build_info_test.cpp`
- `benchmarks/run-benchmarks.sh`（`L211-L223`）、`benchmarks/preflight.sh`（`L103-L137`）

## Acceptance Criteria

- [ ] `formatBuildInfo()` 在末尾追加运行期 OpenSSL 版本（如 `" | " + OpenSSL_version(OPENSSL_VERSION)`），同时保持 `Build: <type>` 与 `Sanitizers: <san>` 字段格式不变以兼容 `benchmarks/preflight.sh` 解析。
- [ ] 删除头文件 `include/httpserver/build_info.h` 与 `src/build_info.cpp` 中零生产调用的 `detail::opensslVersionText()`，`tests/unit/build_info_test.cpp` 改为直接断言 `formatBuildInfo()` 包含 `"OpenSSL 3."`。
- [ ] 消除 `benchmarks/run-benchmarks.sh` 中的删减版容器/虚拟机重复检测：直接复用 `preflight.sh` 的检测结果（例如解析本次 `preflight.txt` 的虚拟化告警行或抽共用函数），确保 `systemd-detect-virt` 识别到的 KVM/QEMU/云主机同样在 `env.txt` 记录 `VIRTUALIZED=1` 并在 `summary.md` 顶部输出非正式裸机基线警告。
- [ ] `./scripts/check.sh --require-shellcheck`（容器内）、`build_info_test` 与 `./scripts/smoke-benchmarks.sh` 全部通过。

## Comments
