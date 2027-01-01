# 10: 正确性回归后的代码去重与热路径优化评估（延后）

**What to build:** 待工单 01–09 的全部正确性、并发与协议回归在全量测试和 Sanitizer 门禁下稳定通过后，再按收益逐项评估并拆分落地仓库精简项与热路径优化项（本工单作为延后评估入口，不在前置正确性修复期间混入无关重构）。

**Blocked by:** 01, 02, 03, 04, 05, 06, 07, 08, 09

**Status:** done

**References:**
- `include/httpserver/net/types.h`（`L25` 零使用公开常量 `kSignalFdSentinelId`）
- `src/http/static_file_handler.cpp`（`L22-L70` 重复的 `ScopedFd` 与 `errnoToString`，对比 `src/net/unique_fd.h` 与 `src/net/socket_ops.cpp:193`）
- `tests/` 下 6 处重复 `mkdtemp` 临时目录 RAII 类
- `src/net/connection.cpp`（`L326` 每响应 4 KiB 临时 `Buffer`）、`src/http/http_response.cpp`、`src/router/router.cpp`（`L455` 静态路由临时 `std::vector`）

## Candidate Scope (Triage Before Implementing)

- [x] **去重 1（`StaticFileHandler` 复用内部工具）**：复用 `detail::UniqueFd` 与统一内部 `errnoToString`，删除 `src/http/static_file_handler.cpp` 副本。
- [x] **去重 2（测试临时目录辅助头）**：抽取 `tests/temp_dir_helper.h` 统一用 `std::filesystem::remove_all(path, ec)` 清理，替换 6 个测试文件中的重复 `TempDir` 实现，避免测试中途失败残留 `/tmp` 目录。
- [x] **清理 3（评估 `kSignalFdSentinelId` 去留）**：确认近期无将 `SignalBridge` 挂入 `EventLoop` `epoll` 的计划后，再决定删除该公开常量并同步更新 `docs/api/net.md`、`docs/learn/01-overview-and-reactor.md` 与 `docs/urls.txt` / `docs/redirects.json`。
- [x] **热路径初评与拆分**：将 `Connection` 复用序列化缓冲、`std::to_chars` 和 `Router::match()` 游标化的裸机验证与合入条件移至 [工单 11](11-bare-metal-hotpath-benchmarks.md)。

## Comments

- 工单 01–09 已关闭。当前分支基线 `2d0a092` 在 Ubuntu 24.04 上通过 Debug 与两套 Sanitizer 门禁，59 项集成测试在两套 Sanitizer 下各重复 5 次。
- 除 6 个测试源文件外，TLS 证书辅助头中的独立临时目录也已迁移到 `TempDir`。迁移后 47 项针对性测试通过，隔离的 `TMPDIR` 在测试结束后为空。
- 源码和现有计划均无对信号哨兵常量的使用。`SignalBridge::wait()` 通过独立的 `poll` 等待应用层信号，旧 API 文档锚点现指向该类。外部源码若直接引用该常量，需移除该引用。
- 复用响应 `Buffer` 有望减少每次响应的分配，也可能增加空闲连接的驻留内存。`std::to_chars` 的独立收益待测量。路由游标可避免非根静态路径构造路径段向量，需验证回退和路径边界语义。当前环境没有裸机对照数据，生产热路径实现留待工单 11。
- 清理完成后，Ubuntu 24.04 上 `./scripts/check.sh --require-shellcheck` 通过，Debug、ASan/UBSan/LSan、TSan 各通过 214 项测试。两套 Sanitizer 下的 59 项集成测试各重复 5 次通过。
- 提交后评审补齐了临时文件写入长度检查和析构清理的异常处理，并确保观测测试的断言失败时仍排空 FIFO。隔离副本中强制触发该断言，确认测试报告失败并正常结束，`TMPDIR` 为空。
