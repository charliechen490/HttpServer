# Reference：路由与中间件

本页记录 Segment Trie 路由器、零堆分配洋葱中间件链以及内置 CORS 与访问日志中间件的全部公开导出。

---

## ExecMode

```cpp signature
#include "httpserver/router/router.h"

enum class ExecMode : std::uint8_t {
    kIoLoop = 0,
    kWorkerPool,
};
```

路由执行模式枚举：`kIoLoop` 在归属 Sub Loop 同步执行（默认）；`kWorkerPool` 将整条洋葱中间件链与目标处理器一并卸载至有界 Worker Pool 执行。两种模式下，中间件或处理器抛出的异常都会被框架隔离：已写入的响应内容被丢弃，客户端收到通用 `500 Internal Server Error` 并关闭当前连接，事件循环与其他连接不受影响。

相关概念：[RequestContext 与 Segment Trie 路由](../learn/02-http-and-routing.md#request-context-and-router)、[Worker Pool、Offload Quota 与协作式取消](../learn/04-concurrency-and-shutdown.md#worker-pool-and-offload-quota)。

---

## RouteEndpoint

```cpp signature
#include "httpserver/router/router.h"

struct RouteEndpoint {
    Handler handler;
    ExecMode execMode = ExecMode::kIoLoop;
};
```

注册在路由树终结节点上的处理器与执行模式对。

相关概念：[RequestContext 与 Segment Trie 路由](../learn/02-http-and-routing.md#request-context-and-router)。

---

## MatchKind

```cpp signature
#include "httpserver/router/router.h"

enum class MatchKind : std::uint8_t {
    kMatched = 0,
    kOptionsAsterisk,
    kMethodNotAllowed,
    kNotFound,
    kBadRequest,
};
```

`Router::match()` 的匹配分类结果：

- `kMatched`：命中有效路由端点。
- `kOptionsAsterisk`：命中 `OPTIONS *` 请求。
- `kMethodNotAllowed`：路径存在但当前方法未注册（配套 `allowHeader`）。
- `kNotFound`：无匹配路径。
- `kBadRequest`：`:param` 路径段百分号解码失败（非法 `%XX` 或 `%00`）。

相关概念：[RequestContext 与 Segment Trie 路由](../learn/02-http-and-routing.md#request-context-and-router)。

---

## RouteMatch

```cpp signature
#include "httpserver/router/router.h"

struct RouteMatch {
    MatchKind kind = MatchKind::kNotFound;
    const RouteEndpoint* endpoint = nullptr;
    RouteParams params;
    std::string allowHeader;
    bool usedHeadFallback = false;
};
```

`Router::match()` 返回的匹配详情。

- `endpoint`：仅当 `kind == MatchKind::kMatched` 时非空，指向冻结路由树中的只读端点。
- `params`：提取并自持有的路径参数（`:name` 已单次解码，`*filepath` 原样透传）。
- `allowHeader`：用于 `405 Method Not Allowed` 或 `OPTIONS *` 的 `Allow` 头值。
- `usedHeadFallback`：未显式注册 `HEAD` 而回退至同路径 `GET` 时为 `true`。

相关概念：[RequestContext 与 Segment Trie 路由](../learn/02-http-and-routing.md#request-context-and-router)。

---

## Router

```cpp signature
#include "httpserver/router/router.h"

class Router {
public:
    Router();
    ~Router();

    [[nodiscard]] bool addRoute(HttpMethod method,
                                std::string_view pattern,
                                Handler handler,
                                ExecMode execMode = ExecMode::kIoLoop,
                                std::string* errorOut = nullptr);
    [[nodiscard]] bool Get(std::string_view pattern, Handler handler,
                           ExecMode execMode = ExecMode::kIoLoop, std::string* errorOut = nullptr);
    [[nodiscard]] bool Head(std::string_view pattern, Handler handler,
                            ExecMode execMode = ExecMode::kIoLoop, std::string* errorOut = nullptr);
    [[nodiscard]] bool Post(std::string_view pattern, Handler handler,
                            ExecMode execMode = ExecMode::kIoLoop, std::string* errorOut = nullptr);
    [[nodiscard]] bool Put(std::string_view pattern, Handler handler,
                           ExecMode execMode = ExecMode::kIoLoop, std::string* errorOut = nullptr);
    [[nodiscard]] bool Delete(std::string_view pattern, Handler handler,
                              ExecMode execMode = ExecMode::kIoLoop, std::string* errorOut = nullptr);
    [[nodiscard]] bool Options(std::string_view pattern, Handler handler,
                               ExecMode execMode = ExecMode::kIoLoop, std::string* errorOut = nullptr);
    [[nodiscard]] bool Patch(std::string_view pattern, Handler handler,
                             ExecMode execMode = ExecMode::kIoLoop, std::string* errorOut = nullptr);

    void freeze() noexcept;
    [[nodiscard]] bool freeze(std::size_t workerThreads, std::string* errorOut = nullptr);
    bool isFrozen() const noexcept;
    bool hasWorkerPoolRoutes() const noexcept;

    RouteMatch match(HttpMethod method, std::string_view rawPath) const;
};
```

路径优先 Segment Trie 路由器（优先级 `static > :param > *filepath`），可移动、不可拷贝。

- **注册期校验**：冲突路径、同名位置不同参数名、非末段通配符或冻结后注册均返回 `false` 并写入 `errorOut`。
- **`freeze(workerThreads, errorOut)`**：若存在 `ExecMode::kWorkerPool` 路由但 `workerThreads == 0` 则 fail-fast 返回 `false`。
- **`match(method, rawPath)`**：冻结后严格只读、零锁、零原子操作，可由多个 Sub Loop 并发调用；遍历与回溯阶段使用栈上固定容量小缓冲暂存路径参数捕获（超出栈容量时自动回退堆存储）。

相关概念：[RequestContext 与 Segment Trie 路由](../learn/02-http-and-routing.md#request-context-and-router)。

---

## Next

```cpp signature
#include "httpserver/middleware/middleware.h"

class Next {
public:
    Next(const Next&) = delete;
    Next& operator=(const Next&) = delete;
    Next(Next&&) = delete;
    Next& operator=(Next&&) = delete;

    void operator()();
};
```

栈上分配、不可拷贝、不可移动的洋葱中间件链推进器。调用 `next()` 将控制权移交给下一层中间件或终结 `Handler`；单层内重复调用会被防重入保护忽略。

相关概念：[无异常洋葱中间件与 CORS](../learn/02-http-and-routing.md#onion-middleware-and-cors)。

---

## Middleware

```cpp signature
#include "httpserver/middleware/middleware.h"

class Middleware {
public:
    virtual ~Middleware() = default;

    virtual bool validate(std::string* errorOut = nullptr) const;
    virtual void handle(RequestContext& ctx, Next& next) const = 0;
};
```

全局中间件接口。所有实例会在多个 Sub Loop 与 Worker Pool 线程上并发执行，实现必须无状态或线程安全。`validate()` 在 `MiddlewareChain::validate()` / `freeze()` / `Server::start()` 期间调用以提前暴露配置错误。

相关概念：[无异常洋葱中间件与 CORS](../learn/02-http-and-routing.md#onion-middleware-and-cors)。

---

## MiddlewareFn

```cpp signature
#include "httpserver/middleware/middleware.h"

using MiddlewareFn = std::function<void(RequestContext&, Next&)>;
```

轻量函数式中间件签名，可通过 `MiddlewareChain::use()` 或 `Server::use()` 直接注册。

相关概念：[无异常洋葱中间件与 CORS](../learn/02-http-and-routing.md#onion-middleware-and-cors)。

---

## MiddlewareChain

```cpp signature
#include "httpserver/middleware/middleware.h"

class MiddlewareChain {
public:
    [[nodiscard]] bool use(std::shared_ptr<Middleware> middleware);
    [[nodiscard]] bool use(MiddlewareFn fn);

    [[nodiscard]] bool validate(std::string* errorOut = nullptr) const;
    [[nodiscard]] bool freeze(std::string* errorOut = nullptr);

    bool isFrozen() const noexcept;
    std::size_t size() const noexcept;
    bool empty() const noexcept;

    void execute(RequestContext& ctx, const Handler& terminal) const;
};
```

单一全局洋葱中间件链。

- **`use()`**：在冻结前按注册顺序追加中间件；空指针、空函数或冻结后调用返回 `false`。
- **`validate()` / `freeze()`**：依次调用所有中间件的 `validate()`，全部通过后锁定为只读态。
- **`execute(ctx, terminal)`**：冻结后零锁、零原子操作、零堆分配地执行整条洋葱链与 `terminal` 处理器。

相关概念：[无异常洋葱中间件与 CORS](../learn/02-http-and-routing.md#onion-middleware-and-cors)。

---

## CorsConfig

```cpp signature
#include "httpserver/middleware/cors_middleware.h"

struct CorsConfig {
    std::vector<std::string> allowedOrigins;
    std::vector<std::string> allowedMethods{"GET", "HEAD", "POST", "PUT", "DELETE", "PATCH"};
    std::vector<std::string> allowedHeaders;
    std::vector<std::string> exposeHeaders;
    bool allowCredentials = false;
    std::optional<std::uint32_t> maxAgeSeconds;
};
```

`CorsMiddleware` 的跨域策略配置。当 `allowCredentials == true` 时，`allowedOrigins`、`allowedMethods`、`allowedHeaders` 与 `exposeHeaders` 均不允许包含 `"*"`。

相关概念：[无异常洋葱中间件与 CORS](../learn/02-http-and-routing.md#onion-middleware-and-cors)。

---

## CorsMiddleware

```cpp signature
#include "httpserver/middleware/cors_middleware.h"

class CorsMiddleware final : public Middleware {
public:
    static bool validateConfig(const CorsConfig& config, std::string* errorOut = nullptr);
    static std::shared_ptr<CorsMiddleware> create(CorsConfig config,
                                                  std::string* errorOut = nullptr);

    explicit CorsMiddleware(CorsConfig config);

    bool validate(std::string* errorOut = nullptr) const override;
    void handle(RequestContext& ctx, Next& next) const override;
};
```

Fetch 规范 CORS 中间件。

- **`create()` / `validateConfig()` / `validate()`**：严格拦截 `allowCredentials == true` 与通配符 `*` 共存以及非法头字符。
- **`handle()`**：动态回显命中的 `Origin` 并增量追加 `Vary`；仅对三要素齐全的预检请求（`OPTIONS` + `Origin` + `Access-Control-Request-Method`）短路返回 `204` 或 `403`。

相关概念：[无异常洋葱中间件与 CORS](../learn/02-http-and-routing.md#onion-middleware-and-cors)。

---

## AccessLogMiddleware

```cpp signature
#include "httpserver/middleware/access_log_middleware.h"

class AccessLogMiddleware final : public Middleware {
public:
    explicit AccessLogMiddleware(std::shared_ptr<AsyncLogger> logger,
                                 LogLevel level = LogLevel::kInfo) noexcept;

    bool validate(std::string* errorOut = nullptr) const override;
    void handle(RequestContext& ctx, Next& next) const override;
};
```

可选的全局访问日志中间件。跨 `next()` 使用 `steady_clock` 测量请求耗时，对路径等字段执行 `sanitizeLogField()` 清洗，并对双引号包裹字段（`ua="..."`）同时转义反斜杠 `\` 与双引号 `"` 以阻断引号闭合与字段注入；下游抛出未处理异常时仍会记录一条 `status=500` 的访问日志再重新抛出给异常隔离层（不漏记也不重复输出）。`logger` 为空时 `validate()` 返回 `false`。

相关概念：[双缓冲异步日志 AsyncLogger](../learn/05-session-and-observability.md#async-logger)。
