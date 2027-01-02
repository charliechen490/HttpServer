# 01: Session 销毁数据隔离、单会话内存配额与过期巡检一致性

**What to build:** 加固服务端 **Session** 的安全隔离与内存边界：销毁后的 **Session** 立即清空内部数据且快照接口与单键读取保持一致（均返回空）；为单个 **Session** 施加键值总字节上限，同时收紧示例服务登录接口的字段长度并移除客户端自选角色；统一后台分片巡检与惰性读取的过期判据（同时检查空闲超时与绝对寿命 `maxLifetime`），并确保存储与管理器之间的会话计数与契约保持一致。

**Blocked by:** None (can start immediately)

**Status:** done

## Acceptance Criteria

- [x] 销毁 **Session**（显式销毁或轮换旧会话 ID）时立即清空其内部键值容器；对已销毁的 **Session** 调用 `snapshotData()` 返回空映射，与 `get()` 返回空的行为完全一致。
- [x] 为单 **Session** 引入有界键值字节配额（含合理默认值与启动期配置校验），当写入超过单会话配额时拒绝写入且保持已有键值不受破坏；同时在示例服务登录接口校验用户名长度上限并禁止客户端通过请求体自选权限角色。
- [x] 后台分片巡检与按需淘汰统一按“空闲过期或超过绝对寿命 `maxLifetime`”两种条件回收 **Session**，不因预置或共享存储中较长的 `expiresAt` 而漏删超期会话；同时明确并守护管理器与存储之间的计数一致性，避免外部操作导致计数漂移或下溢。
- [x] 补齐单元测试与集成测试，覆盖已销毁 **Session** 调用 `snapshotData()`、单会话字节配额触顶拒绝、示例服务超长/角色注入拒绝，以及 `maxLifetime` 到期后后台巡检回收。
- [x] 如有新增公开配置项或签名变更，同步更新对应参考文档并通过 `./scripts/check.sh`、Debug（`-Werror`）以及 ASan/UBSan/LSan 与 TSan 门禁。

## Comments

- **实现摘要**：
  - `Session`：`markDestroyed()` / `snapshotDataAndMarkDestroyed()` 在置销毁位同时立即清空 `data_` 并将 `dataBytes_` 归零；`snapshotData()` 在已销毁时直接返回空映射，与 `get()` 一致。新增 `kDefaultMaxDataBytes`（16 KiB）、`maxDataBytes()`/`dataBytes()` 及防溢出字节配额计账（`set()` 触顶拒绝且保持已有键值不变，`remove()`/`clear()` 实时归还）。
  - `SessionConfig` / `SessionManager`：新增 `maxSessionDataBytes`（默认 `Session::kDefaultMaxDataBytes`，启动期校验必须 `> 0`）并透传至新建与轮换 `Session`。`SessionStorage::sweepShard` / `MemorySessionStorage::sweepShard` 补充可选 `maxLifetime` 参数，与 `removeIfSameAndExpired` 共用 `isSessionExpired()` 双条件判据，并在 `SessionManager::sweepShard` 中传入 `config_.maxLifetime`。配额计数采用饱和 CAS 扣减、存储条目数下界对齐与静默期无锁校准，避免外部存储操作引发计数下溢或永久漂移。
  - `examples/demo_server/main.cpp`：`/api/session/login` 校验 `username` 长度为 1..64 字节，拒绝请求体携带 `role` 字段（返回 `400 Bad Request`），固定由服务端分配 `"user"` 并校验 `session->set()` 返回值；同步更新 `benchmarks/scripts/session_mix.lua` 与 `docs/quick-start/cli.md`。
  - 文档：更新 `docs/api/session.md`、`docs/learn/05-session-and-observability.md` 与 `docs/quick-start/cli.md`。
- **验证记录**：
  - `./scripts/check.sh` 与 `./scripts/dev-container.sh ./scripts/check.sh --require-shellcheck` 全绿（含 `scripts/check-docs.py` 19 页 / 111 条 Reference / 123 个 C++ 代码块编译检查）。
  - `debug`（`-Werror`）：224/224 全量通过。
  - `asan-ubsan`（`-Werror`，`detect_leaks=1`）：224/224 全量通过；Session 与 DemoServer 相关 45 个测试 `--repeat until-fail:3` 全绿。
  - `tsan`（`-Werror`）：224/224 全量通过；Session 与 DemoServer 相关 45 个测试 `--repeat until-fail:3` 全绿。
