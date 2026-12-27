# Kama-HTTPServer 参考架构与模块导航

> 本文档整理自只读参考仓库 `Kama-HTTPServer/`，仅作为架构理解与导航指针使用。自研实现请勿直接复制其代码，并在设计前对照 `kama-pitfalls.md` 规避缺陷。

## 技术栈与构建依赖指针

依据 `Kama-HTTPServer/CMakeLists.txt`：

- **语言标准**：C++17（`CMAKE_CXX_STANDARD 17`）。
- **核心依赖库**：
  - `muduo_net`、`muduo_base`（Linux 事件驱动网络库与日志/缓冲/时间戳）。
  - `OpenSSL`（`ssl`、`crypto`，通过 `find_package(OpenSSL REQUIRED)` 查找）。
  - `mysqlcppconn` / `mysqlcppconn8`、`mysqlclient`（硬编码头路径 `/usr/include/mysql-cppconn-8`、`/usr/include/mysql`）。
  - `nlohmann/json`（见 `Kama-HTTPServer/HttpServer/include/utils/JsonUtil.h`）。
  - `pthread`。
- **构建产物与入口**：
  - 可执行文件目标：`simple_server`（聚合 `HttpServer/src/*.cpp` 与 `WebApps/GomokuServer/src/*.cpp`）。
  - 主入口：`Kama-HTTPServer/WebApps/GomokuServer/src/main.cpp`（支持 `-p <port>`，默认端口 `80`，工作线程数 `4`）。
  - 参考说明文档：`Kama-HTTPServer/README.md`。

## 端到端请求生命周期

```mermaid
flowchart TD
    A["TcpServer::onConnection"] --> B{"useSSL_?"}
    B -- "是" --> C["SslConnection::startHandshake()"]
    B -- "否" --> D["conn->setContext(HttpContext())"]
    C --> D
    D --> E["HttpServer::onMessage()"]
    E --> F{"useSSL_?"}
    F -- "是" --> G["SslConnection::onRead()"]
    G --> H{"握手完成且有解密数据?"}
    H -- "否" --> Z1["等待更多网络数据"]
    H -- "是" --> I["HttpContext::parseRequest()"]
    F -- "否" --> I
    I --> J["状态机: kExpectRequestLine -> kExpectHeaders -> kExpectBody -> kGotAll"]
    J --> K{"context->gotAll()?"}
    K -- "否" --> Z1
    K -- "是" --> L["HttpServer::onRequest()"]
    L --> M["HttpServer::handleRequest()"]
    M --> N["MiddlewareChain::processBefore()"]
    N --> O["Router::route(): 精确Handler -> 精确Callback -> 正则Handler -> 正则Callback"]
    O --> P["Handler 业务逻辑 (Session / MySQL / File / JSON)"]
    P --> Q["MiddlewareChain::processAfter() (逆序)"]
    Q --> R["HttpResponse::appendToBuffer()"]
    R --> S["conn->send(&buf)"]
    S --> T{"closeConnection()?"}
    T -- "是" --> U["conn->shutdown()"]
    T -- "否" --> V["context->reset() (长连接复用)"]
```

---

## 1. HTTP 核心与报文解析模块

- **参考路径**：
  - 头文件：`Kama-HTTPServer/HttpServer/include/http/`
  - 源文件：`Kama-HTTPServer/HttpServer/src/http/`
- **核心类与职责指针**：
  - `HttpServer`（`Kama-HTTPServer/HttpServer/include/http/HttpServer.h` / `src/http/HttpServer.cpp`）：
    - 组合所有子模块成员：`mainLoop_`、`server_`、`router_`、`sessionManager_`、`middlewareChain_`、`sslCtx_`、`sslConns_`。
    - 对外注册 API：`Get()` / `Post()`（静态路由）、`addRoute()`（正则动态路由）、`setSessionManager()`、`addMiddleware()`、`enableSSL()`、`setSslConfig()`、`setThreadNum()`、`start()`。
    - 内部事件回调：`initialize()`、`onConnection()`、`onMessage()`、`onRequest()`、`handleRequest()`（捕获 `HttpResponse` 异常用于中间件短路响应，捕获 `std::exception` 返回 `500`）。
  - `HttpContext`（`Kama-HTTPServer/HttpServer/include/http/HttpContext.h` / `src/http/HttpContext.cpp`）：
    - 解析状态机枚举：`kExpectRequestLine`、`kExpectHeaders`、`kExpectBody`、`kGotAll`。
    - 关键方法：`parseRequest(buf, receiveTime)`、`processRequestLine(begin, end)`、`gotAll()`、`reset()`。
  - `HttpRequest`（`Kama-HTTPServer/HttpServer/include/http/HttpRequest.h` / `src/http/HttpRequest.cpp`）：
    - 方法枚举：`kInvalid`、`kGet`、`kPost`、`kHead`、`kPut`、`kDelete`、`kOptions`。
    - 封装字段：`method_`、`version_`、`path_`、`pathParameters_`、`queryParameters_`、`receiveTime_`、`headers_`、`content_`、`contentLength_`。
    - 提供 `setQueryParameters()`（按 `&`/`=` 切分）、`addHeader()`（去首尾空白）、`swap()`。
  - `HttpResponse`（`Kama-HTTPServer/HttpServer/include/http/HttpResponse.h` / `src/http/HttpResponse.cpp`）：
    - 状态码枚举：`kUnknown`、`k200Ok`、`k204NoContent`、`k301MovedPermanently`、`k400BadRequest`、`k401Unauthorized`、`k403Forbidden`、`k404NotFound`、`k409Conflict`、`k500InternalServerError`。
    - 关键方法：`setStatusLine()`、`setContentType()`、`setContentLength()`、`addHeader()`、`setBody()`、`appendToBuffer()`。

