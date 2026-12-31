# 02: 独立 waitMutex_ 保障并发 Server::wait() 回收屏障

**What to build:** 为 `Server` 增加独立的 `waitMutex_` 覆盖整个 `Server::wait()` 执行期，保持 `WorkerPool::join()` → 通知全部 `EventLoop::requestFinalExit()` → `join` 全部 Sub Loop 与 Main Loop 的既有顺序（ADR-0002），同时确保 `Server::stop()` 绝不获取 `waitMutex_`，从而保证无论多少外部线程并发调用 `wait()`，每次返回都严格代表所有后台线程已完全回收。

**Blocked by:** None (can start immediately)

**Status:** done

**References:**
- `include/httpserver/net/server.h`（`Server` 成员定义）
- `src/net/server.cpp`（`L314` `Server::stop()`、`L324` `Server::wait()`）
- `tests/integration/graceful_shutdown_test.cpp`（`L555` `runWaitBeforeStopTest`）

## Acceptance Criteria

- [x] `Server` 增加独立成员变量 `std::mutex waitMutex_;`，`Server::wait()` 入口持锁直至 `WorkerPool::join()`、向所有 Loop 发送 `requestFinalExit()` 及所有 Sub Loop / Main Loop 线程 `join()` 全部完成；仅收口 `Server` 公开契约，不无故扩大锁面。
- [x] `Server::stop()` 仅在需要读 `mainLoop_` 时获取 `lifecycleMutex_`，不获取 `waitMutex_`，确保外部线程在有调用者阻塞于 `wait()` 时仍可照常触发排空停机。
- [x] 在 `tests/integration/graceful_shutdown_test.cpp` 新增并发 `wait()` 验收测试：使用 `std::promise` / `std::future` 卡住一个正在运行的 `WorkerPool` Handler，启动两个外部线程并发调用 `server.wait()`，再由第三个独立线程调用 `server.stop()`。
- [x] 测试明确断言：在 Worker 释放之前，两个 `wait()` 调用均不得返回（短超时 `wait_for` 均处于 `timeout`）；释放 Worker 后，两个 `wait()` 均正常完成返回，且 `server.activeConnections() == 0`、`server.metricsSnapshot().outstandingWorkerTasks == 0`。
- [x] Linux 容器内 `graceful_shutdown_test` 在 `debug`、`asan-ubsan` 与 `tsan`（重复运行）及 `./scripts/check.sh` 全部通过。

## Comments

- 并发 `wait()` 回归由运行中的 Worker 控制释放时机，在 `stop()` 前及 Drain Window 结束后分别验证两个调用均阻塞，并记录每个调用返回时的连接及 Worker 任务计数。
- Ubuntu 24.04 上，集成基线 `348ebf6` 在 `debug`、启用 LSan 的 `asan-ubsan`、`tsan` 下各通过 204 项测试，两种 Sanitizer 各将 58 项集成测试重复运行 5 次。`./scripts/check.sh --require-shellcheck` 通过。
