# 1. 概览与 Main/Sub Reactor 线程模型

<a id="why-httpserver"></a>
## 为什么需要 HttpServer

用 C++ 手写高并发 HTTP/HTTPS 服务时，核心难题不在语法，而在并发所有权与协议边界。

- **跨线程共享连接状态引发悬空与数据竞争**：多个线程同时读写同一连接的 socket、TLS 上下文或定时器，在连接突然关闭时极易触发 use-after-free 与 ABA 错投。
- **TLS 与明文分叉导致加密绕过或状态机死锁**：把 OpenSSL 直接绑在 socket 上，既无法脱离网络做确定性单元测试，也容易在写重试、半关闭和 `close_notify` 处踩坑。
- **HTTP/1.1 协议边缘与停机期资源泄漏**：不完整的增量解析易受请求走私和 Keep-Alive 串包影响，而粗暴 `detach()` 后台线程会让服务停机时留下悬空访问。

HttpServer 用一套显式、零魔法的 C++17 分层架构从根源约束这些问题：单线程独占每条 Connection、无 socket 的 Transport 抽象、启动前冻结的路由与中间件、有界 Worker Pool 卸载、64 分片无嵌套锁 Session，以及全程零 `detach()` 的三阶段优雅停机。全套实现由 ASan/UBSan/LSan 与 TSan 自动化门禁持续验证。

---

<a id="main-loop-and-sub-loop"></a>
## Main Loop 与 Sub Loop

### 问题

单个 `epoll` 线程在高并发连接和 TLS 加解密下很快触及单核上限。但若让多个线程直接竞争同一个连接对象或共享一个 `epoll` 实例，锁争用与并发销毁会让热路径退化且难以验证正确性。

### 概念：Main Loop 与 Sub Loop

HttpServer 采用 Main/Sub Reactor（One-Loop-Per-Thread）模型：