## 2. 路由模块 (`router`)

- **参考路径**：
  - 头文件：`Kama-HTTPServer/HttpServer/include/router/Router.h`、`Kama-HTTPServer/HttpServer/include/router/RouterHandler.h`
  - 源文件：`Kama-HTTPServer/HttpServer/src/router/Router.cpp`
- **核心设计与指针**：
  - `RouterHandler`：抽象基类，定义纯虚函数 `handle(const HttpRequest&, HttpResponse*)`，供复杂业务以对象形式封装。
  - `Router`：
    - 键与哈希：`RouteKey{method, path}` + `RouteKeyHash`（`methodHash * 31 + pathHash`）。
    - 双模式存储：静态精确匹配 `handlers_` / `callbacks_`（`unordered_map`），动态正则匹配 `regexHandlers_` / `regexCallbacks_`（`vector`）。
    - 匹配优先级（见 `Router::route()`）：静态 Handler → 静态 Callback → 正则 Handler → 正则 Callback。
    - 动态路径转换：`convertToRegex()` 将 `/:name` 替换为 `/([^/]+)`；`extractPathParameters()` 提取捕获组为 `param1`、`param2`…

## 3. 中间件模块 (`middleware`)

- **参考路径**：
  - 头文件：`Kama-HTTPServer/HttpServer/include/middleware/Middleware.h`、`MiddlewareChain.h`、`cors/CorsConfig.h`、`cors/CorsMiddleware.h`
  - 源文件：`Kama-HTTPServer/HttpServer/src/middleware/MiddlewareChain.cpp`、`cors/CorsMiddleware.cpp`
- **核心设计与指针**：
  - `Middleware`：抽象接口 `before(HttpRequest&)` 与 `after(HttpResponse&)`，保留未使用的 `setNext()` / `nextMiddleware_`。
  - `MiddlewareChain`：维护 `std::vector<std::shared_ptr<Middleware>>`；`processBefore()` 顺序执行，`processAfter()` 逆序执行以保持洋葱模型对称性。
  - `CorsConfig`：配置 `allowedOrigins`、`allowedMethods`、`allowedHeaders`、`allowCredentials`、`maxAge`，提供 `defaultConfig()`。
  - `CorsMiddleware`：在 `before()` 拦截 `OPTIONS` 预检请求，调用 `handlePreflightRequest()` 后直接 `throw response` 交由 `HttpServer::handleRequest()` 捕获并写回；在 `after()` 追加 CORS 响应头。

## 4. 会话管理模块 (`session`)

- **参考路径**：
  - 头文件：`Kama-HTTPServer/HttpServer/include/session/Session.h`、`SessionManager.h`、`SessionStorage.h`
  - 源文件：`Kama-HTTPServer/HttpServer/src/session/Session.cpp`、`SessionManager.cpp`、`SessionStorage.cpp`
- **核心设计与指针**：
  - `Session`：继承 `std::enable_shared_from_this<Session>`，内部维护 `data_`、`expiryTime_`、`maxAge_`（默认 3600 秒）与 `sessionManager_`；`setValue()` 时会自动触发 `sessionManager_->updateSession(shared_from_this())`。
  - `SessionManager`：通过 `Cookie` 请求头查找 `sessionId=`；缺失或过期则用 `std::mt19937` 生成 32 位十六进制随机 ID，并设置 `Set-Cookie: sessionId=<id>; Path=/; HttpOnly`。
  - `SessionStorage` / `MemorySessionStorage`：定义 `save()` / `load()` / `remove()` 接口，默认提供基于 `unordered_map` 的内存实现（加载时惰性淘汰过期项）。

## 5. SSL/TLS 安全通信模块 (`ssl`)

- **参考路径**：
  - 头文件：`Kama-HTTPServer/HttpServer/include/ssl/SslTypes.h`、`SslConfig.h`、`SslContext.h`、`SslConnection.h`
  - 源文件：`Kama-HTTPServer/HttpServer/src/ssl/SslConfig.cpp`、`SslContext.cpp`、`SslConnection.cpp`
