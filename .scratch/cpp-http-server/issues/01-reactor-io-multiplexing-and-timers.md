# Linux epoll 事件触发、唤醒、定时器与连接关闭机制调研

Type: research
Label: wayfinder:research
Status: resolved
Blocked by: None

## Question

针对纯 Linux 平台的 C++17 多线程 One Loop Per Thread Reactor 网络层，基于 Linux 官方 man-pages（`epoll(7)`、`epoll_create1(2)`、`epoll_ctl(2)`、`epoll_wait(2)`、`socket(2)`、`accept4(2)`、`fcntl(2)`、`open(2)`、`eventfd(2)`、`send(2)`、`sendmsg(2)`、`recv(2)`、`socket(7)`、`timerfd_create(2)`）与 OpenSSL 3.6.4 一手文档（`SSL_pending(3)`）核实以下技术事实与首版落地设计：

1. **纯 Linux `EpollPoller` 与触发模式**：`epoll_create1(EPOLL_CLOEXEC)` / `epoll_ctl` / `epoll_wait` 的边界语义；在 One Loop Per Thread 下采用 LT、舍弃 ET 与 `EPOLLONESHOT` 的取舍依据；监听非阻塞、`accept4(..., SOCK_NONBLOCK | SOCK_CLOEXEC)`、按需注册 `EPOLLOUT` 的完整规则、单连接背压硬上限与每轮收发预算。
2. **跨线程唤醒原语**：`eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)` 的 8 字节计数、饱和 `EAGAIN`、`EINTR` 语义；互斥队列与 `eventfd` 的零丢失唤醒读写时序及停机顺序（去掉易出错的原子去重标记）。
3. **连接定时器组织**：单容器 `std::multimap<Deadline, ConnId>` 配合 `steady_clock`（`CLOCK_MONOTONIC`）与 `epoll_wait` 毫秒向上取整的实现边界；为何首版不用 `timerfd` 以及何时再考虑时间轮。
4. **关闭状态机、连接身份、`SIGPIPE` 与 TLS 配合**：区分对端半关闭（`EPOLLRDHUP` / `recv() == 0`）与致命错误（`EPOLLERR` / `SO_ERROR != 0` / 无残留 `EPOLLHUP`）；`epoll_event.data.u64 = connId` 的查表销毁顺序与 `CLOEXEC` 精确语义；Memory BIO 下 `SSL_has_pending()` 行为与 `MSG_NOSIGNAL` 抑制 `SIGPIPE` 的结论。

## Answer

基于 Linux 官方 man-pages（`man7.org`）与本地 OpenSSL 3.6.4 manpage（`SSL_pending.3ssl`），首版纯 Linux 核心结论如下（详见 [完整调研报告](../research/01-reactor-io-multiplexing-and-timers.md)）：

1. **纯 Linux `EpollPoller` + 默认 LT**：直接封装 `epoll_create1(EPOLL_CLOEXEC)`、`Add`/`Update`/`Remove`（`epoll_ctl`）、`Wait`（`epoll_wait`）。LT 允许每轮限量收发，仍就绪的 socket 下轮继续报告、无丢事件且无需应用层就绪列表；ET 与 `EPOLLONESHOT` 首版均不启用（分别留一句取舍说明）。
2. **非阻塞监听、按需写与背压预算**：监听 socket 设为 `SOCK_NONBLOCK | SOCK_CLOEXEC`，新连接用 `accept4(..., SOCK_NONBLOCK | SOCK_CLOEXEC)`（妥善处理 `ECONNABORTED`/`EPROTO`/`EAGAIN`）。按需写规则：队空才直写 `send`/`sendmsg`；已有待发数据时追加队尾防乱序；部分写或 `EAGAIN`/`EWOULDBLOCK` 时留余量并挂 `EPOLLOUT`；队列清空立即 `EPOLL_CTL_MOD` 摘除 `EPOLLOUT`。设单连接待发硬上限（超限直关）与每轮 `accept`/读/写预算（首版比切 ET 更优先）。
3. **跨线程唤醒（互斥队列 + `eventfd`，无原子去重）**：去掉易引发 lost wakeup 的原子 pending 标记去重；生产者加锁入队解锁后向 `eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)` 写 `uint64_t{1}`（`EINTR` 重试、饱和 `0xfffffffffffffffe` 触发的 `EAGAIN` 安全忽略）；Loop 唤醒后**先**读 8 字节清零计数器，**再**加锁 `swap` 取走任务并于锁外执行，保证零丢失唤醒；停机时先停所有投递者，再摘除并关闭 `eventfd`。
4. **定时器（每 Loop 单容器 `std::multimap<Deadline, ConnId>`）**：统一覆盖 TLS 握手与 Keep-Alive 两类超时；每连接存迭代器直接 `erase`，实现 $O(\log N)$ 刷新、零额外系统调用与无过期墓碑膨胀。基于 `steady_clock`（`CLOCK_MONOTONIC`）计算 `epoll_wait` 超时并对正余量**向上取整到毫秒**（`(remaining_ns + 999'999) / 1'000'000`），每轮 I/O 及 `EINTR` 后按绝对截止时间重检；首版不用 `timerfd`，时间轮留到压测确认瓶颈时再引入。
5. **关闭逻辑区分半关闭与致命错误 + `connId` 身份模型**：半关闭（`EPOLLRDHUP` / `recv() == 0`）循环读至 `0` 后摘除 `EPOLLIN`/`EPOLLRDHUP`，让已收齐请求发完响应再关（无待处理数据则直关）；致命错误（`EPOLLERR`、`SO_ERROR != 0`、致命读写错或无可读残留的 `EPOLLHUP`）直接关闭。统一用 `epoll_event.data.u64 = connId`（控制 fd 用哨兵 ID），查表持局部 `std::shared_ptr<Connection>`；关闭顺序为 **失效 ID → 删定时项 → `EPOLL_CTL_DEL(nullptr)` → `close(fd)`**，省去 `Channel*` 裸指针、锚定回调与整批延迟释放。`CLOEXEC` 仅在成功执行 `exec` 系列调用时自动关闭 fd，不阻止 `fork()` 继承。
6. **TLS 与 `SIGPIPE`**：交叉引用 [`02-openssl3-nonblocking-memory-bio.md`](../research/02-openssl3-nonblocking-memory-bio.md)——LT/ET 都只看内核就绪，且 `SSL_has_pending()` 在仅收到半条不完整 TLS record 时也会返回 `1`，驱动路径应持续调用 `SSL_read_ex()` 至 `SSL_ERROR_WANT_READ`；Memory BIO 下明文 HTTP 与 TLS 密文统一走 `send()`/`sendmsg()` 加 `MSG_NOSIGNAL`（进程入口可选 `SIG_IGN` 兜底非 socket 写入）。