- **Main Loop**：唯一的接入事件循环，独占监听 socket，负责 `accept` 新建 [Connection](#connection-and-connid)，并按轮询分发给各个 Sub Loop。
- **Sub Loop**：专职 I/O 事件循环，每个运行在独立线程上，独占自己名下的全部 [Connection](#connection-and-connid)，负责 `epoll` 读写、协议解析、超时判定与同步轻量业务执行。

通过 [`ServerConfig`](../api/net.md#serverconfig) 的 `ioThreads` 字段切换运行模式：

- `ioThreads > 0`：启动 1 个 Main Loop 与 `ioThreads` 个 Sub Loop，发挥多核吞吐。
- `ioThreads == 0`：退化为单循环模式，Main Loop 同时承担接入与 I/O，便于编写确定性测试。

### 示例

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/net/server.h"

void configureMultiLoop() {
```

</details>

```cpp
    httpserver::ServerConfig config;
    config.host = "0.0.0.0";
    config.port = 8080;
    config.ioThreads = 4;        // 1 个 Main Loop + 4 个 Sub Loop
    config.maxConnections = 10000;
    config.perRoundAcceptBudget = 64;

    httpserver::Server server(config);
    (void)server;
}
```

<details>
<summary>深入细节：RLIMIT_NOFILE 启动校验与 EMFILE 退避</summary>

- 启动时框架自动核验进程 `RLIMIT_NOFILE` 是否足以容纳 `maxConnections + reservedFds`，不足时 [`Server::start()`](../api/net.md#server) 直接 fail-fast 返回 `false`。
- 运行期若 `accept` 遇到 `EMFILE` 或 `ENFILE`，Main Loop 会暂时摘除监听描述符的 `EPOLLIN`，在 `acceptBackoff`（默认 50ms）定时器到期后再恢复挂载，避免 CPU 空转风暴，并累计到 [`MetricsSnapshot`](../api/observability.md#metricssnapshot) 的 `emfileBackoffs`。
- 跨线程任务唤醒采用“先排空 `eventfd`，再加锁 `swap` 队列并在锁外执行”的策略，消除丢失唤醒竞态。

</details>

明确了每个事件循环的线程边界后，下一步看每条连接如何被唯一标识与安全销毁：[Connection 与 ConnId](#connection-and-connid)。

---

<a id="connection-and-connid"></a>
## Connection 与 ConnId

### 问题

使用操作系统文件描述符（fd）作为连接标识在并发下并不安全。连接关闭后，内核会立刻把同一个整数 fd 分配给新连接；此时若旧连接的定时器或跨线程回调晚到一步，就会把操作错投到新连接上（ABA 问题）。此外，同一批 `epoll_wait` 返回的事件中，前一个事件关闭连接后，后一个事件仍可能指向已释放的对象。

### 概念：Connection 与 ConnId

- **Connection**：单条客户端网络通道（明文 TCP 或 TLS-over-TCP），整个生命周期严格归属一个 Sub Loop（单循环模式下归属 Main Loop），任何其他线程不得直接访问。
- **ConnId**：由 Main Loop 分配的单调递增、永不复用的 64 位整数标识（类型别名 [`ConnId`](../api/net.md#connid)，用户连接从 [`kFirstConnId`](../api/net.md#kfirstconnid) 起递增）。所有事件分发、定时器项与跨线程回投均按 ConnId 在归属 Loop 的连接表中查找；连接销毁后查表未命中即安全忽略。

归属 Loop 执行确定的四步同步销毁：

1. 从连接表擦除该 ConnId（后续一切引用立即失效）。
2. 从定时器容器移除该连接的定时项。
3. 从 `epoll` 移除对应 fd。
4. 取消在途协作令牌并同步关闭底层 fd。

### 示例

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/net/server.h"

bool inspectConnectionIdentity(const httpserver::Server& server, httpserver::ConnId id) {
```

</details>

```cpp
    // 客户端连接 ConnId 始终从 kFirstConnId 起单调递增，与保留哨兵值隔离
    const bool isClientConn = (id >= httpserver::kFirstConnId);
    const std::size_t active = server.activeConnections();
    return isClientConn && active > 0;
}
```

<details>
<summary>深入细节：保留哨兵 ConnId</summary>

`0` 到 `3` 为框架保留的哨兵标识：[`kInvalidConnId`](../api/net.md#kinvalidconnid)（无效 ID）、[`kListenFdSentinelId`](../api/net.md#klistenfdsentinelid)（监听套接字）、[`kWakeupFdSentinelId`](../api/net.md#kwakeupfdsentinelid)（跨线程唤醒 `eventfd`）和 [`kSignalFdSentinelId`](../api/net.md#ksignalfdsentinelid)（信号通道）。真实客户端连接始终从 [`kFirstConnId`](../api/net.md#kfirstconnid)（`1024`）开始分配。

</details>

单线程独占模型不仅保护连接本身，也要求路由与中间件配置在多线程启动前进入不可变态：[Server 生命周期与启动前冻结](#server-lifecycle-and-freeze)。

---

<a id="server-lifecycle-and-freeze"></a>
## Server 生命周期与启动前冻结

### 问题

如果允许服务在运行期间动态增删路由或中间件，每个请求的匹配热路径都必须加锁或维护原子引用计数，带来不必要的争用与一致性风险。

### 概念：启动前冻结（Freeze Before Start）

[`Server`](../api/net.md#server) 将生命周期严格划分为三个阶段：

1. **配置期**：构造 [`Server`](../api/net.md#server)，通过 `use()` 注册全局[中间件](02-http-and-routing.md#onion-middleware-and-cors)，通过 `Get()` / `Post()` / `addRoute()` 等注册[路由](02-http-and-routing.md#request-context-and-router)。
2. **冻结与启动期**：调用 [`Server::start()`](../api/net.md#server)。框架先校验全部配置不变量、跨层阈值与中间件配置，完成可选 TLS 上下文初始化与套接字同步绑定监听，再在拉起任何事件循环或工作线程之前将[路由树](02-http-and-routing.md#request-context-and-router)与[中间件链](02-http-and-routing.md#onion-middleware-and-cors)冻结为只读不可变结构（既保证绑定失败时不提前锁死配置，又以线程创建建立无锁读的 happens-before 屏障），最后拉起事件循环与可选工作线程。`start()` 返回 `true` 后，[`Server::boundPort()`](../api/net.md#server) 立即可用（适用于 `port = 0` 随机端口测试），此后一切路由/中间件注册调用都会返回 `false`。
3. **[停机与回收期](04-concurrency-and-shutdown.md#drain-window-and-graceful-shutdown)**：任意线程调用幂等的 [`Server::stop()`](../api/net.md#server) 触发停机，外部生命周期线程调用 [`Server::wait()`](../api/net.md#server) 阻塞等待全部线程有序回收。

### 示例

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/net/server.h"

bool runEphemeralServer() {
```

</details>

```cpp
    httpserver::ServerConfig config;
    config.host = "127.0.0.1";
    config.port = 0; // 由内核分配空闲端口

    httpserver::Server server(config);
    if (!server.Get("/health", [](httpserver::RequestContext& ctx) {
            ctx.response.setStatus(httpserver::HttpStatus::kOk);
            ctx.response.setBody("ok");
        })) {
        return false;
    }

    if (!server.start()) {
        return false;
    }
    const std::uint16_t port = server.boundPort();
    (void)port;

    server.stop();
    server.wait();
    return true;
}
```

### 下一步

理解了事件循环与连接所有权后，进入协议与应用层：[2. HTTP/1.1 报文、路由与洋葱中间件](02-http-and-routing.md)。