- **核心设计与指针**：
  - `SslTypes.h`：定义 `SSLVersion`（TLS 1.0~1.3）、`SSLError`、`SSLState`（`HANDSHAKE`/`ESTABLISHED`/`SHUTDOWN`/`ERROR`）。
  - `SslConfig`：持有证书/私钥/证书链路径、协议版本、加密套件列表、客户端校验与会话缓存配置。
  - `SslContext`：封装 `SSL_CTX*`，依次执行 OpenSSL 初始化、`TLS_server_method()`、`loadCertificates()`、`setupProtocol()` 与 `setupSessionCache()`。
  - `SslConnection`：绑定 `muduo::net::TcpConnectionPtr` 与 `SslContext*`，使用内存 BIO（`readBio_` / `writeBio_`）配合 `SSL_set_accept_state()` 执行非阻塞握手（`startHandshake()` / `handleHandshake()`）与数据收发（`onRead()` / `send()`）；同时包含一套未挂载的自定义 BIO 回调（`bioWrite`/`bioRead`/`bioCtrl`）。

## 6. 数据库连接池与工具模块 (`utils`)

- **参考路径**：
  - 数据库头文件：`Kama-HTTPServer/HttpServer/include/utils/db/DbConnection.h`、`DbConnectionPool.h`、`DbException.h`
  - 数据库源文件：`Kama-HTTPServer/HttpServer/src/utils/db/DbConnection.cpp`、`DbConnectionPool.cpp`
  - 工具头文件：`Kama-HTTPServer/HttpServer/include/utils/MysqlUtil.h`、`FileUtil.h`、`JsonUtil.h`
- **核心设计与指针**：
  - `DbConnectionPool`：Meyers 单例；使用 `std::queue` + `std::mutex` + `std::condition_variable` 管理连接；`getConnection()` 通过自定义 `shared_ptr` 删除器实现连接自动归还；构造函数启动并 `detach()` 后台保活线程 `checkThread_`（每 60s `ping()`）。
  - `DbConnection`：封装 `sql::Connection`，设置 `utf8mb4`、`OPT_RECONNECT`、`OPT_CONNECT_TIMEOUT` 与 `multi_statements=false`；提供可变参数模板 `executeQuery()` / `executeUpdate()` 与 `bindParams()` 预处理绑定。
  - `DbException`：继承 `std::runtime_error`。
  - `MysqlUtil`：静态/薄封装门面，简化调用 `DbConnectionPool::getInstance()`。
  - `FileUtil`：二进制文件读取辅助类（`isValid()`、`size()`、`readFile()`、`resetDefaultFile()`）。
  - `JsonUtil.h`：引入 `<nlohmann/json.hpp>` 并定义 `using json = nlohmann::json;`。

## 7. 示例应用与客户端 (`WebApps` & `examples`)

- **GomokuServer（五子棋示例应用）**：
  - 主服务类：`Kama-HTTPServer/WebApps/GomokuServer/include/GomokuServer.h` / `src/GomokuServer.cpp`（初始化 MySQL 连接池、内存 Session、CORS 中间件与 11 条路由）。
  - 入口文件：`Kama-HTTPServer/WebApps/GomokuServer/src/main.cpp`（`-p` 参数指定端口，默认 `80`，`setThreadNum(4)`）。
  - AI 对局逻辑：`Kama-HTTPServer/WebApps/GomokuServer/include/AiGame.h` / `src/AiGame.cpp`。
  - 业务 Handlers（8 个，均继承 `RouterHandler`）：
    - `EntryHandler`：`include/handlers/EntryHandler.h` / `src/handlers/EntryHandler.cpp`（`GET /`, `/entry`）
    - `LoginHandler`：`include/handlers/LoginHandler.h` / `src/handlers/LoginHandler.cpp`（`POST /login`）
    - `RegisterHandler`：`include/handlers/RegisterHandler.h` / `src/handlers/RegisterHandler.cpp`（`POST /register`）
    - `LogoutHandler`：`include/handlers/LogoutHandler.h` / `src/handlers/Loginout.cpp`（`POST /user/logout` — 注意文件名不对称）
    - `MenuHandler`：`include/handlers/MenuHandler.h` / `src/handlers/MenuHandler.cpp`（`GET /menu`）
    - `AiGameStartHandler`：`include/handlers/AiGameStartHandler.h` / `src/handlers/AiGameStartHandler.cpp`（`GET /aiBot/start`）
    - `AiGameMoveHandler`：`include/handlers/AiGameMoveHandler.h` / `src/handlers/AiGameMoveHandler.cpp`（`POST /aiBot/move`）
    - `GameBackendHandler`：`include/handlers/GameBackendHandler.h` / `src/handlers/GameBackendHandler.cpp`（`GET /backend`）
  - 内联 Lambda 路由：`GET /aiBot/restart` → `restartChessGameVsAi()`；`GET /backend_data` → `getBackendData()`。
  - 前端静态资源（5 个 HTML）：`Kama-HTTPServer/WebApps/GomokuServer/resource/`（`entry.html`、`menu.html`、`ChessGameVsAi.html`、`Backend.html`、`NotFound.html`）。
- **HTTPS 测试客户端**：
  - `Kama-HTTPServer/HttpServer/examples/test_client.cc`：定义 `HttpsClient`，通过 OpenSSL 直连 `127.0.0.1:443` 并发送 `GET /`。
