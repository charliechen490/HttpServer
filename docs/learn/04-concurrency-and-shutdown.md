# 4. 混合卸载与三阶段优雅停机

<a id="worker-pool-and-offload-quota"></a>
## Worker Pool、Offload Quota 与协作式取消

### 问题

默认情况下，路由在归属 [Sub Loop](01-overview-and-reactor.md#main-loop-and-sub-loop) 线程上同步执行，免去了线程切换开销。但如果某条路由执行阻塞文件 I/O、数据库查询或耗时 CPU 计算，它会把整个 Sub Loop 卡住，直接拖垮同一线程上其他数百条活跃 [Connection](01-overview-and-reactor.md#connection-and-connid) 的尾延迟。反过来，如果把慢请求无上限地塞进无界异步队列，积压任务会迅速耗尽内存。

### 概念：混合执行、Offload Quota 与单飞 Pipelining

- **Worker Pool**：可选的有界计算线程池，由 [`ServerConfig`](../api/net.md#serverconfig) 的 `workerThreads` 启用。单条路由通过 [`ExecMode::kWorkerPool`](../api/router-and-middleware.md#execmode) 声明卸载；若注册了卸载路由但 `workerThreads == 0`，[`Server::start()`](../api/net.md#server) 会立即 fail-fast。对于卸载路由，归属 Sub Loop 完成无锁路由匹配后，会将整条[洋葱中间件链](02-http-and-routing.md#onion-middleware-and-cors)与 [`Handler`](../api/http.md#handler) 一同移交到 Worker Pool 线程同栈执行，处理完毕后再按 [ConnId](01-overview-and-reactor.md#connection-and-connid) 回投归属 Sub Loop 发送响应。
- **Offload Quota**：跨排队中任务、运行中任务与待消费结果的全局在途总量上限，由 [`ServerConfig`](../api/net.md#serverconfig) 的 `maxOutstandingTasks`（默认 `1024`）控制。提交时原子预占，仅在未启动被丢弃或被归属 Sub Loop 消费/丢弃结果时归还。配额耗尽或端到端 `workerTimeout` 到期时，框架返回 `503 Service Unavailable`。
- **单飞 Pipelining 与协作取消**：同一条 Connection 上若前序卸载请求仍在途，后续已解析请求按单飞策略暂停，待前序结果回投并解除单飞后自动推进已缓存输入，不会因无新 `epoll` 事件而卡死。Worker Pool 线程中的业务代码应周期性轮询 [`RequestContext::isCancelled()`](../api/http.md#requestcontext)，及时感知超时、对端断连或停机取消信号。

### 示例

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/net/server.h"

#include <chrono>
#include <thread>

bool registerOffloadedRoute(httpserver::Server& server) {
```

</details>

```cpp
    return server.Get(
        "/api/compute",
        [](httpserver::RequestContext& ctx) {
            for (int i = 0; i < 20; ++i) {
                if (ctx.isCancelled()) {
                    ctx.response.setStatus(httpserver::HttpStatus::kServiceUnavailable);
                    ctx.response.setBody("cancelled");
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            ctx.response.setStatus(httpserver::HttpStatus::kOk);
            ctx.response.setBody("done");
        },
        httpserver::ExecMode::kWorkerPool);
}
```

阻塞磁盘读是最常见的卸载场景，框架内置了专用的安全静态文件处理器：[挂载于 Worker Pool 的安全静态文件服务](#static-file-security)。

---

<a id="static-file-security"></a>
## 挂载于 Worker Pool 的安全静态文件服务

### 问题

静态文件服务直接面对外部路径输入，存在四类典型漏洞：`..` 目录穿越、符号链接替换引发的 TOCTOU 越权读取、打开命名管道（FIFO）导致 Worker Pool 线程永久阻塞，以及直接调用 `sendfile()` 绕过 [Transport](03-transport-and-tls.md#socket-free-transport) 导致 HTTPS 失效。

### 概念：描述符安全的 StaticFileHandler

- **[`StaticFileHandler`](../api/http.md#staticfilehandler)**：通过 [`StaticFileConfig`](../api/http.md#staticfileconfig) 创建的独立静态文件处理器，设计为挂载在 [`ExecMode::kWorkerPool`](../api/router-and-middleware.md#execmode) 上：
  - 启动期校验 `rootDir` 可作为目录打开，且单文件大小不超过 [`kMaxAllowedStaticFileBytes`](../api/http.md#kmaxallowedstaticfilebytes)（2 MiB）并留足 `headerHeadroom` 不突破 `maxWriteBufferBytes`。
  - 接收 [`Router`](../api/router-and-middleware.md#router) 原样透传的 `*filepath` 参数，执行一次严格路径解码，拒绝目录穿越与非法字节。
  - 逐段调用 `openat(O_NOFOLLOW)` 防全链路符号链接 TOCTOU，末段附带 `O_NONBLOCK` 防止打开 FIFO 阻塞 Worker Pool 线程。
  - 通过 `fstat(S_ISREG)` 确认为常规文件后基于文件修改时间与字节大小生成弱 `ETag`：若请求携带匹配的 `If-None-Match`（单值、逗号列表或 `*`），`GET`/`HEAD` 直接返回无包体的 `304 Not Modified`（零正文磁盘读）；否则封顶读入内存并统一经 [`HttpResponse`](../api/http.md#httpresponse) 与 [Transport](03-transport-and-tls.md#socket-free-transport) 发送，兼容明文与 HTTPS。目录、不存在路径以及 `EACCES`/`EPERM` 权限拒绝统一返回 `404` 以隐藏目录结构且不污染 `5xx` 指标。
  - 同时提供 `makeHandler()`（通配路径如 `/static/*filepath`）与 `makeFixedFileHandler()`（固定文件如 `index.html`）。

### 示例

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/http/static_file_handler.h"
#include "httpserver/net/server.h"

#include <string>

bool mountStaticFiles(httpserver::Server& server, const std::string& rootDir) {
```

</details>

```cpp
    httpserver::StaticFileConfig cfg;
    cfg.rootDir = rootDir;
    cfg.paramName = "filepath";

    std::string err;
    auto handler = httpserver::StaticFileHandler::create(cfg, &err);
    if (!handler) {
        return false;
    }

    return server.Get("/", handler->makeFixedFileHandler("index.html"),
                      httpserver::ExecMode::kWorkerPool, &err) &&
           server.Get("/static/*filepath", handler->makeHandler(),
                      httpserver::ExecMode::kWorkerPool, &err);
}
```

完整实操步骤见指南[将慢业务或静态文件卸载到 Worker Pool](../guides/offload-blocking-handlers.md)。当服务需要重启或发布时，在途连接与在途 Worker 任务如何无泄漏收尾？进入下一节：[Drain Window 与三阶段非阻塞优雅停机](#drain-window-and-graceful-shutdown)。

---

<a id="drain-window-and-graceful-shutdown"></a>
## Drain Window 与三阶段非阻塞优雅停机

### 问题

进程收到 `SIGTERM` 时，可能同时存在正在传输的响应、尚未完成的 Worker 任务以及大量空闲 Keep-Alive 连接。直接杀死线程或 `detach()` 会造成悬空指针与数据损坏；若在信号处理函数里直接调用加锁逻辑又会触发异步信号安全死锁。

### 概念：三阶段停机、Drain Window 与 SignalBridge

- **Drain Window**：由 [`Server::stop()`](../api/net.md#server) 触发、锚定单一全局截止时间（[`ServerConfig`](../api/net.md#serverconfig) 的 `drainTimeout`，默认 5s）的有界网络排空期。Drain Window 只约束网络排空与拒绝新准入，与随后的线程回收阶段明确分离。
- **三阶段停机顺序**（全程零 `detach()`）：
  1. **停止接入并进入 Drain Window**：Main Loop 关闭监听停止接受新连接；空闲连接立即收尾，在途请求与排队响应允许在 Drain Window 内完成；新请求或新 `Expect: 100-continue` 统一拒绝（`503`）。
  2. **到期强收与排空 Worker Pool**：Drain Window 到期时，归属 Loop 强制关闭剩余连接并取消在途协作令牌；外部线程在 Loop 仍存活期间等待 Worker Pool 全部退出，保证迟到结果由存活中的归属 Loop 安全丢弃并归还全部 Offload Quota。
  3. **回收全部事件循环**：销毁跨线程唤醒通道并 `join()` 全部 Sub Loop 与 Main Loop。
- **[`SignalBridge`](../api/net.md#signalbridge)**：可选的应用层自管道信号桥接（`pipe2(O_NONBLOCK | O_CLOEXEC)`），将操作系统信号生命周期与核心 [`Server`](../api/net.md#server) 解耦。POSIX 信号处理器内仅调用异步信号安全的 [`SignalBridge::writeSignalByte()`](../api/net.md#signalbridge) 或 `notify()`，主线程在 `wait()` 返回 [`SignalWaitResult::kSignaled`](../api/net.md#signalwaitresult) 后再安全调用 [`Server::stop()`](../api/net.md#server) 与 [`Server::wait()`](../api/net.md#server)。

### 示例

<details>
<summary>展开头文件与函数框架</summary>

```cpp fold-preamble
#include "httpserver/net/server.h"
#include "httpserver/net/signal_bridge.h"

#include <chrono>

void waitAndStop(httpserver::Server& server, httpserver::SignalBridge& bridge) {
```

</details>

```cpp
    int signum = 0;
    const httpserver::SignalWaitResult res =
        bridge.wait(std::chrono::milliseconds{5000}, &signum);
    if (res == httpserver::SignalWaitResult::kSignaled) {
        server.stop();
        server.wait();
    }
}
```

完整 POSIX 信号处理器安装与卸载步骤见指南[接入 SignalBridge 实现 SIGINT/SIGTERM 优雅停机](../guides/graceful-shutdown-and-signals.md)。

### 下一步

并发模型与生命周期已闭环，最后一章介绍高并发用户态 Session 管理与异步可观测性：[5. 线程安全 Session 与异步可观测性](05-session-and-observability.md)。
