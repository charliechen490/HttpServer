# Reference：HTTP/1.1 报文、解析器、上下文与静态文件

本页记录 HTTP 基础类型、Header 容器、URL 编解码、请求/响应模型、增量解析器、请求上下文与安全静态文件处理器的全部公开导出。

---

## HttpMethod

```cpp signature
#include "httpserver/http/http_types.h"

enum class HttpMethod : std::uint8_t {
    kUnknown = 0,
    kGet,
    kHead,
    kPost,
    kPut,
    kDelete,
    kOptions,
    kPatch,
};
```

受支持的 7 种 HTTP 方法枚举，外加 `kUnknown` 表示未识别或未初始化方法（解析器对未知方法返回 `501 Not Implemented`）。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## HttpVersion

```cpp signature
#include "httpserver/http/http_types.h"

enum class HttpVersion : std::uint8_t {
    kUnknown = 0,
    kHttp10,
    kHttp11,
};
```

HTTP 协议版本枚举。解析器仅接受 `HTTP/1.0` 与 `HTTP/1.1`，其他版本返回 `505 HTTP Version Not Supported`。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## HttpStatus

```cpp signature
#include "httpserver/http/http_types.h"

enum class HttpStatus : std::uint16_t {
    kContinue = 100,
    kOk = 200,
    kCreated = 201,
    kAccepted = 202,
    kNoContent = 204,
    kMovedPermanently = 301,
    kFound = 302,
    kNotModified = 304,
    kBadRequest = 400,
    kUnauthorized = 401,
    kForbidden = 403,
    kNotFound = 404,
    kMethodNotAllowed = 405,
    kRequestTimeout = 408,
    kPayloadTooLarge = 413,
    kUriTooLong = 414,
    kExpectationFailed = 417,
    kRequestHeaderFieldsTooLarge = 431,
    kInternalServerError = 500,
    kNotImplemented = 501,
    kServiceUnavailable = 503,
    kHttpVersionNotSupported = 505,
};
```

标准 HTTP 响应状态码枚举，底层值为 16 位无符号状态码整数。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## kHttpMethodCount

```cpp signature
#include "httpserver/http/http_types.h"

inline constexpr std::size_t kHttpMethodCount = 7;
```

已支持的具名 HTTP 方法总数（`GET`、`HEAD`、`POST`、`PUT`、`DELETE`、`OPTIONS`、`PATCH`），用于固定长度路由端点数组索引边界。

