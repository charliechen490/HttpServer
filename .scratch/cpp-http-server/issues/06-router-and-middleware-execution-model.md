# 只读无锁路由树与无异常洋葱中间件链设计

Type: grilling
Label: wayfinder:grilling
Status: resolved
Blocked by: 03, 05
Blocking-Links: [Reactor 并发架构、线程归属模型与连接生命周期安全设计](./03-reactor-concurrency-and-thread-ownership.md), [HTTP/1.1 增量解析状态机、报文零拷贝边界与协议安全防御](./05-http11-parser-and-message-model.md)

## Question

结合 [Reactor 并发架构、线程归属模型与连接生命周期安全设计](./03-reactor-concurrency-and-thread-ownership.md)（同步 I/O 线程执行 vs 工作线程池执行）与 [HTTP/1.1 增量解析状态机、报文零拷贝边界与协议安全防御](./05-http11-parser-and-message-model.md) 的报文契约，对照 `docs/reference/kama-pitfalls.md` 第 2、3 节敲定路由与中间件设计：

1. **路由数据结构与路径参数提取**：摒弃参考项目线性扫描 `std::regex` 且把参数硬编码为 `param1` 的做法，采用分段前缀树（Radix Tree / Segment Trie）还是"静态哈希表 + 编译期/注册期分段模式匹配"？如何保留 `:id` / `*filepath` 等真实参数名、避免匹配时整份拷贝 `HttpRequest`，并正确区分 `404 Not Found` 与 `405 Method Not Allowed`（含 `Allow` 响应头）？
2. **启动期注册与运行期只读无锁并发契约**：如何通过生命周期状态（如 `Server::start()` 冻结路由表与中间件链，禁止运行期动态写路由）从根源上实现多线程高并发请求下的**零锁路由分发**？是否仍保留面向对象 `RouterHandler` 与函数对象 `std::function` 双注册接口，还是统一收敛？
3. **无异常中间件控制流与合规 CORS**：彻底废除 `throw HttpResponse` 异常短路后，中间件采用标准洋葱模型 `next(ctx)` 还是显式枚举返回值（`Continue` / `ShortCircuit`）？内置 `CorsMiddleware` 如何严格校验请求 `Origin` 白名单、正确处理 `OPTIONS` 预检、动态回显 `Vary: Origin` 并遵守 `allowCredentials` 与 `*` 互斥规范？

## Answer

经两轮访谈与跨票据边界复核，只读无锁路由树与无异常洋葱中间件链架构契约收敛如下（本票据不新增 `GLOSSARY.md` 条目与 ADR）：

1. **路径优先分段前缀树（Segment Trie）、DFS 回溯与 `404`/`405` 精确判定**：
   - 采用**路径优先的 Segment Trie**：节点按 `/` 分段组织，同层匹配优先级固定为 **静态段（exact） > 参数段（`:name`） > 末段通配（`*filepath`，仅允许出现在最后一段）**；每个终结节点持有固定长度 `std::array<std::optional<RouteEndpoint>, kMethodCount>`（按 `HttpMethod` 索引），一次查找同时完成路由分发、参数名提取与 `404` / `405`（含精确 `Allow` 头）判定。
   - **注册期 fail-fast 冲突校验**：重复注册同一 `(Method, Pattern)`、同层注册异名参数段（如 `/users/:id/posts` 与 `/users/:uid/profile`）、或 `*wildcard` 不在末段均在注册期拒绝。
   - **短深度 DFS 回溯与 `405` 终止边界**：查找按 `static > :param > *wildcard` 执行短深度 DFS 回溯，解决诸如同时注册 `/users/me/settings` 与 `/users/:id/profile` 时请求 `/users/me/profile` 贪心误报 `404` 的问题；**严格区分“有注册方法的终结节点（`hasAnyMethod() == true`）”与“纯中间节点（`hasAnyMethod() == false`）”**——仅当高优先级分支命中完整路径且 `hasAnyMethod() == true` 时停止回溯（方法未注册则直接返 `405 Method Not Allowed` + `Allow`，不降级回溯至低优先级参数/通配节点）；若停在纯中间节点（如同时注册 `GET /users/me/profile` 与 `POST /users/:id`，请求 `POST /users/me` 到达无方法的静态 `me`），必须继续回溯以命中 `:id`。
   - **尾斜杠与 `*filepath` 非空边界**：首版采用精确路径匹配（不做隐式 301 重定向或折叠），切段时显式保留尾斜杠语义（`/` 直接映射根节点，`/users` 与 `/users/` 视为不同路径）；`*filepath` 显式校验 `captured.size() >= 1`，确保 `/static` 与 `/static/` 不会误捕获为空串（首页 `/` → `/index.html` 由路由显式映射）。

2. **运行期只读冻结无锁契约与单一 `Handler` 接口收敛**：
   - **生命周期冻结零锁共享**：路由与中间件仅允许在 `Server::start()` 之前注册；`Server::start()` 在拉起 **Sub Loop** 与 **Worker Pool** 线程前调用 `freeze()` 将路由树与中间件链冻结为运行期只读（immutable），依靠线程启动的 happens-before 语义保障多线程运行期**零锁、零原子开销**读取；冻结后再注册直接报错拒绝。
   - **启动期 `WorkerPool` 配置校验**：`freeze()` / `Server::start()` 校验若 `workerThreads == 0` 且存在任何 `ExecMode::WorkerPool` 路由，直接 **fail-fast** 启动失败（严禁静默降级至 I/O 线程，对齐票据 `03`）。
   - **Handler 接口统一收敛**：废除参考项目四套冗余映射表与独立 OOP 处理器表，内部统一收敛为单一 `Handler = std::function<void(RequestContext&)>`（附 `ExecMode`，默认 `ExecMode::IoLoop`）；对外提供 `addRoute(method, pattern, handler, execMode)` 及 `Get`/`Post`/`Put`/`Delete`/`Patch`/`Head`/`Options` 7 方法便捷注册接口。

