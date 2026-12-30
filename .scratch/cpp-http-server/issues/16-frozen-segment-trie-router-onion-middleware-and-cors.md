# 16: 只读冻结 Segment Trie 路由树、无异常洋葱中间件与合规 CORS

**What to build:** 接入路径优先的只读冻结 Segment Trie 路由树、基于栈上不可拷贝 `Next&` 的无异常全局洋葱中间件链、统一 `RequestContext` 以及严格遵循 Fetch 规范的 `CorsMiddleware`，全面取代旧有单端点分发与异常控流。

**Blocked by:** 15: HTTP/1.1 完整协议合规、增量 chunked、100-continue 与防走私

**Status:** ready-for-agent

- [ ] 路径优先 Segment Trie 按静态段 > `:param` > 末段 `*filepath` 匹配，终结节点持有固定长度按方法索引的端点数组；注册期 fail-fast 检出重复 `(Method, Pattern)`、同层异名参数与非末段通配符；查表采用短深度 DFS 回溯，仅在命中完整路径且 `hasAnyMethod() == true` 的终结节点停在 `405 + Allow`（纯中间节点继续回溯），执行精确尾斜杠匹配并强制 `*filepath` 捕获非空（长度 `>= 1`）。
- [ ] 路由表与全局中间件链仅允许在 `Server::start()` 前注册，启动线程前调用 `freeze()` 冻结为运行期只读（冻结后再修改直接拒绝），实现多线程零锁零原子分发；内部统一收敛单一 `Handler = std::function<void(RequestContext&)>` 并提供 7 个 HTTP 方法便捷注册接口；未显式注册 `HEAD` 时自动回退至同路径 `GET` 并列入 `405` 的 `Allow` 头；`OPTIONS *` 在路径树前单独返回 `204` + 支持方法 `Allow`。
- [ ] `RequestContext` 聚合自持有 `HttpRequest`、`HttpResponse`、`RouteParams`、轻量字符串键值 `attributes` 与 `isCancelled()` 探针；路由消费未解码 `rawPath()`，仅对 `:name` 参数执行单次纯百分号解码（非法 `%XX`/`%00` 留归属 Loop 走全局链返 `400`），`*filepath` 原样透传。
- [ ] 单一全局洋葱中间件链使用栈上不可拷贝的 `Next&` 驱动（热路径零堆分配，单层误二次调用在 Debug 断言、Release 静默 no-op），写完响应不调用 `next()` 即无异常短路。
- [ ] `CorsMiddleware` 在启动期 fail-fast 校验 `allowCredentials == true` 时所有允许/暴露列表严禁包含 `"*"`，运行时动态回显白名单匹配的 `Origin` 并向 `Vary` 追加 `Origin` 而不覆盖已有值，仅对同时含 `OPTIONS`、`Origin` 与 `Access-Control-Request-Method` 的预检短路并大小写不敏感校验 `Access-Control-Request-Headers`，通过返 `204` 失败返 `403`。
- [ ] 全面覆盖 DFS 回溯与 `405`、尾斜杠、`:param`/`*filepath` 解码边界、`HEAD` 回退、`OPTIONS *`、不可拷贝 `Next&` 与 CORS 校验的 `unit` 和 loopback `integration` 测试通过 `asan-ubsan` 与 `tsan`。
