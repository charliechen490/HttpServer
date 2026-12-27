# Kama-HTTPServer 已知缺陷与自研避坑清单

> 以下条目均已对照 `Kama-HTTPServer/` 源码逐项核实。在自研 HTTP 服务框架的对应模块设计与评审时，逐条核对并规避。

## 1. HTTP 核心与报文解析

- **`HttpRequest::swap()` 遗漏请求体字段**（`Kama-HTTPServer/HttpServer/src/http/HttpRequest.cpp`）
  - 现象：`swap()` 未交换 `content_` 和 `contentLength_`。
  - 风险：HTTP/1.1 Keep-Alive 长连接复用 `HttpContext::reset()` 后，后续请求会残留上一个请求的 body 与长度。
  - 自研对策：完整交换/重置所有字段，并用单元测试覆盖长连接多请求 pipelining/复用。
- **`HttpRequest::setMethod()` 遗漏 `HEAD` 解析**（`Kama-HTTPServer/HttpServer/src/http/HttpRequest.cpp`）
  - 现象：枚举定义了 `kHead`，但字符串解析分支未处理 `"HEAD"`。
  - 自研对策：确保方法枚举、解析与序列化使用单一映射来源（如查表或 `switch` 全覆盖）。
- **`HttpContext::parseRequest()` 解析健壮性不足**（`Kama-HTTPServer/HttpServer/src/http/HttpContext.cpp`）
  - 现象：仅 `POST`/`PUT` 读取 body；`std::stoi(contentLength)` 无异常处理、无负数/溢出校验且不支持超过 `int` 范围；不支持 `Transfer-Encoding: chunked`；Header 键区分大小写，未按 RFC 归一化。
  - 自研对策：严格校验 `Content-Length`（非负整数、上限保护）；支持大小写不敏感 Header 查找；预留或实现 chunked 解码、请求行/Header 长度上限防御。
- **`HttpResponse` 状态行与长度默认行为缺陷**（`Kama-HTTPServer/HttpServer/include/http/HttpResponse.h`、`src/http/HttpResponse.cpp`）
  - 现象：`httpVersion_` 默认为空串，404/500 等错误路径若未调用 `setStatusLine()`/`setVersion()` 会输出 ` 404 Not Found\r\n` 非法状态行；`isFile_` 成员未初始化且未使用；长连接响应未自动补全 `Content-Length`。
  - 自研对策：构造时默认 `"HTTP/1.1"`；在序列化时若未显式设置则自动推导 `Content-Length` 与状态文本；移除无用成员或完整实现文件发送路径。

## 2. 路由模块 (`router`)

- **`regexCallbacks_` 分支传错请求对象**（`Kama-HTTPServer/HttpServer/src/router/Router.cpp`）
  - 现象：动态回调匹配成功后将路径参数写入副本 `newReq`，但调用时却传了原始 `callback(req, resp)`，导致回调中无法读取任何路径参数。
  - 自研对策：统一调用传入携带路径参数的请求对象；尽量减少整对象拷贝（如独立传递 `RouteParams` 或上下文对象）。
- **路径参数键名硬编码**（`Kama-HTTPServer/HttpServer/include/router/Router.h`）
  - 现象：`extractPathParameters()` 将参数统一命名为 `param1`/`param2`…，丢失路由模板中的 `:id` 等语义名称。
  - 自研对策：解析路由模板时保存参数名列表（或改用 Radix Tree / Trie 路由），按真实名称绑定参数。
- **动态路由性能与 API 完整性**（`Kama-HTTPServer/HttpServer/include/http/HttpServer.h`、`src/router/Router.cpp`）
  - 现象：动态路由线性遍历 `std::regex`；`HttpServer` 仅提供 `Get`/`Post` 快捷方法，缺少 `Put`/`Delete`/`Head`/`Options`。
  - 自研对策：补齐常用 HTTP 方法注册接口；明确静态路由优先、参数路由按树匹配，并处理 `405 Method Not Allowed`。

## 3. 中间件模块 (`middleware`)