3. **`RequestContext` 载体、路径参数解码边界、`HEAD` 回退与 `OPTIONS *`**：
   - **`RequestContext` 零拷贝与跨线程生命周期隔离**：聚合 `HttpRequest`、`HttpResponse`、`RouteParams`（键值均存自持有 `std::string`，严禁指向 `Buffer` 或临时串的 `string_view`）与轻量字符串键值 `attributes`（`std::vector<std::pair<std::string, std::string>>`，无 `std::any`/RTTI/异常；`Session` 强类型字段留待 Session 决策票落定时再补充，避免提前引入前向声明）。
   - **协作式取消探针重绑定**：`RequestContext::isCancelled()` 在 `IoLoop` 路径绑定只读局部/连接关闭标志（热路径零堆分配）；一旦卸载至 **Worker Pool**，**必须重绑定到任务自持有的独立 `std::atomic<bool>` / `StopToken`**，严禁携带指向 **Connection** 的裸指针跨线程。
   - **单一解码归属（防二次解码）**：路由匹配消费票据 `05` 移交的未解码 `rawPath()`，**仅对 `:name` 参数段执行单次纯百分号解码**（严禁将 `+` 转空格；含非法 `%XX`/`%00` 时绝不卸载到 `WorkerPool`，直接在 **Sub Loop** 上将终结处理替换为 `400 Bad Request` 并经全局中间件链返回）；对 `*filepath` 通配捕获**保留原始未解码切片原样透传**给 `StaticFileHandler`（由其执行唯一的单次解码与逐段 `openat(O_NOFOLLOW | O_NONBLOCK)`）。
   - **`HEAD` 自动回退与 `OPTIONS *`**：未显式注册 `HEAD` 时自动回退到同路径 `GET` Handler（序列化层抑制 body 并保留 `Content-Length`），支持显式注册 `HEAD` 覆盖，且 `405` 的 `Allow` 头自动包含隐式 `HEAD`；`OPTIONS *` 在进入 Segment Trie 前单独分支处理，默认返回 `204 No Content` + 支持方法集合 `Allow` 头（不污染路径树）。

4. **无异常洋葱中间件链、不可拷贝 `Next&` 与整链同栈卸载**：
   - **首版单一全局中间件链**：不做路由组与局部中间件静态展开（局部前缀鉴权由中间件内判断路径或轻量包装 Handler 实现），保持冻结模型最简。
   - **热路径零堆分配的洋葱模型**：彻底废除 `throw HttpResponse` 与冗余 `nextMiddleware_` 指针，采用轻量栈上结构体 `Next`（持有中间件切片指针、当前下标、`RequestContext&`、终结 `Handler*` 与单层一次性推进守卫）且**禁用拷贝构造/拷贝赋值**，中间件签名定为 **`void handle(RequestContext& ctx, Next& next)`**——短路只需写完 `ctx.response` 直接 `return` 不调 `next()`；若单层内误二次调用 `next()`，Debug 触发 `assert`、Release 静默 no-op，彻底杜绝通过拷贝 `Next` 绕过单次推进护栏。
   - **先无锁匹配判定 `ExecMode`，`WorkerPool` 整链同栈卸载**：**Sub Loop** 先执行无锁只读路由匹配判定 `ExecMode`——`ExecMode::IoLoop`（含未匹配 `404`/`405`、`:param` 解码失败 `400`、普通 `OPTIONS` 预检）在 **Sub Loop** 同步跑完整个全局洋葱链 + 终结分发；`ExecMode::WorkerPool` 申请 **Offload Quota** 后将**整条全局洋葱链 + 匹配 Handler** 整体移交 **Worker Pool** 同栈同步执行再回投结果（避免 `before`/`after` 跨线程撕裂与协程状态机）。
   - **中间件线程安全契约**：全局中间件会并发运行于多个 **Sub Loop** 与 **Worker Pool** 线程，所有中间件实例必须**无状态或内部线程安全**。

5. **Fetch 合规 `CorsMiddleware` 与启动期防误配**：
   - **启动期 fail-fast 校验**：当 `allowCredentials == true` 时，`allowedOrigins`、`allowedMethods`、`allowedHeaders` 与 `exposeHeaders` 均**严禁包含通配符 `"*"`**，违者启动期立即失败。
   - **非 CORS 透传与动态 `Origin` 回显**：请求不含 `Origin` 直接调 `next()`；含 `Origin` 时按白名单校验，命中则动态回显精确 `Origin`（仅 `!allowCredentials` 下通配允许输出 `*`）、按需附加 `Access-Control-Allow-Credentials: true` 与 `Access-Control-Expose-Headers`，并向 `Vary` 追加 `Origin`（保留已有 `Vary` 值不覆盖）。
   - **精准预检短路**：仅对同时满足 `OPTIONS` + 含 `Origin` + 含 `Access-Control-Request-Method` 的请求执行预检短路（不落入下游路由避免误触 `405`）；校验 `Origin`、目标方法与请求头（`Access-Control-Request-Headers` 按**大小写不敏感**比对）均通过时返回 `204 No Content` + `Access-Control-Allow-*` + `Access-Control-Max-Age` + `Vary: Origin, Access-Control-Request-Method, Access-Control-Request-Headers`；不通过则短路返回 `403 Forbidden`（不附允许头）。普通无预检头 `OPTIONS` 透传 `next()`。
