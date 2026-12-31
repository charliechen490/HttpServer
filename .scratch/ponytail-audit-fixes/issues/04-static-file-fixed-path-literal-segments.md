# 04: StaticFileHandler 固定文件路径按字面分段

**What to build:** 将 `StaticFileHandler` 的路径处理拆分为“字面路径分段与安全校验”和“通配 URL 单次百分号解码”，覆盖 `makeFixedFileHandler` 与 `handleFixedFile` 两个固定文件入口，使固定路径按字面文件名解析、通配 URL 仅解码一次，两条路径共用同一套安全校验与逐段 `openat(O_NOFOLLOW)` 读取链路。

**Blocked by:** None (can start immediately)

**Status:** done

**References:**
- `src/http/static_file_handler.cpp`（`L123` `validateAndSplitStaticPath`、`L262` `serve`、`L440` `makeFixedFileHandler`、`L456` `handleFixedFile`）
- `include/httpserver/http/static_file_handler.h`
- `tests/unit/static_file_handler_test.cpp`

## Acceptance Criteria

- [x] 拆分 `validateAndSplitStaticPath`，以原始 `/` 划分路径段，共用校验拒绝空路径、空段、`.`、`..`、`\` 与 NUL。通配 URL 在单次百分号解码前拒绝编码后的 `/`、`\`、NUL 与非法 `%XX`。
- [x] `makeFixedFileHandler(relativePath)` 与 `handleFixedFile(ctx, relativePath)` 均走字面分段路径（不做 URL 百分号解码）；`makeHandler()` 与 `handleRequest(ctx)` 继续对通配路由参数做且仅做一次 URL 百分号解码。
- [x] 两条路径共用完全一致的逐段 `openat(O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)`、末段 `O_NONBLOCK`、`fstat(S_ISREG)`、大小上限与统一 `404` 语义。
- [x] 在 `tests/unit/static_file_handler_test.cpp` 新增测试：在临时目录同时创建内容不同的含 `%` 文件（如 `promo_50%.txt`、`a%20b.txt`）与含空格文件（`a b.txt`），分别通过 `makeFixedFileHandler` 与 `handleFixedFile` 访问 `promo_50%.txt`、`a%20b.txt` 与 `a b.txt`，断言均返回 `200` 且读到了各自对应的准确文件内容（同时固定路径中的 `../secret` 等越权输入仍返回 `400`）。
- [x] Linux 容器内 `static_file_handler_test` / `static_file_integration_test` 在 `debug`、`asan-ubsan` 与 `./scripts/check.sh` 全部通过。

## Comments

- 修复前，两个固定文件入口均拒绝 `promo_50%.txt`，并把 `a%20b.txt` 解析为 `a b.txt`。修复后，两个入口均返回三个文件各自的内容，无效路径仍返回 `400`。
- 原始 `/` 用于划分非空路径段。前导、尾随、连续 `/` 与通配路径中的 `%2F` 均返回 `400`。
- Ubuntu 24.04 容器内，`debug` 的 8 项静态文件测试和 190 项全量测试通过。`./scripts/verify-sanitizers.sh --repeat=5` 通过，`asan-ubsan` 与 `tsan` 各运行 190 项全量测试，并将 55 项集成测试各重复运行 5 次。`./scripts/check.sh --require-shellcheck` 通过。