- **用异常 `throw response` 控流**（`Kama-HTTPServer/HttpServer/src/middleware/cors/CorsMiddleware.cpp`、`src/http/HttpServer.cpp`）
  - 现象：`CorsMiddleware::before()` 处理 `OPTIONS` 预检时直接 `throw response`，依赖 `HttpServer::handleRequest()` 的 `catch (const HttpResponse&)` 兜底；且该预检响应未设置 `httpVersion_` 和 `statusMessage_`。
  - 自研对策：采用标准洋葱模型 `next()` 回调或显式返回值（如 `bool` / `MiddlewareResult`）控制短路，禁止用异常表达正常 HTTP 响应流程。
- **CORS `after()` 未动态匹配 `Origin`**（`Kama-HTTPServer/HttpServer/src/middleware/cors/CorsMiddleware.cpp`）
  - 现象：`after()` 不看请求头的 `Origin`，直接写 `"*"` 或 `allowedOrigins[0]`；同时 `Middleware::nextMiddleware_` 声明后未使用。
  - 自研对策：依据请求 `Origin` 做白名单校验并配合 `Vary: Origin`（启用凭据时禁止返回 `*`）；清理冗余链指针。

## 4. 会话管理模块 (`session`)

- **多线程数据竞争与非安全随机数**（`Kama-HTTPServer/HttpServer/src/session/SessionStorage.cpp`、`Session.cpp`、`SessionManager.cpp`）
  - 现象：`MemorySessionStorage::sessions_` 与 `Session::data_` 均无锁保护，在多线程 IO loop 下存在并发读写竞争；`SessionManager::rng_`（`std::mt19937`）既非线程安全，也不是密码学安全随机数生成器（CSPRNG）。
  - 自研对策：存储层与会话对象加锁或使用并发容器；会话 ID 使用系统 CSPRNG（如 `arc4random_buf` / `getrandom` / OpenSSL `RAND_bytes`）。
- **过期清理空实现与 Cookie 解析脆弱**（`Kama-HTTPServer/HttpServer/src/session/SessionManager.cpp`）
  - 现象：`cleanExpiredSessions()` 为空函数，过期会话若不再被访问会常驻内存；`getSessionIdFromCookie()` 直接子串搜索 `"sessionId="`，可能误匹配类似 `"mysessionId="` 的键名；`Session::remove()`/`clear()` 未同步调用 `updateSession()`。
  - 自研对策：实现定期过期清理（时间轮或定时任务）；按 `;` 和 `=` 精确解析 Cookie 键值并去空白；为 `Set-Cookie` 补齐 `SameSite`（及 HTTPS 下的 `Secure`）属性。

## 5. SSL/TLS 安全通信模块 (`ssl`)

- **`sslConns_` 并发竞态与响应未加密**（`Kama-HTTPServer/HttpServer/src/http/HttpServer.cpp`）
  - 现象：多线程 IO 线程下无锁读写 `std::map<TcpConnectionPtr, unique_ptr<SslConnection>> sslConns_`；`HttpServer::onRequest()` 直接调用 `conn->send(&buf)`，绕过了 `SslConnection::send()` 加密路径；`SslConnection` 构造函数覆盖了 `TcpConnection::setMessageCallback` 后又回调 `HttpServer::onMessage`，形成易错的嵌套回调链。
  - 自研对策：TLS 连接状态绑定到单连接上下文（或由所属 IO 线程独占，避免全局无锁 map）；统一通过传输层抽象接口（如 `Transport::send()`）屏蔽明文/TLS 差异。
