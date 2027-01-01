# Ponytail 仓库审计修复规格说明

Status: ready-for-agent
ADR References: ADR-0001, ADR-0002, ADR-0003

## Problem Statement

全仓质量审计定位了 7 项必须优先修复的正确性与边界缺陷（I/O 线程未捕获异常崩溃、并发 `Server::wait()` 提前放行与返回、会话轮换缺过期校验及失败残留、固定静态路径误做 URL 解码、亚秒 TTL Cookie 下发 `Max-Age=0`、预装 `SessionStorage` 计数下溢、`EventLoop` 后台清扫忽略自定义时钟），以及 2 项适合独立提交的协议与工具链补齐（HTTPS 空闲关闭发送 `close_notify`、`formatBuildInfo()` 补齐 OpenSSL 版本与压测虚拟化标记对齐）。

## Implementation Decisions

1. **异常隔离（Ticket 01）**：在 `Connection::processAppInput` 调用 `middlewareChain_.execute` 处捕获异常，丢弃已填写的响应内容，沿既有 `finalizeAndSendResponse` 路径返回通用 `500` 并有序关闭连接。Demo 的 `/api/items/:id` 另做显式 UTF-8 校验，非法 UTF-8 返回 `400 Bad Request`，不采用全局 `json::dump(..., replace)`（避免替换 Query 键名造成不同键碰撞）。
2. **`Server::wait()` 并发屏障（Ticket 02）**：用独立 `Server::waitMutex_` 覆盖整个 `Server::wait()`（保持 `WorkerPool::join()` → 通知 `EventLoop::requestFinalExit()` → `join` 全部 Loop 的顺序）；`Server::stop()` 不获取 `waitMutex_`，确保阻塞等待期间外部仍可正常触发排空。仅修 `Server` 公开契约，不额外扩散锁面。
3. **会话轮换有效性与失败安全（Ticket 03）**：`SessionManager::regenerateId` 先校验旧会话仍在 `storage_` 中且对象身份一致、未销毁、未达空闲截止与绝对寿命，再执行轮换（合法轮换仍按既有契约重置 `createdAt`）。修补“先标毁旧会话、新 ID 写入失败导致旧条目占槽不可用”的失败路径。满额时继续允许轮换失败并保持旧会话完好；满额原地替换另待未来按需设计。
4. **静态文件固定路径（Ticket 04）**：`makeFixedFileHandler` 与 `handleFixedFile` 按字面分段、不做 URL 百分号解码；通配 URL 路由继续仅解码一次；两条路径共用段安全校验与逐段 `openat(O_NOFOLLOW)`。
5. **亚秒 TTL Cookie（Ticket 05）**：保留服务端毫秒精度，兼容现有 `80ms` / `800ms` 测试；新建与轮换时若有效 TTL 处于 `(0, 1s)`，向客户端下发 `Max-Age=1`（RFC 6265 §5.2.2），服务端仍按原毫秒时限拒绝过期会话，注销仍下发 `Max-Age=0`。
6. **预装存储计数（Ticket 06）**：`SessionManager` 用 `storage_->activeSessions()` 初始化配额计数，并明确接管后由单一 `SessionManager` 负责结构变更。
7. **后台清扫时钟（Ticket 07）**：`EventLoop::processExpiredTimers` 仅将传给 `sweepNextShards` 的过期判断时刻替换为 `config_.sessionManager->now()`，Loop 自身定时调度与唤醒继续使用单调时钟。
8. **独立补齐（Tickets 08–09）**：HTTPS 空闲超时/排空复用有截止时间的 `beginGracefulClose()` 经可续写队列发送 `close_notify`；`formatBuildInfo()` 补齐运行期 OpenSSL 版本并与压测虚拟化标记独立补齐。
9. **正确性回归后的清理（Tickets 10–11）**：工单 10 在前置门禁通过后合并内部工具与测试临时目录，并移除未使用的 `kSignalFdSentinelId`。工单 11 跟踪响应序列化与路由匹配的热路径候选项，按裸机 Linux 前后对照结果决定是否合入。

## Ticket Index

- [01: I/O 线程异常隔离与 Demo 非法 UTF-8 返回 400](issues/01-ioloop-exception-isolation-and-demo-utf8.md)
- [02: 独立 waitMutex_ 保障并发 Server::wait() 回收屏障](issues/02-server-wait-concurrency-barrier.md)
- [03: SessionManager::regenerateId 旧会话有效性校验与失败安全](issues/03-session-regenerate-validity-and-failure-safety.md)
- [04: StaticFileHandler 固定文件路径按字面分段](issues/04-static-file-fixed-path-literal-segments.md)
- [05: 亚秒级 Session TTL 下发 Max-Age=1 并保留服务端毫秒精度](issues/05-session-subsecond-ttl-cookie-max-age.md)
- [06: SessionManager 预装存储配额初始化与单一变更契约](issues/06-session-manager-prepopulated-storage-count.md)
- [07: EventLoop 会话后台清扫改用 SessionManager::now()](issues/07-event-loop-session-sweep-clock.md)
- [08: HTTPS 空闲超时与排空关闭复用 beginGracefulClose 发送 close_notify](issues/08-https-idle-close-notify-graceful-close.md)
- [09: formatBuildInfo 输出 OpenSSL 版本与压测报告虚拟化标记对齐](issues/09-build-info-openssl-version-and-benchmark-virt-flag.md)
- [10: 正确性回归后的代码去重与热路径优化评估（延后）](issues/10-post-correctness-dedup-and-hotpath-cleanup.md)
- [11: 裸机评估响应序列化与路由匹配优化](issues/11-bare-metal-hotpath-benchmarks.md)

## Verification Gate

- 涉及核心 C++ 改动的工单均须在 Linux 容器内通过 `ctest --preset debug` 及 `./scripts/verify-sanitizers.sh` 相关回归。
- 每份工单提交前运行 `./scripts/check.sh`（容器内加 `--require-shellcheck`）。
