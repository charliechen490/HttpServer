# 03: SessionManager::regenerateId 旧会话有效性校验与失败安全

**What to build:** 修复 `SessionManager::regenerateId` 漏做旧会话存储归属与过期校验的漏洞，以及“先标毁旧会话、后写新会话失败导致旧条目仍占存储与配额却已不可用”的失败路径缺陷；满额时继续允许轮换失败并完整保留旧会话。

**Blocked by:** None (can start immediately)

**Status:** done

**References:**
- `src/session/session_manager.cpp`（`L203` `SessionManager::regenerateId`、`L156` `SessionManager::getSession`）
- `tests/unit/session_and_cookie_test.cpp`（`L325` `RegenerateIdResetsTimestampsCopiesDataAndDestroysOld`）
- `CODING_STANDARDS.md`（Expire and validate consistently）

## Acceptance Criteria

- [x] `SessionManager::regenerateId` 在轮换前先校验旧会话有效性：确认 `storage_->get(oldSession->id()) == oldSession`（仍是存储中的同一对象）、未销毁（`!oldSession->isDestroyed()`）、未达空闲过期（`currentNow < oldSession->expiresAt()`）且未达绝对寿命上限（`currentNow < oldSession->createdAt() + config_.maxLifetime`）；若已过期则走 ABA 安全的 `removeIfSameAndExpired` 回收配额并返回 `nullptr`，绝不复活过期或已被淘汰/替换的旧会话。
- [x] 保持既有契约：合法轮换生成新 ID、拷贝会话数据、将新会话 `createdAt` 与 `expiresAt` 重置为 `currentNow` 与 `currentNow + min(ttl, maxLifetime)`，并销毁旧会话。
- [x] 修复写入失败路径：预占替换槽位后再核验有效性，成功移除旧条目并返还旧槽位后才快照和标毁旧对象。若旧条目已被清扫、移除抛出异常，或 `storage_->put(newSession)` 返回 `false` 或抛出异常，则归还预占槽位。保持存储一致、配额准确及无嵌套锁。
- [x] 满额行为保持克制：当 `activeSessions == maxSessions`（且目标分片清扫后仍满）时，`regenerateId` 返回 `nullptr`，且**不修改 `oldSession` 的销毁状态与存储条目**，旧会话继续可用（不在本工单引入新的存储替换原语）。
- [x] 在 `tests/unit/session_and_cookie_test.cpp` 补齐单元测试：覆盖空闲过期、绝对 `maxLifetime` 过期、已被驱逐/同 ID 替换对象（ABA）、`storage_->put()` 返回 `false` 与抛异常后的旧会话状态及配额归零校验、以及满额轮换失败后旧会话仍完好可用。
- [x] Linux 容器内 `session_and_cookie_test` / `session_integration_test` 在 `debug`、`asan-ubsan`、`tsan` 与 `./scripts/check.sh` 全部通过。

## Comments

- 评审回归复现了会话在轮换过程中被清扫后仍生成新 ID、删除旧条目抛错后留下配额，以及极长会话寿命溢出。预占后重新校验旧条目和过期时间，成功移除旧条目时才退还旧槽位并继续轮换。会话时间计算覆盖超出时钟可表示范围的时限。
- Ubuntu 24.04 上，集成基线 `348ebf6` 在 `debug`、启用 LSan 的 `asan-ubsan`、`tsan` 下各通过 204 项测试，两种 Sanitizer 各将 58 项集成测试重复运行 5 次。`./scripts/check.sh --require-shellcheck` 通过。
