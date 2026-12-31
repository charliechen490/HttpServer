# 2. HTTP/1.1 报文、路由与洋葱中间件

<a id="http-message-and-parser"></a>
## HTTP/1.1 增量解析与报文模型

### 问题

TCP 是字节流，单个 HTTP 请求可能分十次 `read` 到达，也可能在 Keep-Alive 长连接上与下一个请求粘连在一起。若直接将解析结果的 `std::string_view` 指向连接输入缓冲，一旦请求[卸载到 Worker Pool](04-concurrency-and-shutdown.md#worker-pool-and-offload-quota) 或缓冲发生扩容，视图立即悬空。此外，大小写敏感的 Header 映射、未校验的 `Content-Length` 与 `Transfer-Encoding` 共存，都会引发请求走私与 Keep-Alive 串包漏洞。

### 概念：自持有报文与增量防走私解析

框架将 HTTP/1.1 协议层拆分为四个正交组件，全部构建在 [Connection](01-overview-and-reactor.md#connection-and-connid) 接收的明文字节之上：

- **[`HeaderMap`](../api/http.md#headermap)**：扁平的 ASCII 小写归一化 Header 容器，保留插入顺序，支持同名多值字段（如多个 `Cookie` 或 `Set-Cookie`）。写入口 `set()` / `add()` 返回 `[[nodiscard]] bool`，严格拒绝非法字段名、冒号前空白及含 `\r`/`\n` 的注入值。
- **[`HttpParser`](../api/http.md#httpparser)**：增量消费[用户态 Buffer](03-transport-and-tls.md#user-space-buffer)（[`Buffer`](../api/net.md#buffer)）的状态机。扫描阶段用零拷贝 `std::string_view`，物化阶段写入完全自持有的 [`HttpRequest`](../api/http.md#httprequest)，与连接缓冲零生命周期耦合。解析器完整支持增量 `chunked` 解码、`Expect: 100-continue` 与严格防走私校验，单次解析返回 [`ParseOutcome`](../api/http.md#parseoutcome)（含 [`ParseStatus`](../api/http.md#parsestatus) 与错误 [`HttpStatus`](../api/http.md#httpstatus)）。Keep-Alive 复用前调用 `reset()` 以值语义清空全部字段。
- **URL 编解码边界**：[`HttpRequest`](../api/http.md#httprequest) 保留未解码的 `rawTarget()` / `rawPath()` / `rawQuery()`。Query 参数通过 [`parseQueryString`](../api/http.md#parsequerystring) 与 [`decodeQueryComponent`](../api/http.md#decodequerycomponent) 惰性解码（`+` 转空格）。路径段仅在路由匹配阶段由 [`decodePathPercent`](../api/http.md#decodepathpercent) 做纯 RFC 3986 百分号解码（保留 `+`，拒绝 `%00` 与截断 `%XX`），避免双重解码。
- **[`HttpResponse`](../api/http.md#httpresponse)**：默认版本为 [`HttpVersion::kHttp11`](../api/http.md#httpversion)，默认状态为 [`HttpStatus::kOk`](../api/http.md#httpstatus)。调用 `serializeTo()` 时，框架统一托管 `Connection`、`Transfer-Encoding` 与四级 `Content-Length` 规则（`1xx`/`204`、`304`、`HEAD` 与普通响应）。业务代码可通过 `setCloseConnection(true)` 单向要求发完即关。

### 示例

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/http/http_parser.h"
#include "httpserver/http/http_response.h"
#include "httpserver/net/buffer.h"

bool parseAndSerialize() {
```

</details>

```cpp
    httpserver::Buffer in;
    in.append("GET /search?q=c%2B%2B+http HTTP/1.1\r\nHost: example.com\r\n\r\n");

    httpserver::HttpParser parser;
    const httpserver::ParseOutcome outcome = parser.parse(in);
    if (outcome.status != httpserver::ParseStatus::kComplete) {
        return false;
    }

    httpserver::HttpRequest req = parser.takeRequest();
    const auto q = req.queryParam("q"); // "c++ http"

    httpserver::HttpResponse resp;
    resp.setStatus(httpserver::HttpStatus::kOk);
    if (!resp.setHeader("Content-Type", "text/plain; charset=utf-8")) {
        return false;
    }
    resp.setBody(std::string(q.value_or("")));

    httpserver::Buffer out;
    resp.serializeTo(out, req.method(), req.keepAlive());
    return !out.empty();
}
```

<details>
<summary>深入细节：防请求走私与长度上限不变量</summary>

- 同时存在 `Transfer-Encoding` 与 `Content-Length`、重复或逗号分隔的 `Content-Length`、裸 `\n` 换行、折行头（obs-fold）及未知传输编码一律返回 `400 Bad Request` 并关闭连接。
- 请求体初始内存预留封顶为 `min(Content-Length, 64 KiB)`，防止慢速大 `Content-Length` 声明触发内存放大。
- [`HttpParserLimits`](../api/http.md#httpparserlimits) 受启动期校验约束：`maxRequestLineBytes < maxHeaderBytes`。关于解析上限与读水位、TLS 余量的跨层校验，见 [Memory BIO TLS 1.2/1.3 与关闭语义](03-transport-and-tls.md#memory-bio-tls)。

</details>

请求物化为自持有的 [`HttpRequest`](../api/http.md#httprequest) 后，进入无锁路由匹配：[RequestContext 与 Segment Trie 路由](#request-context-and-router)。

---

<a id="request-context-and-router"></a>
## RequestContext 与 Segment Trie 路由

### 问题

用正则数组线性扫描路由在规则增多后性能下滑，且贪心匹配容易把“路径存在但方法不对”的请求误判为 `404` 而不是 `405 Method Not Allowed`。同时，路由处理器还需要一个不靠异常、不靠 RTTI 的容器来携带请求、响应、路径参数与自定义属性。

### 概念：RequestContext 与路径优先 Segment Trie

- **[`RequestContext`](../api/http.md#requestcontext)**：单次请求的可移动（不可拷贝）上下文，聚合 [`HttpRequest`](../api/http.md#httprequest)、[`HttpResponse`](../api/http.md#httpresponse)、自持有路径参数 [`RouteParams`](../api/http.md#routeparams)、字符串属性包 [`Attributes`](../api/http.md#attributes)、[协作取消](04-concurrency-and-shutdown.md#worker-pool-and-offload-quota)查询 `isCancelled()` 及 [Session](05-session-and-observability.md#sharded-session-and-cookie) 辅助接口。所有路由处理器统一为 [`Handler`](../api/http.md#handler) 签名 `void(RequestContext&)`。
- **[`Router`](../api/router-and-middleware.md#router)**：路径优先的 Segment Trie 路由树。每一层按严格优先级匹配：`静态段 > :param > *filepath`。注册期自动检测路径与参数名冲突并 fail-fast；启动前[冻结](01-overview-and-reactor.md#server-lifecycle-and-freeze)为只读结构，运行期 `match()` 零锁、零原子操作。
  - 终结节点已注册其他方法时，精确返回 [`MatchKind::kMethodNotAllowed`](../api/router-and-middleware.md#matchkind) 并附带标准 `Allow` 头；纯中间节点则继续回溯。
  - 未显式注册 `HEAD` 但存在同路径 `GET` 时自动回退到 `GET`（并在序列化期省略响应体），`Allow` 头自动包含 `HEAD`。
  - `OPTIONS *` 在路径树之外独立匹配为 [`MatchKind::kOptionsAsterisk`](../api/router-and-middleware.md#matchkind)。
  - `:param` 参数在匹配时执行单次 [`decodePathPercent`](../api/http.md#decodepathpercent)，遇到非法百分号编码返回 [`MatchKind::kBadRequest`](../api/router-and-middleware.md#matchkind)（`400`）；`*filepath` 则原样透传给下游（例如[安全静态文件服务](04-concurrency-and-shutdown.md#static-file-security)）。
  - 每条路由通过 [`ExecMode`](../api/router-and-middleware.md#execmode) 指定执行位置：默认 [`ExecMode::kIoLoop`](../api/router-and-middleware.md#execmode) 在归属 Sub Loop 同步运行，阻塞或计算密集型路由可指定 [`ExecMode::kWorkerPool`](../api/router-and-middleware.md#execmode) 卸载至 [Worker Pool](04-concurrency-and-shutdown.md#worker-pool-and-offload-quota)。

### 示例

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/router/router.h"

bool matchRoutes() {
```

</details>

```cpp
    httpserver::Router router;
    std::string err;

    if (!router.Get(
            "/items/:id",
            [](httpserver::RequestContext& ctx) {
                const auto id = ctx.params.get("id").value_or("");
                ctx.response.setBody(std::string(id));
            },
            httpserver::ExecMode::kIoLoop,
            &err)) {
        return false;
    }

    router.freeze();

    const httpserver::RouteMatch hit = router.match(httpserver::HttpMethod::kGet, "/items/a%2Bb");
    if (hit.kind != httpserver::MatchKind::kMatched) {
        return false;
    }
    // hit.params.get("id") == "a+b"

    const httpserver::RouteMatch wrongMethod =
        router.match(httpserver::HttpMethod::kPost, "/items/42");
    return wrongMethod.kind == httpserver::MatchKind::kMethodNotAllowed;
}
```

路由定位到目标 [`RouteEndpoint`](../api/router-and-middleware.md#routeendpoint) 后，请求穿过全局中间件洋葱链：[无异常洋葱中间件与 CORS](#onion-middleware-and-cors)。

---

<a id="onion-middleware-and-cors"></a>
## 无异常洋葱中间件与 CORS

### 问题

许多框架用抛出异常来短路中间件，这在 C++ 热路径上既有性能开销，又会混淆业务短路与真实错误。若中间件链每次请求都构造 `std::function` 闭包链，还会在高并发下产生大量堆分配。

### 概念：零堆分配洋葱链与 Fetch 合规 CORS

- **[`MiddlewareChain`](../api/router-and-middleware.md#middlewarechain)**：单一全局洋葱链，支持类实例 [`Middleware`](../api/router-and-middleware.md#middleware) 与回调 [`MiddlewareFn`](../api/router-and-middleware.md#middlewarefn)。启动前调用 `freeze()` 逐一运行 [`Middleware::validate()`](../api/router-and-middleware.md#middleware)，运行期只读零锁执行。
- **[`Next`](../api/router-and-middleware.md#next)**：栈上分配、不可拷贝、不可移动的推进器，热路径零堆分配且内置单层防重入保护。中间件调用 `next()` 前为前置逻辑，之后为后置逻辑；直接写入 `ctx.response` 并 `return`（不调用 `next()`）即可无异常短路。
- **[`CorsMiddleware`](../api/router-and-middleware.md#corsmiddleware)**：内置 Fetch 规范 CORS 中间件，通过 [`CorsConfig`](../api/router-and-middleware.md#corsconfig) 配置：
  - `allowCredentials == true` 时，启动校验禁止所有 allow/expose 列表出现通配符 `*`。
  - 运行期动态回显命中的 `Origin`，并增量追加 `Vary` 而不覆盖已有值。
  - 仅当请求同时满足 `OPTIONS`、`Origin` 与 `Access-Control-Request-Method` 三要素时判定为预检并短路返回 `204` 或 `403`。

### 示例

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/middleware/cors_middleware.h"
#include "httpserver/net/server.h"

bool setupMiddleware(httpserver::Server& server) {
```

</details>

```cpp
    // 1. 注册自定义请求 ID 中间件
    if (!server.use([](httpserver::RequestContext& ctx, httpserver::Next& next) {
            ctx.attributes.set("req_id", "req-001");
            next();
            (void)ctx.response.setHeader("X-Request-Id", "req-001");
        })) {
        return false;
    }

    // 2. 注册内置 CORS 中间件（配置合法性在 create 与 start 期双重校验）
    httpserver::CorsConfig corsCfg;
    corsCfg.allowedOrigins = {"https://app.example.com"};
    corsCfg.allowedHeaders = {"Content-Type", "Authorization"};
    corsCfg.allowCredentials = true;
    corsCfg.maxAgeSeconds = 600;

    std::string err;
    auto cors = httpserver::CorsMiddleware::create(std::move(corsCfg), &err);
    return cors && server.use(std::move(cors));
}
```

### 下一步

应用层报文与路由已就绪，下一章深入网络字节如何经由用户态缓冲与传输层进入协议解析：[3. Buffer、无 socket Transport 与 TLS 1.2/1.3](03-transport-and-tls.md)。
