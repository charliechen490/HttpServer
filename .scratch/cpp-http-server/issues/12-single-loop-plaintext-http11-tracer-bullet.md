# 12: 单 Loop 明文 HTTP/1.1 端到端贯通切片（GET /ping）

**What to build:** 交付第一条贯穿全栈的可运行明文 HTTP/1.1 垂直切片，打通连续 `Buffer`、纯 Linux `EpollPoller` 与 `SocketOps`、单 Loop **Main Loop**（`ioThreads == 0`）、以 **ConnId** 寻址的 **Connection** 与无 socket 依赖的 `PlainTransport`、基础 HTTP/1.1 解析与序列化，在真实 Linux loopback 上端到端服务 `GET /ping` 与 `HEAD /ping` Keep-Alive 请求。

**Blocked by:** 11: Linux 开发容器、CMake 构建预设与 Sanitizer 最小闭环

**Status:** ready-for-agent

- [ ] 连续 `Buffer`（默认初始容量 `4 KiB`，无固定 prepend 预留）严格区分 `size()` 与 `capacity()` 绝不越界写入，空间不足时优先前移复用再扩容，空载且 `capacity() > 64 KiB` 时通过 `swap` 强制归还多余堆容量；`readv()` 栈上 `64 KiB` `extrabuf` 聚散读落实零预算守卫（剩余预算为 `0` 时不调用 `readv()` 以防误判 EOF）与双 `iovec` 总长封顶，`readableView()` 返回严格临时只读借用且任何修改立即使其失效；`unit` 测试覆盖上述全部不变量。
- [ ] 纯 Linux `EpollPoller`（`epoll_create1(EPOLL_CLOEXEC)`、默认水平触发 LT，不启用 ET 与 `EPOLLONESHOT`）与 `SocketOps`（非阻塞监听、`accept4(..., SOCK_NONBLOCK | SOCK_CLOEXEC)`、`send`/`sendmsg` 统一附带 `MSG_NOSIGNAL`）严格隐藏于私有实现内部，不向上层对外头文件泄露 Linux 系统头。
- [ ] 单 Loop **Main Loop**（`ioThreads == 0`）使用单调递增、永不复用的 64 位 **ConnId**（低位区间保留给控制描述符哨兵 ID），`std::shared_ptr<Connection>` 严格仅存于归属 Loop 连接表与当前回调栈帧，关闭按“移除 **ConnId** 使 ID 失效 → 删除定时项 → `EPOLL_CTL_DEL(nullptr)` → 关闭描述符”四步同步执行。
- [ ] **Connection** 独占 socket、线缆发送缓冲、应用接收缓冲与 `epoll` 事件维护，内部组合无 socket 依赖的 `PlainTransport`，落实完整按需写规则（队空直写 Fast Path、非空追加、部分写挂 `EPOLLOUT`、清空摘除 `EPOLLOUT`）。
- [ ] 基础 HTTP/1.1 解析与序列化物化自持有 `HttpRequest`，共享扁平 ASCII 小写归一化 `HeaderMap`（对外 `set`/`add` 返回 `[[nodiscard]] bool` 校验 `tchar` 与控制字符，入站严检 `tchar`、禁止冒号前空白与非法控制字符），支持 `GET`/`HEAD` Keep-Alive 与值语义整对象重置，`HttpResponse` 默认 `HTTP/1.1`、内置标准状态短语并正确计算 `Content-Length`。
- [ ] 真实 Linux loopback `integration` 测试绑定临时端口 `0`，连续发送多条 Keep-Alive `GET /ping` 与 `HEAD /ping` 请求验证状态码/响应头/正文完整准确，优雅停机干净退出并通过 `asan-ubsan` 与 `tsan`。
