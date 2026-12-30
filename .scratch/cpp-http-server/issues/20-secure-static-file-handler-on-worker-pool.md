# 20: 挂载于 Worker Pool 的安全 StaticFileHandler

**What to build:** 交付无业务耦合、防全链路符号链接 TOCTOU 与命名管道 FIFO 挂起的独立 `StaticFileHandler`，挂载于 **Worker Pool** 通过纯内存 `HttpResponse` 提供安全的 `GET`/`HEAD` 静态文件服务。

**Blocked by:** 18: Worker Pool 混合卸载、有界 Offload Quota 与单飞 Pipelining

**Status:** done

- [x] 以 `ExecMode::WorkerPool` 挂载并保留纯内存 `HttpResponse`（不使用 `sendfile()`）；支持 `GET` 与 `HEAD`（含内置轻量 MIME 映射并默认回退 `application/octet-stream`）；启动期强制校验 `maxStaticFileBytes <= 2 MiB` 且 `maxStaticFileBytes + headerHeadroom <= maxWriteBufferBytes`。
- [x] 消费未经路由解码的原始 `*filepath` 切片，执行单次纯百分号解码（保留 `+`），遇非法 `%XX`、`%00`、`\`、`%2f`、`%5c`、空段、`.` 或 `..` 一律返 `400`。
- [x] 从持有的根目录描述符出发，中间目录逐段使用 `openat(..., O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)`，末段使用 `openat(..., O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)` 防止命中 FIFO 或特殊设备时挂起工作线程，再经同一描述符 `fstat()` 校验 `S_ISREG` 与 `st_size <= maxStaticFileBytes` 并封顶读取；缺失/`ELOOP`/非常规文件统一返 `404` 隐匿目录结构，超限返 `500` 并记告警日志。
- [x] 基于真实临时目录、中间/末段符号链接、目录穿越载荷、超限文件与 `mkfifo` 命名管道的 `unit` 及 loopback `integration` 测试全部通过 `asan-ubsan` 与 `tsan`。

## Comments

- Added `include/httpserver/http/static_file_handler.h` and `src/http/static_file_handler.cpp` (pimpl/shared `Impl` holding RAII root directory fd; zero Linux/OpenSSL headers in public headers; zero `sendfile()`; zero `nlohmann/json`).
- Implemented fail-fast `StaticFileHandler::create()` (validating `rootDir`, `paramName`, `0 < maxStaticFileBytes <= 2 MiB`, and overflow-safe `maxStaticFileBytes + headerHeadroom <= maxWriteBufferBytes`), `makeHandler()` for wildcard `ExecMode::kWorkerPool` routes, and `makeFixedFileHandler()` sharing the same safe open/stat/read path.
- Pre-decode validation rejects raw `\`, `\0`, encoded `%2f`/`%2F`, `%5c`/`%5C`, `%00`, and malformed `%XX` in a single pass before delegating to `decodePathPercent()` (preserving literal `+` and keeping `%252f` as single-decoded `%2f`), then rejects empty/`.`/`..` segments with `400`.
- Descriptor-safe traversal uses `openat(..., O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)` for intermediate segments and `openat(..., O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)` for the leaf, followed by `fstat()` (`S_ISREG` and `st_size <= maxStaticFileBytes`) and a bounded `EINTR`-safe read loop; missing/symlink/non-dir/FIFO/non-regular targets return uniform `404`, oversized files return `500` and log a sanitized warning via `AsyncLogger`.
- Added `tests/unit/static_file_handler_test.cpp` and `tests/integration/static_file_integration_test.cpp`, updated `CMakeLists.txt`, `tests/CMakeLists.txt`, and `docs/INDEX.md`, and verified clean under `asan-ubsan` and `tsan`.