相关概念：[RequestContext 与 Segment Trie 路由](../learn/02-http-and-routing.md#request-context-and-router)。

---

## parseHttpMethod

```cpp signature
#include "httpserver/http/http_types.h"

HttpMethod parseHttpMethod(std::string_view text) noexcept;
```

按大小写敏感匹配将标准方法字符串（如 `"GET"`、`"HEAD"`）转换为 `HttpMethod`；未知文本返回 `HttpMethod::kUnknown`。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## httpMethodToString

```cpp signature
#include "httpserver/http/http_types.h"

std::string_view httpMethodToString(HttpMethod method) noexcept;
```

返回 `HttpMethod` 对应的大写标准名称视图；`HttpMethod::kUnknown` 返回 `"UNKNOWN"`。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## httpMethodIndex

```cpp signature
#include "httpserver/http/http_types.h"

std::optional<std::size_t> httpMethodIndex(HttpMethod method) noexcept;
```

将 7 种有效 `HttpMethod` 映射为 `0..kHttpMethodCount-1` 的紧凑索引；传入 `HttpMethod::kUnknown` 返回 `std::nullopt`。

相关概念：[RequestContext 与 Segment Trie 路由](../learn/02-http-and-routing.md#request-context-and-router)。

---

## httpMethodFromIndex

```cpp signature
#include "httpserver/http/http_types.h"

HttpMethod httpMethodFromIndex(std::size_t index) noexcept;
```

`httpMethodIndex()` 的逆映射；越界索引返回 `HttpMethod::kUnknown`。

相关概念：[RequestContext 与 Segment Trie 路由](../learn/02-http-and-routing.md#request-context-and-router)。

---

## allSupportedMethodsAllowHeader

```cpp signature
#include "httpserver/http/http_types.h"

std::string_view allSupportedMethodsAllowHeader() noexcept;
```

返回逗号分隔的全部受支持方法列表，用于 `OPTIONS *` 响应的 `Allow` 头。

相关概念：[RequestContext 与 Segment Trie 路由](../learn/02-http-and-routing.md#request-context-and-router)。

---

## httpVersionToString

```cpp signature
#include "httpserver/http/http_types.h"

std::string_view httpVersionToString(HttpVersion version) noexcept;
```

返回协议版本文本（`"HTTP/1.0"` 或 `"HTTP/1.1"`）。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## defaultReasonPhrase

```cpp signature
#include "httpserver/http/http_types.h"

std::string_view defaultReasonPhrase(HttpStatus status) noexcept;
```

返回 `HttpStatus` 对应的标准英文状态短语（如 `kOk` 对应 `"OK"`），确保状态行永远不出现空短语。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## isInformationalStatus

```cpp signature
#include "httpserver/http/http_types.h"

bool isInformationalStatus(HttpStatus status) noexcept;
```

判断状态码是否位于 `100..199` 信息类响应区间。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## HeaderMap

```cpp signature
#include "httpserver/http/header_map.h"

class HeaderMap {
public:
    using Entry = std::pair<std::string, std::string>;
    using EntryList = std::vector<Entry>;

    static bool isValidHeaderName(std::string_view name) noexcept;
    static bool isValidHeaderValue(std::string_view value) noexcept;

    [[nodiscard]] bool set(std::string_view name, std::string_view value);
    [[nodiscard]] bool add(std::string_view name, std::string_view value);

    std::optional<std::string_view> get(std::string_view name) const noexcept;
    std::vector<std::string_view> getAll(std::string_view name) const;
    bool has(std::string_view name) const noexcept;
    void remove(std::string_view name) noexcept;
    void clear() noexcept;

    std::size_t size() const noexcept;
    bool empty() const noexcept;
    const EntryList& entries() const noexcept;
};
```

ASCII 小写归一化、保留插入顺序、支持同名多值字段的扁平 Header 容器。

- **`isValidHeaderName()` / `isValidHeaderValue()`**：按 RFC 9110 `tchar` 校验字段名，并拒绝含 `\r`、`\n`、`\0` 等非法控制字符的值。
- **`set()` / `add()`**：先校验合法性并转小写；`set()` 替换所有同名旧值，`add()` 追加新值（适用于 `Set-Cookie` 等多值头）；非法输入返回 `false` 且不修改容器。
- **`get()` / `getAll()` / `has()` / `remove()`**：均大小写不敏感匹配。内部为常见高频头（如 `Host`、`Origin`、`Cookie`、`Connection`、`Content-Length`、`Transfer-Encoding`、`Expect`、`User-Agent`、`If-None-Match` 与 CORS 预检头）维护存在位掩码，未携带时以 O(1) 短路避免全表线性扫描。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## QueryParam

```cpp signature
#include "httpserver/http/url_codec.h"

using QueryParam = std::pair<std::string, std::string>;
```

单个解码后的 Query 键值对（`key`, `value`）。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## QueryParamList

```cpp signature
#include "httpserver/http/url_codec.h"

using QueryParamList = std::vector<QueryParam>;
```

保持原始出现顺序的 Query 参数列表，保留同名重复键。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## decodeQueryComponent

```cpp signature
#include "httpserver/http/url_codec.h"

std::string decodeQueryComponent(std::string_view encoded);
```

按 `application/x-www-form-urlencoded` 规则解码单个 Query 键或值：将 `+` 转换为空格并解码合法 `%XX` 十六进制序列，畸形 `%` 原样保留。与路径解码严格隔离。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## parseQueryString

```cpp signature
#include "httpserver/http/url_codec.h"

QueryParamList parseQueryString(std::string_view rawQuery);
```

将不含前导 `?` 的原始查询串解析为保序的 `QueryParamList`，跳过空段并保留重复键。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## decodePathPercent

```cpp signature
#include "httpserver/http/url_codec.h"

std::optional<std::string> decodePathPercent(std::string_view encoded);
```

执行纯 RFC 3986 路径百分号解码：原样保留 `+`，遇到原始 NUL、截断/非十六进制 `%XX` 或 `%00` 返回 `std::nullopt`。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)、[RequestContext 与 Segment Trie 路由](../learn/02-http-and-routing.md#request-context-and-router)。

---

## HttpRequest

```cpp signature
#include "httpserver/http/http_request.h"

class HttpRequest {
public:
    HttpMethod method() const noexcept;
    void setMethod(HttpMethod method) noexcept;

    HttpVersion version() const noexcept;
    void setVersion(HttpVersion version) noexcept;

    std::string_view rawTarget() const noexcept;
    void setRawTarget(std::string target);

    std::string_view rawPath() const noexcept;
    void setRawPath(std::string path);

    std::string_view rawQuery() const noexcept;
    void setRawQuery(std::string query);

    const QueryParamList& queryParams() const;
    std::optional<std::string_view> queryParam(std::string_view key) const;
    std::vector<std::string_view> queryParamsAll(std::string_view key) const;
    bool hasQueryParam(std::string_view key) const;

    const HeaderMap& headers() const noexcept;
    HeaderMap& headers() noexcept;

    std::string_view body() const noexcept;
    std::string& mutableBody() noexcept;
    void setBody(std::string body);

    bool keepAlive() const noexcept;
    void setKeepAlive(bool keepAlive) noexcept;
};
```

完全自持有的 HTTP 请求对象，与 Connection 输入缓冲无生命周期耦合，可安全移动至 Worker Pool。

- `rawTarget()` / `rawPath()` / `rawQuery()` 保留解析出的未解码原始切片。常规解析路径上三者共享单一原始目标存储并通过偏移量切片零额外堆分配；调用 `setRawPath()` / `setRawQuery()` / `setRawTarget()` 单独修改时自动隔离覆盖，保持原有语义兼容。
- `queryParams()` / `queryParam()` / `queryParamsAll()` / `hasQueryParam()` 惰性解析并缓存 Query 参数（非并发读同步，同一请求对象应单线程访问）。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## HttpResponse

```cpp signature
#include "httpserver/http/http_response.h"

class HttpResponse {
public:
    HttpVersion version() const noexcept;
    void setVersion(HttpVersion version) noexcept;

    HttpStatus status() const noexcept;
    void setStatus(HttpStatus status) noexcept;

    const HeaderMap& headers() const noexcept;
    [[nodiscard]] bool setHeader(std::string_view name, std::string_view value);
    [[nodiscard]] bool addHeader(std::string_view name, std::string_view value);

    std::string_view body() const noexcept;
    void setBody(std::string body);

    bool closeConnection() const noexcept;
    void setCloseConnection(bool close) noexcept;

    void serializeTo(Buffer& out, HttpMethod requestMethod, bool keepAlive) const;
};
```

HTTP 响应对象，默认 `HttpVersion::kHttp11` 与 `HttpStatus::kOk`。

- **`setHeader()` / `addHeader()`**：委托 `HeaderMap` 校验头名与头值，非法输入返回 `false`。
- **`setCloseConnection(true)`**：单向降级标志，要求发完本响应后关闭 Connection（传入 `false` 不会撤销已设置的关闭要求）。
- **`serializeTo(out, requestMethod, keepAlive)`**：写入状态行、由框架托管的 `Connection` / `Content-Length` 与响应体，按 RFC 9110 执行 `1xx`/`204`、`304`、`HEAD` 与普通响应四级长度规则。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## HttpParserLimits

```cpp signature
#include "httpserver/http/http_parser.h"

struct HttpParserLimits {
    std::size_t maxRequestLineBytes = 8192;
    std::size_t maxHeaderCount = 100;
    std::size_t maxHeaderBytes = 65536;
    std::size_t maxBodyBytes = 10 * 1024 * 1024;
};
```

`HttpParser` 的安全长度硬上限配置，超限时返回 `414`、`431` 或 `413`。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## ParseStatus

```cpp signature
#include "httpserver/http/http_parser.h"

enum class ParseStatus {
    kNeedMoreData,
    kComplete,
    kError,
};
```

单次 `HttpParser::parse()` 的状态输出：`kNeedMoreData` 需继续读入数据，`kComplete` 已完成一条完整请求，`kError` 检测到语法、防走私或长度超限错误。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## ParseOutcome

```cpp signature
#include "httpserver/http/http_parser.h"

struct ParseOutcome {
    ParseStatus status = ParseStatus::kNeedMoreData;
    HttpStatus errorStatus = HttpStatus::kBadRequest;
};
```

`HttpParser::parse()` 的返回值。当 `status == ParseStatus::kError` 时，`errorStatus` 给出应回送的 HTTP 错误状态码（如 `400`、`413`、`414`、`417`、`431`、`501`、`505`）。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## HttpParser

```cpp signature
#include "httpserver/http/http_parser.h"

class HttpParser {
public:
    explicit HttpParser(HttpParserLimits limits = {});

    ParseOutcome parse(Buffer& input);

    const HttpRequest& request() const noexcept;
    HttpRequest takeRequest() noexcept;

    bool inBodyPhase() const noexcept;
    bool hasParsedRequestLine() const noexcept;

    bool expectContinueNeeded() const noexcept;
    bool consumeExpectContinueNeeded() noexcept;

    void reset() noexcept;
};
```

HTTP/1.1 增量解析状态机。

- **`parse(input)`**：增量消费 `input` 中字节；支持固定 `Content-Length` 与增量 `Transfer-Encoding: chunked`（含 trailer 长度计账与丢弃），拦截请求走私载荷。
- **`takeRequest()` / `reset()`**：解析完成后移出所有权并通过值语义完整重置内部状态，防止 Keep-Alive 复用残留旧字段。
- **`expectContinueNeeded()` / `consumeExpectContinueNeeded()`**：指示合法 HTTP/1.1 `Expect: 100-continue` 请求头已校验完毕，需先发送 `100 Continue`。

相关概念：[HTTP/1.1 增量解析与报文模型](../learn/02-http-and-routing.md#http-message-and-parser)。

---

## CookieAction

```cpp signature
#include "httpserver/http/request_context.h"

enum class CookieAction : std::uint8_t {
    kUnchanged,
    kEmitCookie,
    kClearCookie,
};
```

`RequestContext` 的单一 Session Cookie 输出状态机枚举，保证单次请求经 `SessionMiddleware` 回溯时至多输出一条 `Set-Cookie` 响应头。

相关概念：[64 分片线程安全 Session 与严格 Cookie](../learn/05-session-and-observability.md#sharded-session-and-cookie)。

---

## RouteParam

```cpp signature
#include "httpserver/http/request_context.h"

using RouteParam = std::pair<std::string, std::string>;
```

单个自持有的路由参数键值对（参数名与提取值）。

相关概念：[RequestContext 与 Segment Trie 路由](../learn/02-http-and-routing.md#request-context-and-router)。

---

## AttributeEntry

```cpp signature
#include "httpserver/http/request_context.h"

using AttributeEntry = std::pair<std::string, std::string>;
```

`Attributes` 容器中的单个字符串属性键值对。

相关概念：[RequestContext 与 Segment Trie 路由](../learn/02-http-and-routing.md#request-context-and-router)。

---

## RouteParams

```cpp signature
#include "httpserver/http/request_context.h"

class RouteParams {
public:
    void set(std::string key, std::string value);
    std::optional<std::string_view> get(std::string_view key) const noexcept;
    bool has(std::string_view key) const noexcept;
    void clear() noexcept;
    bool empty() const noexcept;
    std::size_t size() const noexcept;
    const std::vector<RouteParam>& entries() const noexcept;
};
```

由 `Router` 填充的自持有路径参数表，不借用任何连接缓冲视图。

相关概念：[RequestContext 与 Segment Trie 路由](../learn/02-http-and-routing.md#request-context-and-router)。

---

## Attributes

```cpp signature
#include "httpserver/http/request_context.h"

class Attributes {
public:
    void set(std::string_view key, std::string value);
    std::optional<std::string_view> get(std::string_view key) const noexcept;
    bool has(std::string_view key) const noexcept;
    void remove(std::string_view key) noexcept;
    void clear() noexcept;
    bool empty() const noexcept;
    std::size_t size() const noexcept;
    const std::vector<AttributeEntry>& entries() const noexcept;
};
```

中间件与路由处理器之间共享的轻量字符串属性包，不使用 `std::any`、RTTI 或异常。

相关概念：[RequestContext 与 Segment Trie 路由](../learn/02-http-and-routing.md#request-context-and-router)。

---

## RequestContext

```cpp signature
#include "httpserver/http/request_context.h"

class RequestContext {
public:
    RequestContext() = default;
    explicit RequestContext(HttpRequest req) noexcept;

    HttpRequest request;
    HttpResponse response;
    RouteParams params;
    Attributes attributes;

    bool isCancelled() const noexcept;
    void bindCancellationFlag(const bool* loopLocalFlag) noexcept;
    void bindCancellationToken(std::shared_ptr<const std::atomic<bool>> token) noexcept;

    std::shared_ptr<Session> session() const noexcept;
    SessionManager* sessionManager() const noexcept;
    void bindSessionManager(SessionManager* manager) noexcept;

    void attachLoadedSession(std::shared_ptr<Session> session,
                             bool shouldEmitCookie = false,
                             std::int64_t maxAgeSeconds = 0);
    void setSession(std::shared_ptr<Session> session, std::int64_t maxAgeSeconds);
    void clearSession();

    std::shared_ptr<Session> createSession();
    std::shared_ptr<Session> getOrCreateSession();
    std::shared_ptr<Session> regenerateSession();
    bool destroySession();

    CookieAction cookieAction() const noexcept;
    const std::string& pendingSessionId() const noexcept;
    std::int64_t pendingCookieMaxAge() const noexcept;
};
```

贯穿全局洋葱中间件链与终结 `Handler` 的可移动（不可拷贝）单次请求上下文。

- **`isCancelled()`**：查询协作式取消信号（`kIoLoop` 模式下读取零分配局部标志，`kWorkerPool` 模式下读取线程安全原子令牌）。
- **Session 便捷方法**：`createSession()`、`getOrCreateSession()`、`regenerateSession()` 与 `destroySession()` 委托已绑定的 `SessionManager`，并同步更新 `CookieAction` 供 `SessionMiddleware` 回溯时输出至多一条 `Set-Cookie`。未绑定 `SessionManager` 或配额耗尽时返回空指针 / `false`。

相关概念：[RequestContext 与 Segment Trie 路由](../learn/02-http-and-routing.md#request-context-and-router)、[Worker Pool、Offload Quota 与协作式取消](../learn/04-concurrency-and-shutdown.md#worker-pool-and-offload-quota)、[64 分片线程安全 Session 与严格 Cookie](../learn/05-session-and-observability.md#sharded-session-and-cookie)。

---

## Handler

```cpp signature
#include "httpserver/http/request_context.h"

using Handler = std::function<void(RequestContext&)>;
```

统一的路由终结处理器函数类型，被 `Server` 与 `Router` 所有注册接口消费。

相关概念：[RequestContext 与 Segment Trie 路由](../learn/02-http-and-routing.md#request-context-and-router)。

---

## kMaxAllowedStaticFileBytes

```cpp signature
#include "httpserver/http/static_file_handler.h"

inline constexpr std::size_t kMaxAllowedStaticFileBytes = 2U * 1024U * 1024U;
```

`StaticFileHandler` 允许托管的单个静态文件大小绝对上限（2 MiB）。

相关概念：[挂载于 Worker Pool 的安全静态文件服务](../learn/04-concurrency-and-shutdown.md#static-file-security)。

---

## StaticFileConfig

```cpp signature
#include "httpserver/http/static_file_handler.h"

struct StaticFileConfig {
    std::string rootDir;
    std::string paramName = "filepath";
    std::size_t maxStaticFileBytes = kMaxAllowedStaticFileBytes;
    std::size_t headerHeadroom = 8U * 1024U;
    std::size_t maxWriteBufferBytes = 4U * 1024U * 1024U;
    std::shared_ptr<AsyncLogger> logger;
};
```

`StaticFileHandler` 的初始化配置。`StaticFileHandler::create()` 强制校验 `maxStaticFileBytes <= kMaxAllowedStaticFileBytes` 且 `maxStaticFileBytes + headerHeadroom <= maxWriteBufferBytes`（无整数溢出），并验证 `rootDir` 可作为目录打开。

相关概念：[挂载于 Worker Pool 的安全静态文件服务](../learn/04-concurrency-and-shutdown.md#static-file-security)。

---

## StaticFileHandler

```cpp signature
#include "httpserver/http/static_file_handler.h"

class StaticFileHandler {
public:
    ~StaticFileHandler();

    [[nodiscard]] static std::shared_ptr<StaticFileHandler> create(
        const StaticFileConfig& config,
        std::string* errorOut = nullptr);

    Handler makeHandler() const;
    Handler makeFixedFileHandler(std::string relativePath) const;

    void handleRequest(RequestContext& ctx) const;
    void handleFixedFile(RequestContext& ctx, std::string_view relativePath) const;

    const StaticFileConfig& config() const noexcept;
};
```

描述符安全的内存静态文件处理器，设计为挂载在 `ExecMode::kWorkerPool` 上。

- **`create(config, errorOut)`**：校验目录与字节预算上限，失败返回空指针并填充 `errorOut`。
- `makeHandler()` 和 `makeFixedFileHandler(relativePath)` 生成持有内部共享状态的 `Handler`，在调用方释放 `StaticFileHandler` 句柄后仍可提供 `GET`/`HEAD` 文件服务。
- `makeHandler()` 和 `handleRequest(ctx)` 对通配路由参数执行一次百分号解码。`makeFixedFileHandler(relativePath)` 和 `handleFixedFile(ctx, relativePath)` 接受字面相对路径，文件名中的 `%` 和空格按原样匹配。
- 两类路径共用路径段校验，并通过逐段 `openat(O_NOFOLLOW)` 防止符号链接 TOCTOU。末段用 `O_NONBLOCK` 防 FIFO 阻塞，并用 `fstat(S_ISREG)` 校验文件类型。目录、不存在路径以及权限受限（`EACCES` / `EPERM`）统一返回 `404 Not Found`，不产生 `500` 或 `status5xx` 污染。
- 正常 `GET`/`HEAD` 响应会基于文件修改时间与字节大小输出弱 `ETag`（`W/"<mtime>-<size>"`）。当请求携带匹配的 `If-None-Match`（支持单值弱/强标签比较、逗号分隔列表、多头及 `*`）时，`GET` 与 `HEAD` 均直接返回 `304 Not Modified`（携带 `ETag`，不读取文件正文且无响应体）；未匹配时按常规流程通过 `read()` 返回 `200 OK` 与完整正文。

相关概念：[挂载于 Worker Pool 的安全静态文件服务](../learn/04-concurrency-and-shutdown.md#static-file-security)。