- **OpenSSL 协议选项反转、cipher 拼写错误与 BIO 流程残缺**（`Kama-HTTPServer/HttpServer/src/ssl/SslContext.cpp`、`SslConfig.cpp`、`SslConnection.cpp`）
  - 现象：
    - `SslContext::setupProtocol()` 逻辑反转：配置 `TLS_1_2` 时反而设置了 `SSL_OP_NO_TLSv1_2`。
    - `SslConfig` 默认加密套件 `"HIGH:!aNULL:!MDS"` 中 `"MDS"` 疑似 `"MD5"` 拼写错误。
    - `SslConnection::onRead()` 在 `ESTABLISHED` 状态未先将新收到的密文写入 `readBio_` 就直接调用 `SSL_read()`，且 `handleHandshake()` 未主动把 `writeBio_` 中的握手响应刷出到 `conn_->send()`。
    - `createCustomBioMethod()` 与 `bioWrite`/`bioRead`/`bioCtrl`、`onEncrypted`/`onDecrypted` 等死代码未接入实际流程；`SslConnection::send()` 使用栈上 4096 缓冲区且忽略 `SSL_ERROR_WANT_WRITE` 部分写处理。
  - 自研对策：使用 `SSL_CTX_set_min_proto_version()` 设置最低 TLS 版本；启用严格加密套件并校验返回值；完整驱动 `readBio_` / `writeBio_` 循环刷新并处理 `WANT_READ` / `WANT_WRITE`；通过实际 TLS 握手测试（含分片与大报文）验证。

## 6. 数据库连接池与工具 (`utils`)

- **裸指针泄漏与语句生命周期风险**（`Kama-HTTPServer/HttpServer/include/utils/db/DbConnection.h`、`MysqlUtil.h`、`WebApps/GomokuServer/src/handlers/LoginHandler.cpp`）
  - 现象：`executeQuery()` 返回裸指针 `sql::ResultSet*`，调用方（如 `LoginHandler::queryUserId()`、`GomokuServer::getUserCount()`）未 `delete` 造成内存泄漏；且局部 `std::unique_ptr<sql::PreparedStatement> stmt` 在返回 `ResultSet*` 时即被析构，存在驱动层悬空/提前释放风险；`bindParams()` 对所有非 `std::string` 参数统一调用 `std::to_string()`，不支持 `const char*` / `std::string_view`。
  - 自研对策：返回 `std::unique_ptr<sql::ResultSet>` 或自带 `stmt` 生命周期的封装句柄（或直接映射为值对象/结果集行集合）；完善 `bindParams()` 重载覆盖字符串、整型、浮点、布尔与 `nullptr`。
- **保活线程与连接竞争**（`Kama-HTTPServer/HttpServer/src/utils/db/DbConnectionPool.cpp`）
  - 现象：构造函数中启动后台 `checkThread_` 并立即 `detach()`，对象析构时线程仍可能访问已销毁的成员（悬空 `this`）；`checkConnections()` 在释放锁后直接对队列中的连接做 `ping()`/`reconnect()`，未将待检连接移出队列，可能与 `getConnection()` 借出的业务线程发生并发冲突；`DbConnection::reconnect()` / `ping()` 未加 `mutex_`。
  - 自研对策：使用 `std::atomic<bool> stopping_` + `cv_` 优雅停止并 `join()` 保活线程；检查连接时先出队再在锁外探活，完成后安全归还或替换；连接内部操作统一线程安全边界。
- **工具类耦合业务路径**（`Kama-HTTPServer/HttpServer/include/utils/FileUtil.h`）
  - 现象：`FileUtil::resetDefaultFile()` 硬编码了 `/Gomoku/GomokuServer/resource/NotFound.html`。
  - 自研对策：框架工具类禁止包含任何业务路径，静态文件与错误页由上层配置注入，并防路径穿越（`..`）。

## 7. 构建与跨平台

- **`Kama-HTTPServer/CMakeLists.txt` 强绑定 Linux 环境**
  - 现象：依赖 Linux 专属的 `muduo`（基于 `epoll`/`eventfd`/`timerfd`），硬编码 `/usr/include/mysql-cppconn-8` 与 `/usr/include/mysql`，使用 `file(GLOB_RECURSE)` 自动收集源文件（新增文件易遗漏触发重配置）。
  - 自研对策：构建系统采用显式源文件列表与 `find_package()` / `FetchContent` / `pkg-config`；设计网络层前先与用户确认目标平台（macOS `kqueue`、Linux `epoll` 或跨平台封装/成熟库如 Asio）。
