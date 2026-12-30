# Linux `epoll` 事件触发、唤醒、定时器与连接关闭机制调研

- **对应 Issue**：[`../issues/01-reactor-io-multiplexing-and-timers.md`](../issues/01-reactor-io-multiplexing-and-timers.md)
- **调研范围**：纯 Linux 平台、C++17 多线程 One Loop Per Thread Reactor 网络层中的具体 `EpollPoller`、跨线程唤醒、连接定时器、关闭状态机与连接身份标识设计。
- **一手资料来源**：
  - Linux 官方 man-pages（`man7.org`）：[`epoll(7)`](https://man7.org/linux/man-pages/man7/epoll.7.html)、[`epoll_create1(2)`](https://man7.org/linux/man-pages/man2/epoll_create.2.html)、[`epoll_ctl(2)`](https://man7.org/linux/man-pages/man2/epoll_ctl.2.html)、[`epoll_wait(2)`](https://man7.org/linux/man-pages/man2/epoll_wait.2.html)、[`socket(2)`](https://man7.org/linux/man-pages/man2/socket.2.html)、[`accept4(2)`](https://man7.org/linux/man-pages/man2/accept.2.html)、[`fcntl(2)`](https://man7.org/linux/man-pages/man2/fcntl.2.html)、[`open(2)`](https://man7.org/linux/man-pages/man2/open.2.html)、[`eventfd(2)`](https://man7.org/linux/man-pages/man2/eventfd.2.html)、[`send(2)` / `sendmsg(2)`](https://man7.org/linux/man-pages/man2/send.2.html)、[`recv(2)`](https://man7.org/linux/man-pages/man2/recv.2.html)、[`socket(7)`](https://man7.org/linux/man-pages/man7/socket.7.html)、[`timerfd_create(2)`](https://man7.org/linux/man-pages/man2/timerfd_create.2.html)
  - OpenSSL 3.6.4 本地一手 manpage：`/opt/homebrew/opt/openssl@3/share/man/man3/SSL_pending.3ssl`（配合 TLS 专题调研报告 [`02-openssl3-nonblocking-memory-bio.md`](./02-openssl3-nonblocking-memory-bio.md)）
- **关联避坑文档**：[`../../../docs/reference/kama-pitfalls.md`](../../../docs/reference/kama-pitfalls.md)

---

## 1. 纯 Linux `EpollPoller`、LT 触发模式、按需写与背压预算

### 1.1 `EpollPoller` 职责边界与触发模式取舍

首版直接面向 Linux 实现具体的 **`EpollPoller`** 类（不做抽象基类或多平台分支），职责收敛为四个接口：

- 构造时调用 **`epoll_create1(EPOLL_CLOEXEC)`** 创建实例 fd（析构时 `close(epfd)`），在成功执行 `exec` 系列调用时自动关闭该 fd。
- **`Add(fd, events, id)` / `Update(fd, events, id)` / `Remove(fd)`**：分别封装 `epoll_ctl(epfd, EPOLL_CTL_ADD | EPOLL_CTL_MOD | EPOLL_CTL_DEL, fd, ...)`；其中 `epoll_event.data.u64` 统一写入连接 ID 或控制 fd 哨兵 ID（详见 §4.3），`EPOLL_CTL_DEL` 传入 `nullptr`。
- **`Wait(events, timeoutMs)`**：封装 `epoll_wait(epfd, events.data(), static_cast<int>(events.size()), timeoutMs)`，处理 `EINTR`。

来源：[`epoll(7)`](https://man7.org/linux/man-pages/man7/epoll.7.html)、[`epoll_create1(2)`](https://man7.org/linux/man-pages/man2/epoll_create.2.html)、[`epoll_ctl(2)`](https://man7.org/linux/man-pages/man2/epoll_ctl.2.html)、[`epoll_wait(2)`](https://man7.org/linux/man-pages/man2/epoll_wait.2.html)。

**触发模式取舍**：首版统一采用 **LT（水平触发，默认）** + 所有 fd 非阻塞：

- **LT 的实际优势**：每轮可以**限量**（budgeted）收发，仍然就绪的 socket 在下一轮 `epoll_wait` 中会继续被报告，不会丢事件，也无需维护应用层就绪列表（ready list）。
- **ET（`EPOLLET`）取舍**：仅在状态跃迁时通知一次，必须循环收发至 `EAGAIN`/`EWOULDBLOCK` 且需额外自建就绪列表防单连接饥饿，首版不启用（仅在压测证明重复唤醒成为瓶颈时再评估）。
- **`EPOLLONESHOT` 取舍**：One Loop Per Thread 下每个连接固定归属唯一 I/O 线程，不存在多线程并发抢占同一 fd，`EPOLLONESHOT` 只会增加每次事件后的 `EPOLL_CTL_MOD` 系统调用，不使用。

来源：[`epoll(7)`](https://man7.org/linux/man-pages/man7/epoll.7.html)、[`epoll_ctl(2)`](https://man7.org/linux/man-pages/man2/epoll_ctl.2.html)。

### 1.2 非阻塞监听、`accept4` 与读写处理预算

- **监听 socket 与新连接**：
  - 创建监听 socket 时直接使用 `socket(domain, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)`，确保监听 fd 本身非阻塞且带 `CLOEXEC`。
  - 接收新连接统一使用 **`accept4(listenFd, addr, addrlen, SOCK_NONBLOCK | SOCK_CLOEXEC)`**，原子设置非阻塞与 `CLOEXEC`，避免额外的 `fcntl(2)` 系统调用及多线程并发下的 fd 泄漏窗口。
  - Linux 上 `accept4()` 会把新连接上已挂起的网络错误直接作为错误码返回：`EAGAIN`/`EWOULDBLOCK` 表示当前队列为空，退出本轮 `accept` 循环；`ECONNABORTED`、`EPROTO` 等瞬时网络错误（客户端在完成三次握手后、被 `accept4()` 取走前发 RST 或协议错误）属于正常竞态，应记录/忽略并继续本轮循环，而非终止服务。
- **首版预算与公平性保护**：
  - 给每轮 **`accept`、读、写** 都设定处理预算（例如单轮最多 `accept` N 个新连接、单连接单轮最多读/写固定字节数或固定次数）。
  - 在 LT 模式下，到达预算后直接让出，未处理完的就绪连接下一轮 `epoll_wait` 会继续触发；对于首版稳定性与尾延迟，**落实每轮 `accept`/读/写预算和单连接待发背压上限，比切换 ET 更值得先做**。

来源：[`socket(2)`](https://man7.org/linux/man-pages/man2/socket.2.html)、[`accept4(2)`](https://man7.org/linux/man-pages/man2/accept.2.html)、[`epoll(7)`](https://man7.org/linux/man-pages/man7/epoll.7.html)。

### 1.3 按需注册 `EPOLLOUT` 的完整规则与背压硬上限

TCP 内核发送缓冲绝大多数时间都可写；在 LT 模式下常驻监听 `EPOLLOUT` 会导致 `epoll_wait` 持续立即返回并打满 CPU。首版统一遵循以下**完整按需写规则**：

1. **输出队列为空时**，才尝试直接调用非阻塞 `send()` / `sendmsg()`（携带 `MSG_NOSIGNAL`）；
2. **已有待发数据时**，新数据直接**追加到输出队列队尾**，避免新数据越过旧数据造成报文乱序；
3. **发生部分写或返回 `EAGAIN` / `EWOULDBLOCK` 时**，将未发余量保留在输出队列中，并注册 **`EPOLLOUT`**；
4. **`EPOLLOUT` 将输出队列完全清空后**，立即通过 `EPOLL_CTL_MOD` 摘除 **`EPOLLOUT`**。

- **单连接待发背压硬上限**：为每个连接的待发输出队列设置硬上限（如按配置字节数限制）。一旦追加新数据后超过硬上限，直接关闭该连接，防止慢客户端或对端不读取窗口耗尽服务端内存。

来源：[`epoll(7)`](https://man7.org/linux/man-pages/man7/epoll.7.html)、[`epoll_ctl(2)`](https://man7.org/linux/man-pages/man2/epoll_ctl.2.html)、[`send(2)`](https://man7.org/linux/man-pages/man2/send.2.html)。

### 1.4 饥饿（Starvation）防线

`epoll(7)` 在 “Possible pitfalls and ways to avoid them” 中明确指出：单连接持续到达海量数据时，若循环一直排空该 fd，会饿死同线程上的其他 fd（该问题并非 `epoll` 独有）。配合 §1.1 的 LT 触发模式与 §1.2 的每轮读/写/accept 预算，可在不维护应用层就绪列表的前提下直接避免单连接饥饿。

来源：[`epoll(7)`](https://man7.org/linux/man-pages/man7/epoll.7.html)。

### 1.5 TLS 驱动结论（交叉引用 Memory BIO 调研）

本项目 TLS 层采用非阻塞 **Memory BIO** 方案（详见 [`02-openssl3-nonblocking-memory-bio.md`](./02-openssl3-nonblocking-memory-bio.md)）。关于 `epoll` 就绪事件与 OpenSSL 内部缓冲的配合，首版结论明确为：

- **LT 和 ET 都只观察内核 socket 就绪，不感知 OpenSSL 用户态内部缓冲；且 `SSL_has_pending(ssl)` 在内部仍有未处理字节——包括只收到半条不完整 TLS record——时也会返回 `1`。**
- 因此，驱动路径**不能**仅靠 `while (SSL_has_pending(ssl))` 循环判定是否有可读数据而忽略 `SSL_ERROR_WANT_READ`；正确做法是在喂入密文到 `rbio` 后，持续调用 `SSL_read_ex()` 直到返回失败且 `SSL_get_error()` 为 `SSL_ERROR_WANT_READ`（或 `WANT_WRITE` / `ZERO_RETURN` / 致命错误），并在每次握手、读、写、关闭调用后排空 `wbio` 到连接输出队列，再交由 §1.3 的按需写规则发送。

来源：`/opt/homebrew/opt/openssl@3/share/man/man3/SSL_pending.3ssl`（OpenSSL 3.6.4）、[`02-openssl3-nonblocking-memory-bio.md`](./02-openssl3-nonblocking-memory-bio.md)。

---

## 2. 跨线程唤醒：互斥队列 + `eventfd`（不做原子标记去重）

### 2.1 `eventfd` 精确契约

每个 Sub-Reactor `EventLoop` 创建一个唤醒描述符：**`eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)`**（不设置 `EFD_SEMAPHORE`），注册 `EPOLLIN` 并分配专用哨兵 ID：

- **只需 1 个 fd**，内核维护一个 64 位无符号整数计数器。
- **读写契约**：`read`/`write` 缓冲区长度必须至少 **8 字节**（`uint64_t`，宿主机字节序），否则返回 `EINVAL`；非阻塞默认模式下（无 `EFD_SEMAPHORE`），一次 `read` 返回累加总和并将计数器**清零**，若计数器为 `0` 则返回 `EAGAIN`。
- **计数器饱和边界**：最大可存储值为 **`0xfffffffffffffffe`**（`0xffffffffffffffff` 为保留非法值，写入返回 `EINVAL`）；若本次 `write` 会导致计数器超过最大值，非阻塞模式下返回 **`EAGAIN`**——这说明计数器已经非零、目标 Loop 必然会被唤醒，因此 `EAGAIN` 可安全忽略。
- **`EINTR` 处理**：虽然已设 `EFD_NONBLOCK`，读写仍统一对 `EINTR` 重试。

来源：[`eventfd(2)`](https://man7.org/linux/man-pages/man2/eventfd.2.html)。

### 2.2 为何首版去掉原子 pending 标记去重

跨线程唤醒若引入原子布尔标记跳过 `write(eventfd)`，需要把“任务入队 / 解锁 / 读标记”与 Loop 侧“清标记 / 加锁交换队列 / 进入 `epoll_wait`”做成严格配对的全序/内存序协议。缺少这一严格时序约定时，容易出现 **lost wakeup**：新任务已入队但生产者看到旧标记为真而跳过 `eventfd` 写入，同时 Loop 刚清完标记、未看到新任务就进入 `epoll_wait` 睡下。

因此首版**直接采用互斥队列 + 每次入队无条件写 `eventfd`**，以极简的确定性正确性替代易错的原子去重优化（后续只有压测确认 `eventfd` 写入成为瓶颈时，再补充经过严格形式化验证的去重协议）。

### 2.3 首版精确唤醒协议与零丢失证明

- **投递端（任意线程）**：
  1. 加互斥锁，将任务追加到 `pendingTasks_`；
  2. 解锁；
  3. 向 `eventfd` 写入 8 字节 `uint64_t{1}`（`EINTR` 重试；计数器饱和 `EAGAIN` 安全忽略）。
- **消费端（归属 I/O 线程唤醒后）**：
  1. **先**从 `eventfd` 读取 8 字节 `uint64_t` 将内核计数器清零（`EINTR` 重试；`EAGAIN` 忽略）；
  2. **再**加互斥锁，将 `pendingTasks_` 与局部变量 `tasks` 执行 `swap`；
  3. 解锁后，在锁外逐个执行 `tasks`。

**为何“先读清零 `eventfd`、再锁内 `swap` 队列”保证零丢失唤醒**：
- 若生产者步骤 3（写 `eventfd`）发生在消费者步骤 1（读清零）**之前**：生产者步骤 1（锁内入队）必然早于消费者步骤 2（锁内 `swap`），因此该任务一定会被本次 `swap` 取走并执行。
- 若生产者步骤 3（写 `eventfd`）发生在消费者步骤 1（读清零）**之后**：本次 `write(1)` 使计数器重新变成 `>= 1`，即使消费者本轮 `swap` 没赶上该任务，下一轮 `epoll_wait` 也会立刻返回唤醒。

### 2.4 停机时序

关闭 `EventLoop` 时必须严格遵守：**先让所有任务投递者（producers，如 Acceptor、工作线程池等）停止投递并退出/join，再从 `EpollPoller` 中 `EPOLL_CTL_DEL` 摘除并 `close(eventfd)`**，避免已关闭 fd 后仍有生产者向旧 fd 号执行 `write()`（若该 fd 号已被新打开对象复用，会造成数据污染）。

---

## 3. 定时器：首版单容器 `std::multimap<Deadline, ConnId>`

因 Issue 03 已涉及 **TLS 握手超时**与 **Keep-Alive 空闲超时**两类超时，首版每个 `EventLoop` 只维护**一个**有序容器：

```cpp
using Deadline = std::chrono::steady_clock::time_point;
using TimerMap = std::multimap<Deadline, ConnId>;
```

- **单连接绑定迭代器**：每个连接保存自身当前定时项的 `TimerMap::iterator`（以及是否有效的标记）。刷新或关闭连接时直接 `timers.erase(it)`（必要时以新截止时间 `emplace` 并更新迭代器）：
  - 刷新与取消复杂度为 **$O(\log N)$**（`std::multimap` 迭代器在插入/删除其他元素时不失效）；
  - 同 Loop 刷新**零额外系统调用**；
  - 容器条目数**严格受活跃连接数约束**，不存在惰性删除导致的过期墓碑膨胀。
- **单调时钟与 `epoll_wait` 毫秒向上取整**：
  - 统一使用 `std::chrono::steady_clock`（Linux 下对应 **`CLOCK_MONOTONIC`**），不受墙上时钟调整影响；`epoll_wait(2)` 的 `timeout` 参数本身同样基于 `CLOCK_MONOTONIC` 度量。
  - 设 `remaining_ns = nextDeadline - now`：若 `remaining_ns <= 0` 则先处理到期连接；若 `remaining_ns > 0`，必须**向上取整到毫秒**：
    ```cpp
    int timeoutMs = static_cast<int>((remaining_ns + 999'999) / 1'000'000);
    ```
    避免亚毫秒正余量向下截断成 `0` 造成 `epoll_wait` 忙轮询。无定时项时传 `-1` 无限阻塞。
- **每轮 I/O 后与 `EINTR` 后重检**：
  - I/O 事件、跨线程 `eventfd` 唤醒或信号打断（`EINTR`）都会让 `epoll_wait(2)` 提前返回；因此每次 `epoll_wait` 返回后都应取当前 `steady_clock::now()`，按**绝对截止时间** `it->first <= now` 循环处理所有已到期条目。
- **为何首版不用 `timerfd`**：`timerfd_create(2)` 需为每个 Loop 多维护 1 个 fd，且队头变动与到期都要额外执行 `timerfd_settime()` / `read(8B)` 系统调用；首版直接复用 `epoll_wait(timeout)` 更简洁且零额外 fd。
- **演进路径**：时间轮（timing wheel）留到压测确认 `std::multimap` 成为真实性能瓶颈时再引入。

来源：[`epoll_wait(2)`](https://man7.org/linux/man-pages/man2/epoll_wait.2.html)、[`timerfd_create(2)`](https://man7.org/linux/man-pages/man2/timerfd_create.2.html)。

---

## 4. 关闭逻辑、`SIGPIPE` 与 `connId` 连接身份模型

### 4.1 区分半关闭与致命错误

`epoll_ctl(2)` 规定 `EPOLLERR` 与 `EPOLLHUP` 无需显式注册、`epoll_wait(2)` 始终监控；`EPOLLRDHUP` 需显式注册。关闭处理不能一刀切，而应**按状态区分**：

| 触发条件 | 精确含义 | 首版处理动作 |
| --- | --- | --- |
| **对端半关闭**（`EPOLLRDHUP` 或 `recv() == 0`） | 对端发来 FIN 关闭了写半部；但内核接收缓冲中**仍可能有未读完的请求数据**（`recv(2)` 仅在读尽且对端有序关闭时返回 `0`） | 循环 `recv()` 读至返回 `0`（或受本轮预算限制下轮继续）；确认读到 `0` 后，通过 `EPOLL_CTL_MOD` 从 `epoll` **摘除 `EPOLLIN` 和 `EPOLLRDHUP`**，让已收齐的请求完成响应发送后再关闭（若无待处理请求或待发响应，则直接关闭） |
| **致命 socket 错误**（`EPOLLERR`、`SO_ERROR != 0`、致命 `recv`/`send` 错误、或无残留可读数据的 `EPOLLHUP`） | 连接已不可恢复（如收到 RST、挂起错误码非零、对端完全挂断） | 可通过 `getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len)` 取回并清除挂起错误码用于日志；**直接清理关闭连接** |

来源：[`epoll_ctl(2)`](https://man7.org/linux/man-pages/man2/epoll_ctl.2.html)、[`recv(2)`](https://man7.org/linux/man-pages/man2/recv.2.html)、[`socket(7)`](https://man7.org/linux/man-pages/man7/socket.7.html)。

### 4.2 `SIGPIPE` 抑制结论

向对端已关闭的 TCP 流 socket 写入数据会触发 `SIGPIPE`（默认终止进程）。

- **明确结论**：沿用 Memory BIO 时，**明文 HTTP 与 TLS 密文统一走 `send()` 或 `sendmsg()` 并附加 `MSG_NOSIGNAL`**，让信号抑制直接落在实际的 socket 写入路径上（失败时仅返回 `-1` 且 `errno == EPIPE`，与 `ECONNRESET` 一并按正常断开处理）。
- 可执行服务进程入口可选设置 `sigaction(SIGPIPE, SIG_IGN, nullptr)`，作为管道等非 socket 写入路径的兜底防护。

来源：[`send(2)` / `sendmsg(2)`](https://man7.org/linux/man-pages/man2/send.2.html)。

### 4.3 `epoll_event.data.u64 = connId` 与无裸指针销毁时序

首版**统一使用单调递增的 64 位 `connId` 作为连接身份**，彻底放弃 `epoll_event.data.ptr` 裸指针方案：

1. **统一键**：
   - `epoll_event.data.u64 = connId`（为 `listenfd`、`eventfd` 等控制 fd 保留专用哨兵 ID，如 `kListenId`、`kWakeupId`）；
   - `std::multimap<Deadline, ConnId>` 定时器存 `ConnId`；
   - 跨线程回投任务（如业务线程回写响应）同样携带 `ConnId`。
2. **归属 Loop 查表 + 局部强引用**：
   - 事件分发、定时器到期与跨线程任务执行前，统一在归属 `EventLoop` 的连接表（如 `std::unordered_map<ConnId, std::shared_ptr<Connection>>`）中按 `connId` 查找；未命中则直接忽略。
   - 命中后在回调期间持有局部 **`std::shared_ptr<Connection>`** 强引用，保证即使回调内部触发连接关闭也不会在执行中途析构自身。
3. **关闭四步严格顺序**：
   1. **先使 ID 失效**（从连接表中 `erase(connId)`）；
   2. **删除定时项**（`timers.erase(timerIt)`）；
   3. **`epoll_ctl(epfd, EPOLL_CTL_DEL, fd, nullptr)`**（Linux 2.6.9+ 允许传 `NULL`）；
   4. **`close(fd)`**。
   - **收益**：同一 `epoll_wait` 返回批内若后续还残留该连接的旧事件，按 `connId` 查表直接未命中并安全丢弃；跨线程任务与 OS fd 号复用也完全不会发生 ABA 误操作——**直接省去了 `Channel*` 裸指针、回调 `tie` 锚定和整批延迟释放的组合复杂度**。
4. **`CLOEXEC` 精确语义与 `dup`/`fork` 提醒**：
   - `EPOLL_CLOEXEC` / `SOCK_CLOEXEC` / `EFD_CLOEXEC` / `O_CLOEXEC` / `FD_CLOEXEC` 的作用是：**在进程成功执行 `exec` 系列调用（如 `execve(2)`）时自动关闭该 fd**（若 `exec` 失败则保持打开）；它**不阻止 `fork()` 复制/继承该 fd**。
   - 由于 `epoll` 关联的是底层 open file description（而非整数 fd 号），只要 `dup()` 或 `fork()` 后仍有其他副本指向同一打开文件描述，仅 `close()` 其中一个副本并不会从 `epoll` 中自动移除；因此关闭前必须显式执行 `EPOLL_CTL_DEL`。

来源：[`epoll_ctl(2)`](https://man7.org/linux/man-pages/man2/epoll_ctl.2.html)、[`epoll(7)`](https://man7.org/linux/man-pages/man7/epoll.7.html)、[`fcntl(2)`](https://man7.org/linux/man-pages/man2/fcntl.2.html)、[`open(2)`](https://man7.org/linux/man-pages/man2/open.2.html)。

---

## 5. 首版落地决策速查表

| 决策项 | 首版明确方案 | 核心理由与来源 |
| --- | --- | --- |
| Poller 结构与触发模式 | 纯 Linux 具体 **`EpollPoller`**（`epoll_create1(EPOLL_CLOEXEC)`），默认 **LT**；不用 `EPOLLONESHOT`，首版不切 ET | 每轮可限量收发，仍就绪的 socket 下轮继续报告、无需自建就绪列表；One Loop Per Thread 下无多线程抢占同一 fd（[`epoll(7)`](https://man7.org/linux/man-pages/man7/epoll.7.html)、[`epoll_create1(2)`](https://man7.org/linux/man-pages/man2/epoll_create.2.html)） |
| 监听、按需写与背压预算 | 监听 socket `SOCK_NONBLOCK \| SOCK_CLOEXEC` + `accept4(..., SOCK_NONBLOCK \| SOCK_CLOEXEC)`；队空才直写、非空追加队尾、未写完/EAGAIN 挂 `EPOLLOUT`、清空即摘；设单连接待发硬上限与每轮 accept/读/写预算 | 避免乱序与 LT 写忙轮询；防慢客户端耗尽内存及单连接饥饿（首版比切 ET 更优先）（[`accept4(2)`](https://man7.org/linux/man-pages/man2/accept.2.html)、[`send(2)`](https://man7.org/linux/man-pages/man2/send.2.html)） |
| 跨线程唤醒 | 互斥队列 + `eventfd(0, EFD_NONBLOCK \| EFD_CLOEXEC)`；先入队解锁再 `write(uint64_t{1})`，唤醒后先 `read(8B)` 清零再锁内 `swap`；停机先停投递者再摘除关闭 `eventfd` | 去掉易引发 lost wakeup 的原子标记去重；保证零丢失唤醒；饱和 `EAGAIN` 可安全忽略（[`eventfd(2)`](https://man7.org/linux/man-pages/man2/eventfd.2.html)） |
| 定时器 | 每 Loop 单一 **`std::multimap<Deadline, ConnId>`**（连接存迭代器直删）+ `steady_clock`（`CLOCK_MONOTONIC`）+ `epoll_wait` 毫秒**向上取整**；每轮 I/O/`EINTR` 后按绝对截止时间重检；不用 `timerfd` | 统一覆盖 TLS 握手与 Keep-Alive 两类超时，$O(\log N)$ 刷新、零额外 fd 与 syscall、无墓碑膨胀；时间轮留到压测成瓶颈再做（[`epoll_wait(2)`](https://man7.org/linux/man-pages/man2/epoll_wait.2.html)、[`timerfd_create(2)`](https://man7.org/linux/man-pages/man2/timerfd_create.2.html)） |
| 关闭状态机 | 半关闭（`EPOLLRDHUP` / `recv()==0`）读尽后摘 `EPOLLIN`/`EPOLLRDHUP` 等响应发完再关；致命错误（`EPOLLERR`、`SO_ERROR!=0`、致命读写错、无可读残留的 `EPOLLHUP`）直接关闭 | 既不丢弃 FIN 前未读请求数据，也不在致命错误上浪费收尾（[`epoll_ctl(2)`](https://man7.org/linux/man-pages/man2/epoll_ctl.2.html)、[`recv(2)`](https://man7.org/linux/man-pages/man2/recv.2.html)、[`socket(7)`](https://man7.org/linux/man-pages/man7/socket.7.html)） |
| 连接身份与销毁 | `epoll_event.data.u64 = connId`（控制 fd 用哨兵 ID），定时器/跨线程任务统一按 `connId` 查表 + 局部 `shared_ptr`；关闭顺序：失效 ID → 删定时项 → `EPOLL_CTL_DEL(nullptr)` → `close(fd)` | 同批旧事件查表即未命中、防 fd 复用 ABA；省去 `Channel*` 裸指针与整批延迟释放；`CLOEXEC` 仅在成功 `exec` 时关闭 fd（[`epoll_ctl(2)`](https://man7.org/linux/man-pages/man2/epoll_ctl.2.html)、[`fcntl(2)`](https://man7.org/linux/man-pages/man2/fcntl.2.html)） |
| TLS 与 `SIGPIPE` | TLS 走 Memory BIO：持续 `SSL_read_ex` 至 `SSL_ERROR_WANT_READ`（不单靠 `SSL_has_pending()`）；明文与 TLS 密文统一走 `send()`/`sendmsg()` + `MSG_NOSIGNAL`（入口可选 `SIG_IGN` 兜底） | LT/ET 均只看内核就绪且半条 TLS record 也会令 `SSL_has_pending()` 为 `1`；信号抑制直接落在 socket 写入路径（`SSL_pending.3ssl`、[`send(2)`](https://man7.org/linux/man-pages/man2/send.2.html)） |
