# 05: 亚秒级 Session TTL 下发 Max-Age=1 并保留服务端毫秒精度

**What to build:** 保留 `SessionConfig::ttl` 的服务端毫秒精度以兼容现有短 TTL 测试（如 `80ms`），同时在新建（`createSession`）和轮换（`regenerateId`）遇到正的亚秒 TTL（`0 < effective < 1s`）时下发 `Max-Age=1` 而非 `Max-Age=0`，防止浏览器按 RFC 6265 §5.2.2 立即删除刚颁发的会话 Cookie；注销清理仍下发 `Max-Age=0`。

**Blocked by:** None (can start immediately)

**Status:** done

**References:**
- `src/session/session_manager.cpp`（`L78` `initialMaxAgeSeconds`、`L129` `createSession`、`L216` `regenerateId`）
- `tests/unit/session_and_cookie_test.cpp`（`L312` `SubSecondSessionsReportMaxAgeOneAndExpireAtTtl`）
- `tests/integration/session_integration_test.cpp`（`L305` `SubSecondSessionCookiesAndServerExpiry`、`L388` `MainLoopTimerSweepsExpiredSessionsWithoutExtraThread`）
- RFC 6265 §5.2.2（`Max-Age <= 0` 表示立即过期删除）

## Acceptance Criteria

- [x] `SessionManager::validateConfig()` 继续允许正毫秒级 `ttl`（兼容现有 `80ms` / `800ms` 配置与测试），服务端仍严格按原毫秒级 `expiresAt` 拒绝过期会话。
- [x] `SessionManager::initialMaxAgeSeconds()` 在 `effective > 0ms` 且不足 1 秒时返回 `1`（即 `std::max<std::int64_t>(1, duration_cast<seconds>(effective).count())`），确保 `createSession()` 与 `regenerateId()` 经 `SessionMiddleware` 发出的 `Set-Cookie` 携带 `Max-Age=1` 而非 `Max-Age=0`。
- [x] 注销路径（`destroySession()` / `clearSession()` → `formatClearCookie()`）行为不变，继续下发 `Max-Age=0` 清除客户端 Cookie；滑动续期（`getSession()`）既有“剩余不足 1 秒不重发 `Max-Age=0`”的行为保持不变。
- [x] 在 `tests/unit/session_and_cookie_test.cpp` 与 `tests/integration/session_integration_test.cpp` 补充断言：使用亚秒 TTL（如 `80ms` / `800ms`）验证新建与轮换均下发 `Max-Age=1`，超过亚秒 TTL 后服务端立即判定会话过期，显式注销仍下发 `Max-Age=0`。
- [x] Linux 容器内 `session_and_cookie_test` / `session_integration_test` 在 `debug`、`asan-ubsan`、`tsan` 与 `./scripts/check.sh` 全部通过。

## Comments

- `800ms` 单测在修复前复现了新建和轮换均返回 `Max-Age=0`。修复后两者均返回 `1`，轮换后的会话在 `799ms` 可用，到 `800ms` 时过期。
- `80ms` HTTP 集成测试验证新建、轮换和注销的 `Set-Cookie`。轮换后第 `79ms` 请求返回 `200` 且不重复下发 Cookie，第 `80ms` 请求返回 `401`。
- Ubuntu 24.04 容器内，`debug` 的 191 项测试全部通过。`./scripts/verify-sanitizers.sh --repeat=5` 通过，`asan-ubsan` 与 `tsan` 各运行 191 项全量测试，并将 56 项集成测试各运行 5 次。`./scripts/check.sh --require-shellcheck` 通过。
