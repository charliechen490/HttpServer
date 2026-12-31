# 10: 正确性回归后的代码去重与热路径优化评估（延后）

**What to build:** 待工单 01–09 的全部正确性、并发与协议回归在全量测试和 Sanitizer 门禁下稳定通过后，再按收益逐项评估并拆分落地仓库精简项与热路径优化项（本工单作为延后评估入口，不在前置正确性修复期间混入无关重构）。

**Blocked by:** 01, 02, 03, 04, 05, 06, 07, 08, 09

**Status:** needs-triage

**References:**
- `include/httpserver/net/types.h`（`L25` 零使用公开常量 `kSignalFdSentinelId`）
- `src/http/static_file_handler.cpp`（`L22-L70` 重复的 `ScopedFd` 与 `errnoToString`，对比 `src/net/unique_fd.h` 与 `src/net/socket_ops.cpp:193`）
- `tests/` 下 6 处重复 `mkdtemp` 临时目录 RAII 类
- `src/net/connection.cpp`（`L326` 每响应 4 KiB 临时 `Buffer`）、`src/http/http_response.cpp`、`src/router/router.cpp`（`L455` 静态路由临时 `std::vector`）

## Candidate Scope (Triage Before Implementing)

- [ ] **去重 1（`StaticFileHandler` 复用内部工具）**：复用 `detail::UniqueFd` 与统一内部 `errnoToString`，删除 `src/http/static_file_handler.cpp` 副本。
- [ ] **去重 2（测试临时目录辅助头）**：抽取 `tests/temp_dir_helper.h` 统一用 `std::filesystem::remove_all(path, ec)` 清理，替换 6 个测试文件中的重复 `TempDir` 实现，避免测试中途失败残留 `/tmp` 目录。
- [ ] **清理 3（评估 `kSignalFdSentinelId` 去留）**：确认近期无将 `SignalBridge` 挂入 `EventLoop` `epoll` 的计划后，再决定删除该公开常量并同步更新 `docs/api/net.md`、`docs/learn/01-overview-and-reactor.md` 与 `docs/urls.txt` / `docs/redirects.json`。
- [ ] **热路径优化（需裸机压测前后数据支撑）**：评估 `Connection` 复用序列化缓冲 + `std::to_chars` 以及 `Router::match()` 游标化避免静态路由堆分配，只有在裸机压测可测出明确收益时才合入。

## Comments
