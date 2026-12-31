# 01: I/O 线程异常隔离与 Demo 非法 UTF-8 返回 400

**What to build:** 在 `Connection::processAppInput` 调用整条中间件链处捕获异常，丢弃已写入的响应内容并沿现有发送路径返回通用 `500 Internal Server Error` 且有序关闭当前连接，防止单个请求异常穿透 `EventLoop` 线程触发 `std::terminate()`；同时在 `httpserver_demo` 的 `/api/items/:id` 显式校验 `:id` 与 Query 键值 UTF-8 合法性，遇到非法 UTF-8 返回 `400 Bad Request`（不使用全局 `json::dump(..., replace)`，避免替换 Query 键名引发不同键碰撞）。

**Blocked by:** None (can start immediately)

**Status:** done

**References:**
- `src/net/connection.cpp`（`L515` `middlewareChain_.execute(ctx, *terminalHandler)`）
- `src/net/worker_pool.cpp`（`L136-L144` 现有 Worker 侧异常兜底行为）
- `examples/demo_server/main.cpp`（`L328` `writeJson`、`L419` `/api/items/:id`）

## Acceptance Criteria

- [x] `Connection::processAppInput` 对 `middlewareChain_.execute(ctx, *terminalHandler)` 包裹 `try / catch (...)`；捕获异常时重置 `ctx.response = HttpResponse{}`（丢弃异常前已填写的状态码、响应头和响应体），设置 `HttpStatus::kInternalServerError`、`setCloseConnection(true)` 与通用 `defaultReasonPhrase(HttpStatus::kInternalServerError)` 正文，沿既有 `finalizeAndSendResponse` 路径发出并有序关闭当前连接。
- [x] 新增单元测试/集成测试：注册一个先填好自定义状态码、响应头与响应体再主动抛出异常的 `ExecMode::kIoLoop` Handler，验证客户端仅收到干净的 `500 Internal Server Error`（不含之前填入的自定义头或正文）且带 `connection: close`，同时同一事件循环上的其他连接仍能正常收发请求。
- [x] `examples/demo_server/main.cpp` 中 `/api/items/:id` 在构造 JSON 回显前校验 `:id` 以及全部 Query 参数的键和值是否为合法 UTF-8；遇非法 UTF-8（如 `GET /api/items/%ff`、`GET /api/items/1?q=%ff` 或非法 UTF-8 参数名）返回 `400 Bad Request` JSON 错误响应，不修改全局 `writeJson` 的 `dump()` 严格模式。
- [x] 在 `tests/integration/demo_server_e2e_test.cpp` 补齐测试：向 `httpserver_demo` 发送 `GET /api/items/%ff` 与 `GET /api/items/1?%ff=1&q=%80`，验证收到 `400` 且服务进程保持存活、后续 `/ping` 正常返回 `200`。
- [x] Linux 容器内 `debug` / `asan-ubsan` / `tsan` 对应测试与 `./scripts/check.sh` 全部通过。

## Comments

- 干净的 IoLoop 500、同一 Loop 后续请求和 Demo 非法 UTF-8 回归均包含在集成验证中。评审补充虚拟时钟用例，覆盖 Handler 正常返回及抛出时的 Drain Window 边界。在截止前继续发送响应，到截止时直接关闭连接。
- Ubuntu 24.04 上，集成基线 `348ebf6` 在 `debug`、启用 LSan 的 `asan-ubsan`、`tsan` 下各通过 204 项测试，两种 Sanitizer 各将 58 项集成测试重复运行 5 次。`./scripts/check.sh --require-shellcheck` 通过。
