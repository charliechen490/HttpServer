# 06: SessionManager 预装存储配额初始化与单一变更契约

**What to build:** 在 `SessionManager` 构造时用传入 `SessionStorage` 当前已存条目数初始化内部配额计数器 `activeSessions_`，避免预装存储发生删除或淘汰时计数从 `0` 下溢到 `SIZE_MAX` 永久锁死新建会话；并在头文件与 API 文档明确契约：存储被 `SessionManager` 接管后，所有结构变更（增、删、清扫）须由该单一 `SessionManager` 实例负责。

**Blocked by:** None (can start immediately)

**Status:** done

**References:**
- `src/session/session_manager.cpp`（`L63` `SessionManager::SessionManager`）
- `include/httpserver/session/session_manager.h`
- `docs/api/session.md`

## Acceptance Criteria

- [x] `SessionManager::SessionManager(SessionConfig config, std::shared_ptr<SessionStorage> storage)` 初始化列表将 `activeSessions_` 初始化为 `storage_->activeSessions()`（默认新建空 `MemorySessionStorage` 时仍为 `0`）。
- [x] 在 `include/httpserver/session/session_manager.h` 与 `docs/api/session.md` 简明注明契约：外部 `SessionStorage` 移交给 `SessionManager` 后，结构变更（`put`/`erase`/`sweep`）应统一由该单一 `SessionManager` 负责，避免旁路修改导致配额计数漂移。
- [x] 在 `tests/unit/session_and_cookie_test.cpp` 新增测试验证完整闭环：**预装条目占满 `maxSessions` → 构造 `SessionManager(cfg, storage)` 后 `activeSessions() == maxSessions` 且 `createSession()` 返回 `nullptr` → 经 `SessionManager::destroySession()` 删除一条 → `activeSessions()` 降为 `maxSessions - 1`（不下溢）且再次 `createSession()` 成功**。
- [x] Linux 容器内 `session_and_cookie_test` 在 `debug`、`asan-ubsan`、`tsan` 与 `./scripts/check.sh` 全部通过。

## Comments

- 回归测试预装两条有效会话。修复前，构造后的配额计数为 `0`，满额时仍可创建。修复后，初始计数为 `2` 且拒绝创建，删除一条后计数降为 `1`，再次创建成功并恢复为 `2`。
- Ubuntu 24.04 容器内，`session_and_cookie_test` 的 24 项单测通过，`debug`、`asan-ubsan` 和 `tsan` 各通过 192 项全量测试。`./scripts/verify-sanitizers.sh --repeat=5` 和 `./scripts/check.sh --require-shellcheck` 均通过。
