# 自研高并发线程安全 C++17 Linux HTTP/HTTPS 服务框架规格说明

Status: ready-for-agent
ADR References: ADR-0001, ADR-0002, ADR-0003

## Problem Statement

开发者希望从零构建一套面向 Linux 的高并发、线程安全 C++17 HTTP/HTTPS 服务框架，用作工程化实践与真实高并发性能验证的基石，同时避免继承只读参考实现中的一系列结构性缺陷：

- **并发安全与连接所有权失控**：参考实现在多线程 I/O 下无锁读写全局 TLS 连接表、无锁访问 **Session** 存储与单个 **Session** 键值表，并使用非线程安全且非密码学的随机数生成器；后台保活线程被直接 `detach()`，析构期存在悬空访问风险。
- **TLS 路径残缺与加密绕过**：响应发送路径直接写入明文连接而绕过 TLS 加密；最低协议版本配置逻辑反转（配置 TLS 1.2 反而禁用 TLS 1.2）；默认密码套件含拼写错误；内存 BIO 读写与握手输出未形成闭环，也未妥善处理 EOF 与部分写重试。
- **HTTP/1.1 协议与安全防御薄弱**：`swap()` 漏换请求体字段导致 Keep-Alive 复用串包；方法解析遗漏 `HEAD`；`Content-Length` 依赖无校验 `std::stoi`；Header 大小写敏感；缺失增量 `chunked` 解码、请求走私防护与长度硬上限；响应默认空版本号与空状态短语，长连接漏补 `Content-Length`。
- **路由与中间件设计脆弱**：动态路由线性扫描正则且参数名硬编码为 `param1`，回调分支甚至传错未填充参数的请求对象；中间件依赖抛出响应异常实现短路；CORS 预检响应残缺且未动态回显 `Origin`。
- **工程化与验证闭环缺失**：缺乏跨平台的日常开发容器流程、显式源文件 CMake 构建、ASan/UBSan/TSan 自动化零竞争/零泄漏门禁，以及真实 Linux 裸机上可复现的高并发压测基准与报告机制。

## Solution

在工作区根目录独立自研一套面向 Linux `epoll` 的 C++17 高并发、精确线程安全 HTTP/HTTPS 服务框架，覆盖从网络核心到端到端验证与压测的完整闭环：

- **主从 Reactor 与确定性连接所有权**：基于纯 Linux `epoll` 实现 **Main Loop** + **Sub Loop**（支持退化为单 Loop 模式）的 One-Loop-Per-Thread 架构；每条 **Connection** 仅由归属 Loop 独占并通过单调递增、永不复用的 64 位 **ConnId** 寻址，杜绝 stale event、fd 复用 ABA 与跨线程销毁风险。
- **混合执行与非阻塞三阶段优雅停机**：轻量请求默认在归属 Loop 同步执行；阻塞或 CPU 密集型路由显式卸载至可选的有界 **Worker Pool**，并由全局 **Offload Quota** 统一封顶在途总量。停机时将有界 **Drain Window** 与线程回收分离，外部生命周期线程在 Loop 存活期间等待 **Worker Pool** 退出以排空或丢弃迟到结果，全程零 `detach()`。
- **统一 Buffer 与无 socket 依赖的 Transport**：由 **Connection** 独占 socket、线缆发送缓冲、应用接收缓冲、收发预算与定时器，组合无 socket 依赖的 **Transport**（明文直通或 OpenSSL 3 Memory BIO TLS 1.2/1.3），从类型与分层上根除绕过加密发送的路径，并支持零 socket 的确定性 TLS 单元测试。
- **RFC 合规 HTTP/1.1 增量解析与安全静态文件**：提供增量消费、零拷贝扫描转自有存储的报文模型，严格防御请求走私、`chunked`/trailer 边界、`Expect: 100-continue` 与 Keep-Alive 重置漏洞；提供挂载于 **Worker Pool**、防全链路符号链接 TOCTOU 与 FIFO 挂起的独立静态文件处理器。
- **只读无锁路由树与无异常洋葱中间件**：启动前冻结路径优先 Segment Trie 与单一全局洋葱中间件链，运行期零锁、零堆分配分发；内置合规的 CORS 中间件，消除异常控流。
- **高并发线程安全 Session 与异步可观测性**：提供 64 分片缓存行对齐的 **Session** 存储、单 **Session** 细粒度无嵌套锁、CSPRNG 会话 ID、RFC 6265 严格 Cookie 与基于 **Main Loop** 定时器的增量清理；配套双缓冲有界丢弃异步日志、单写者零争用指标累加与零 JSON 依赖的 Prometheus 文本指标处理器。
- **容器化验证与真实 Linux 压测闭环**：提供统一 Linux 开发容器与四套 CMake 构建预设（重点覆盖 ASan+UBSan 与 TSan 三段式自动化门禁）、单二进制端到端示例服务、只读裸机环境预检与 6 场景可复现压测套件。

## User Stories

### Reactor 网络核心与连接生命周期

1. 作为框架使用者，我希望配置 `ioThreads > 0` 时由 **Main Loop** 专职接入连接并按轮询分发至多个 **Sub Loop**，以便充分利用多核 CPU 处理高并发网络 I/O。
2. 作为框架使用者与测试作者，我希望在 `ioThreads == 0` 时框架退化为单个 **Main Loop** 同时承担接入与 I/O，以便编写确定性、易复现的端到端测试。
3. 作为框架维护者，我希望每条 **Connection** 使用 **Main Loop** 分配的单调递增、永不复用的 64 位 **ConnId** 作为唯一标识，以便在同批 `epoll_wait` 残留事件、OS fd 复用（ABA）及迟到跨线程回调场景下安全降级为无害查表未命中。
4. 作为框架维护者，我希望每条 **Connection** 的所有权严格限制在归属 **Sub Loop**（或单 Loop 模式下的 **Main Loop**）内部并按“失效 ID → 删除定时项 → 从 `epoll` 移除 → 关闭 fd”四步同步销毁，以便确保 socket 与 TLS 状态始终在归属线程上确定性释放。
5. 作为运维人员，我希望服务启动期校验进程 `RLIMIT_NOFILE` 是否足以容纳配置的 `maxConnections` 与预留描述符并在不足时立即 fail-fast，以便在上线前暴露文件描述符配额错误。
6. 作为运维人员，我希望运行期遇到 `EMFILE`/`ENFILE` 时框架自动临时摘除监听描述符的 `EPOLLIN` 并在短退避定时器（默认 50ms）后重新挂载，以便在描述符耗尽时避免 CPU 忙等风暴。
7. 作为高并发客户端，我希望框架在默认的 `epoll` 水平触发（LT）模式下对每轮 `accept` 尝试次数、单连接读字节与写字节施加预算限制，以便防止个别活跃连接或接入风暴饿死同 Loop 的其他连接。
8. 作为服务端开发者，我希望框架区分对端半关闭（读尽后摘除读事件并允许已收齐请求发完响应）与致命 socket 错误（立即销毁），以便避免客户端正常半关闭时丢失在途响应。
9. 作为服务端开发者，我希望通过线程安全、幂等且异步的 `Server::stop()`（及可选的应用程序自管道信号桥接）触发三阶段优雅停机，并让 **Drain Window** 仅约束网络排空与拒绝新准入，以便在不 `detach()` 任何线程的前提下安全完成在途请求收尾与资源回收。
10. 作为服务端开发者，我希望跨线程唤醒使用“先读清零 `eventfd`，再锁内 `swap` 取走任务并在锁外执行”的无原子去重方案，以便彻底消除丢失唤醒竞态。

### 多维超时与混合 Worker Pool 卸载

11. 作为运维人员，我希望每条 **Connection** 在归属 Loop 的单个 `std::multimap` 定时器容器中以单活跃定时项归并 `handshakeTimeout`、`headerTimeout`、`bodyTimeout`、`idleTimeout`、`shutdownTimeout`、`writeStallTimeout` 与 `workerTimeout`，以便以 O(log N) 成本精准控制各阶段资源回收。
12. 作为服务端开发者，我希望 `writeStallTimeout` 在出站待发数据总量从 0 变为非 0 时立即激活、仅在底层 socket 实际写出大于 0 字节时滑动重置并在归零时清除，以便及时清理只收不读或假死慢客户端。
13. 作为框架使用者，我希望默认轻量路由在归属 **Sub Loop** 上同步执行，以便零跨线程调度开销地获得最优吞吐与尾延迟。
14. 作为服务端开发者，我希望阻塞 I/O 或 CPU 密集型路由能显式标记为 `ExecMode::WorkerPool`，通过明确的所有权移动结构体将请求与响应卸载到有界 **Worker Pool**，以便防止慢业务阻塞同 Loop 上的快路径请求。
15. 作为运维人员，我希望框架以全局 **Offload Quota**（`maxOutstandingTasks`）同时约束排队任务、运行中任务与待消费结果总数，并在配额耗尽或端到端 `workerTimeout` 到期时按 RFC 9110 向客户端返回 `503 Service Unavailable`，以便保护内存与线程池不被雪崩拖垮。
16. 作为服务端开发者，我希望在卸载 Handler 内通过 `RequestContext::isCancelled()` 周期性感知超时、断连或停机协作式取消信号，以便尽早放弃无效计算并在停机后顺利完成线程回收。
17. 作为 HTTP/1.1 Pipelining 客户端，我希望连续发送慢卸载请求 A 与快请求 B 后保持静默时，框架在 A 完成解除单飞后能主动推进已缓存的用户态或 TLS 数据并依序返回 A 和 B，以便避免后续请求无新 `epoll` 事件而永久卡死。
18. 作为运维人员，我希望在 `Drain Window` 到期时仍未完成的慢 Handler 的迟到结果能被存活中的归属 Loop 安全丢弃并归还全部 **Offload Quota**，随后再由外部线程销毁 `eventfd` 并回收各 Loop，以便杜绝停机期悬空投递与泄漏。

### 用户态 Buffer 与统一明文/TLS Transport

19. 作为框架维护者，我希望连续 `Buffer` 严格区分 `size()` 与 `capacity()`、在空间不足时优先前移复用、在空载且超出缩容阈值时通过 `swap` 强制归还堆内存，以便避免越界写入与突发流量后的长期内存驻留。
20. 作为框架维护者，我希望 `Buffer` 的 `readv()` 聚散读在剩余预算为 0 时直接结束读取而不误判 EOF，并严格限制双 `iovec` 总长不超过单步预算，以便保障 LT 分轮公平性与正确 EOF 判定。
21. 作为安全敏感的服务端开发者，我希望所有上层逻辑仅通过 **Connection** 提供的统一发送与优雅关闭接口操作，由其内部无 socket 依赖的 **Transport** 负责明文直通或 TLS 加解密，以便从根本上杜绝上层绕过加密发包并让明文连接零 `SSL*` 内存开销。
22. 作为协议开发者，我希望入站软高水位在当前请求或 TLS 握手/读取仍需更多输入才能前进时绝不无条件暂停读事件，同时辅以独立的应用层与 TLS 密文硬上限，以便兼顾交错场景下的防死锁推进与防内存无限增长。
23. 作为运维人员，我希望 HTTPS 出站字节总量完整计入待加密明文、固定在途块、`wbio` 与线缆发送缓冲，采用防整数溢出校验并为 TLS 记录封装与 `close_notify` 预留 `tlsWriteHeadroom`，以便杜绝大报文或慢客户端场景下的缓冲溢出与 OOM。
24. 作为安全与协议开发者，我希望 TLS **Transport** 使用 OpenSSL 3 Memory BIO 默认写模式与懒分配的固定 16 KiB 在途分块，并在每次失败后先同线程查询 `SSL_get_error()` 再校验并搬运 `wbio`，以便严格遵守 OpenSSL 写重试不变量并避免 `SSL_R_BAD_WRITE_RETRY`。
25. 作为高吞吐 HTTPS 用户，我希望队空直写 Fast Path 在明文与 TLS 下均受每轮预算约束，且当发送预算耗尽导致线缆队列清空但仍有待加密明文时主动向归属 Loop 安排下一轮推进，以便避免大响应尾段停滞。
26. 作为 HTTPS 客户端，我希望服务端主动关闭时将 `close_notify` 排入与响应相同的有序发送队列、待全部字节交给内核 TCP 后才执行 `shutdown(SHUT_WR)` 并有界读弃至真实 TCP EOF，以便可靠接收完整尾响应与合法关闭告警。
27. 作为 HTTPS 客户端，我希望在收到真实 TCP EOF 时框架先喂完剩余密文、将 `rbio` 的 EOF 返回值切换为 `0` 并继续推进 TLS 状态机，且默认保持 `SSL_OP_IGNORE_UNEXPECTED_EOF` 关闭，以便准确区分合法 `close_notify` 与异常截断断开。
28. 作为 HTTPS 兼容方，我希望在对端先发 `close_notify` 时 TLS 1.2 丢弃未加密明文（无法安全回告则异常关闭）而 TLS 1.3 冻结新请求并允许已接纳且序号匹配的响应在 `closeDeadline` 内完成回送，以便各自严格符合 RFC 5246 与 RFC 8446 的关闭语义。
29. 作为安全管理员，我希望服务启动期强制以 `TLS1_2_VERSION` 为最低协议版本、使用目标 Linux 系统默认密码套件、加载证书链与私钥并校验匹配性，任一步失败即终止初始化，以便杜绝弱协议降级与静默错误配置。

### HTTP/1.1 增量解析、报文模型与静态文件

30. 作为 HTTP 开发者，我希望解析器以零拷贝 `std::string_view` 扫描缓冲并物化为完全自持有的 `HttpRequest`，同时对请求体增量消费并将初始预留封顶在 `min(Content-Length, 64 KiB)`，以便支持合法大请求体且安全移动至 **Worker Pool** 而不受慢速大声明放大攻击。
31. 作为 HTTP 开发者，我希望请求与响应共享扁平 ASCII 小写归一化的 `HeaderMap`，提供保序的多值存取及无异常 `[[nodiscard]] bool` 校验写入，并在入站严格校验 `tchar`、禁止冒号前空白与控制字符，以便消除大小写敏感 bug 与 CRLF 响应拆分风险。
32. 作为 HTTP 客户端，我希望框架通过单一映射表完整支持 `GET`、`HEAD`、`POST`、`PUT`、`DELETE`、`OPTIONS`、`PATCH`（未知方法返回 `501`），校验 `HTTP/1.1` 唯一非空 `Host` 并兼容 `HTTP/1.0` 保活语义，以便行为与标准客户端一致。
33. 作为安全工程师，我希望框架完整支持增量 `Transfer-Encoding: chunked` 解码（以 `std::from_chars` 全切片校验并计入 trailer 长度限制后丢弃），并严厉拒绝对 `TE+CL` 共存、多/逗号 `Content-Length`、裸 `\n`、折行头等走私载荷返回 `400` 并关闭连接，以便彻底防御 HTTP Request Smuggling。
34. 作为 API 开发者，我希望解析层保留未解码的 `rawTarget`/`rawPath`/`rawQuery` 并提供独立懒解析的 Query（仅 Query 将 `+` 转空格），以便避免路径参数中的 `+` 被误改写或发生双重解码漏洞。
35. 作为大文件上传客户端，我希望合法的 `Expect: 100-continue`（仅 HTTP/1.1 且单值）在头校验通过后将 `100 Continue` 排入统一 FIFO 发送队列，而在进入 **Drain Window** 后被统一拒绝，以便保证字节序正确且停机期不再放行新请求。
36. 作为 API 开发者，我希望 `HttpResponse` 默认 `HTTP/1.1` 与内置标准状态短语，由框架托管 `Transfer-Encoding` 与 `Connection`（支持业务单向降级关闭）并严格执行 `1xx`/`204`、`304`、`HEAD` 与普通响应的四级 `Content-Length` 规则，且 Keep-Alive 复用采用值语义整对象重置，以便消除非法状态行、长度错位与跨请求脏字段残留。
37. 作为运维人员，我希望启动期自动 fail-fast 校验 `maxRequestLineBytes < maxHeaderBytes` 与 `maxHeaderBytes + tlsRecordHeadroom <= readHighWaterMark <= maxAppInputBytes`，并确保在错误响应将突破 4 MiB 出站硬上限时硬上限优先直接关连接，以便防止跨层阈值倒挂导致的协议死锁或缓冲击穿。
38. 作为静态资源托管使用者，我希望独立 `StaticFileHandler` 挂载在 **Worker Pool** 上、受 `maxStaticFileBytes <= 2 MiB` 与出站空间启动校验保护，并通过单次路径解码与逐段 `openat(O_NOFOLLOW)` + 末段 `O_NONBLOCK` + `fstat(S_ISREG)` 封顶读取提供 `GET`/`HEAD` 服务，以便彻底防止目录穿越、全链路符号链接 TOCTOU 与命名管道 FIFO 阻塞。

### 只读无锁路由树与无异常洋葱中间件

39. 作为后端开发者，我希望路由采用路径优先的 Segment Trie（优先级 `static > :param > *filepath`），在注册期 fail-fast 检出冲突，并通过短深度 DFS 回溯区分已注册方法的终结节点（直接返 `405 + Allow`）与纯中间节点（继续回溯），以便避免贪心匹配导致的误报 `404` 并准确返回 `405`。
40. 作为后端开发者，我希望路由表与全局中间件链在 `Server::start()` 前冻结为不可变只读结构，并在存在 `ExecMode::WorkerPool` 路由但 `workerThreads == 0` 时启动失败 fail-fast，以便实现多线程运行期零锁分发与显式失败保障。
41. 作为后端开发者，我希望路由统一收敛到单一 `Handler` 函数签名并提供 7 个 HTTP 方法便捷注册接口，自动将未显式注册的 `HEAD` 回退到同路径 `GET` 并包含在 `Allow` 中，在路径树前独立处理 `OPTIONS *`，以便获得简洁一致且符合标准的路由 API。
42. 作为后端开发者，我希望路由仅对 `:name` 参数执行单次纯百分号解码（非法 `%XX`/`%00` 留在 **Sub Loop** 走全局链返 `400`），而将 `*filepath` 原样透传给 `StaticFileHandler`，以便保持单一解码归属。
43. 作为中间件开发者，我希望全局洋葱中间件使用栈上不可拷贝的 `Next&` 驱动（零堆分配、单层防重入、写完响应直接返回即短路），且对于 `WorkerPool` 路由由 **Sub Loop** 无锁匹配后将整条洋葱链与处理器一同卸载至工作线程同栈执行，以便彻底消除异常控流与跨线程中间件撕裂。
44. 作为前端集成开发者，我希望内置 `CorsMiddleware` 在 `allowCredentials == true` 时启动期禁止所有维度出现通配符 `*`，运行时动态回显匹配的 `Origin` 并追加 `Vary` 而不覆盖已有值，对满足三要素的 `OPTIONS` 预检精准短路返回 `204` 或 `403`（含大小写不敏感请求头校验），以便严格符合 Fetch CORS 规范。

### 高并发线程安全 Session 与安全 Cookie

45. 作为高并发服务使用者，我希望 `MemorySessionStorage` 采用 64 个缓存行对齐的读写锁分片，通过只插不覆的 `try_emplace` 与精确的增/删/淘汰返回计数配合原子 CAS `activeSessions_` 预占（默认上限 `100,000`），以便在高并发下避免锁争用、伪共享与会话计数漂移。
46. 作为并发 Web 用户，我希望同用户的多个并发请求共享同一 `Session` 实例并在其内部独立 `std::mutex` 下安全读写键值、拒绝向已销毁会话写入，且分片锁与会话锁严格互不嵌套，以便彻底杜绝 Lost Update 与 AB-BA 死锁。
47. 作为安全工程师，我希望登录提权时 `regenerateId()` 按无嵌套单分片锁序创建重置了生命期起点的新 **Session** 并标记旧实例已销毁，且仅在新 ID 预占成功并写入后才淘汰旧 ID，以便防御会话固定攻击同时避免误踢在线用户。
48. 作为运维人员，我希望 **Session** 基于 `steady_clock` 判定空闲超时与绝对 `maxLifetime`（默认 24h），通过 CAS 门控在剩余寿命不足一半（且绝对剩余 `>= 1s`）时滑动续期并同步补发一次 `Set-Cookie`，同时结合读时双校验惰性淘汰与 **Main Loop** 低频限量分片清理，以便在不增加后台清理线程的前提下稳定回收过期内存。
49. 作为安全工程师，我希望会话 ID 使用 OpenSSL 3 `RAND_priv_bytes(32)` 生成并编码为 64 字符小写十六进制（严格校验返回值 `== 1`），`Cookie` 解析器精确匹配且拒收同名重复或非法格式，注销下发与创建一致的安全属性，且 `SameSite=None` 未配 `Secure` 时启动期 fail-fast，以便防范伪造、Cookie 污染与降级泄露。
50. 作为业务开发者，我希望可选的全局 `SessionMiddleware` 仅按合法有效 Cookie 懒加载而不为匿名/无效请求自动创建会话，并在单次请求内由单一 `CookieAction` 收口至多输出一条 `Set-Cookie`，以便让静态资源与压测路径零会话写锁开销。

### 异步日志与运行期可观测性

51. 作为高并发服务运维人员，我希望自研双缓冲 `AsyncLogger` 在待刷队列满时绝不阻塞业务与 I/O 线程，而是立即丢弃并同步维护严格单调的 `totalDroppedLogs_` 与通过 `exchange(0)` 取出的丢弃摘要行，同时完整处理 `EINTR`/短写与不可恢复写盘错误，以便日志突发或磁盘故障不会拖垮主服务。
52. 作为安全与运维人员，我希望异步日志对单条消息执行硬截断、写盘后最多复用 2 块空缓冲、将线程 ID 与秒级时间缓存合并于单一 `thread_local` 结构、清洗 `\r`/`\n` 防日志注入，并作为显式 RAII 对象位于停机最外层等待全部 Loop 与 **Worker Pool** 退出后再刷盘 `join()`，以便兼顾性能、内存封顶、安全与零丢失收尾。
53. 作为性能调优者，我希望将访问日志解耦为可选的 `AccessLogMiddleware` 并在高并发基准压测时支持一键关闭，同时每个 Loop 在固定长度的缓存行对齐 `LoopMetrics` 槽位上以单写者 `relaxed` 模式累加计数（卸载任务结果须回投归属 Loop 登记），以便在 TSan 零竞争的前提下消除高频指标的缓存行争用。
54. 作为监控系统集成方，我希望框架既提供纯值类型的 `Server::metricsSnapshot()` C++ 只读 API，也提供零 JSON 依赖、输出标准 Prometheus 纯文本格式的可选 `MetricsHandler`，以便无缝接入监控与自动化验收断言。

### 工程构建、容器验证、示例服务与真实 Linux 压测

55. 作为 C++ 开发者，我希望框架采用单一核心静态库 `httpserver_core`、扁平 `httpserver` 命名空间、显式源文件列表、私有 Linux/OpenSSL 头隔离、`SYSTEM` 第三方警告隔离、随预设同源码编译的 GoogleTest 以及严格隔离在示例层的 `nlohmann/json`，以便构建清晰可维护且核心零多余依赖。
56. 作为在 macOS 宿主机上开发的工程师，我希望仓库提供基于 Ubuntu 24.04（含 Clang/LLD/LLVM 与备用 GCC 13、离线预缓存 GoogleTest、调试与压测工具）的开发容器包装与 `debug`、`release`、`asan-ubsan`、`tsan` 四套构建预设，以便在本机安全顺滑地完成日常研发与 Sanitizer 验证。
57. 作为质量保障负责人，我希望自动化脚本严格执行三段式 Sanitizer 门禁（`-Werror` 零警告编译、ASan+UBSan+LSan 与 TSan 全量通过、多轮独立进程重复执行并发集成套件并校验水位归零），以便确保“指定的断连、跨线程回投和并发停机场景通过测试，TSan 未报告数据竞争，ASan 未报告内存错误”。
58. 作为框架验证者，我希望单个端到端示例服务覆盖纯内存 `/ping`、`:id` 与 JSON、**Session** 全生命周期与 CORS、挂载于 **Worker Pool** 的静态文件、支持 `sleep`/`cpu` 与协作式取消的慢接口、以及 `/metrics` 6 组端点，并配标准化 CLI 切换开关（含 `--slow-mode`、`--tls-max-version`、`--access-log`、`--version`）与本地自签 SAN 证书生成脚本，以便一处服务验证全框架能力。
59. 作为性能优化工程师，我希望在真实 Linux 裸机上通过只读环境预检脚本核验 `ulimit -n`、TCP 内核参数、`perf_event_paranoid`、OpenSSL 3 及防误测 Sanitizer 二进制，再运行包含 `taskset` 核隔离、6 组核心场景、同 Loop 尾延迟对比、`perf` 火焰图与多轮稳态 RSS 平台期判据的自动化压测并落盘完整命令行与原始结果，以便产出 100% 可复现的量化性能报告。

## Implementation Decisions

### 1. 模块边界、语言标准与依赖策略

- 语言基线锁定 C++17 并禁用编译器私有扩展，导出编译数据库；不使用 C++20 无栈协程与重度模板元编程。
- 采用扁平顶层命名空间 `httpserver`，内部实现细节统一归入 `httpserver::detail`。
- 对外头文件按网络核心、传输层、HTTP 协议、路由、中间件、**Session** 与日志分层组织，镜像维护对应实现；Linux 专属系统调用封装（`EpollPoller`、`SocketOps`）与 OpenSSL 细节私有头严格隐藏在实现内部，不向上层或下游对外头文件泄露，为未来按需增量扩展 macOS 保留干净边界。
- 产出单一核心静态库 `httpserver_core`（附别名 `httpserver::core`），按模块显式列出源文件，禁止通配递归扫描与硬编码系统头文件路径；以 `PRIVATE` 方式链接 OpenSSL 3 与线程库。
- 第三方依赖边界：OpenSSL 3 通过系统包查找且要求版本 `>= 3.0`；GoogleTest 锁定固定版本并始终随当前构建预设从源码编译以自动继承 Sanitizer 插桩（禁用安装目标，开发容器内预缓存源码离线复用，无缓存时回退在线拉取）；`nlohmann/json` 严格隔离在示例目标中，核心库零依赖；所有第三方头文件统一按 `SYSTEM` 引入以隔离警告。

### 2. 主从 Reactor 架构、连接身份与生命周期（ADR-0001）

- 底层直接实现纯 Linux `EpollPoller`（`epoll_create1(EPOLL_CLOEXEC)`、增删改查与等待），固定采用默认水平触发（LT），不启用 ET 与 `EPOLLONESHOT`；`SocketOps` 封装非阻塞监听、`accept4(..., SOCK_NONBLOCK | SOCK_CLOEXEC)` 以及统一附带 `MSG_NOSIGNAL` 的 `send`/`sendmsg`。
- **Main Loop** 专职接入新连接，使用线程独占的非原子轮询下标与单调递增、永不复用的 64 位 **ConnId** 计数器（低位区间保留给监听描述符、唤醒描述符与信号自管道等控制描述符哨兵 ID）。
- 支持 `ioThreads == 0` 退化为单 Loop 同时承担接入与连接 I/O；跨线程在途未接管描述符由 RAII `UniqueFd` 独占持有并同步维护全局原子 `activeConnections_`。
- 彻底摒弃 `Channel*` 裸指针、`tie()` 锚定与整批延迟释放队列。`epoll_event.data.u64`、定时器条目与跨线程回投任务一律仅携带 **ConnId**；`std::shared_ptr<Connection>` 严格仅存在于归属 Loop 的连接表与当前回调栈帧中。
- 关闭严格按四步同步执行：从连接表移除 **ConnId** 使 ID 失效 → 删除定时项 → `EPOLL_CTL_DEL(nullptr)` → 关闭描述符。严格区分对端半关闭（`EPOLLRDHUP` 或 `recv() == 0` 时读尽残留并摘除 `EPOLLIN`/`EPOLLRDHUP`，允许已收齐请求发完响应）与致命错误（`EPOLLERR`、`SO_ERROR != 0`、致命读写错或无可读残留 `EPOLLHUP`，直接销毁）。
- 跨线程唤醒采用互斥队列 + `eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)`，去掉易产生丢失唤醒的原子去重标记：生产者锁内入队解锁后写 `uint64_t{1}`（`EINTR` 重试、饱和 `EAGAIN` 安全忽略）；消费端唤醒后**先**读取 8 字节清零计数器，**再**加锁 `swap` 取走任务并于锁外执行；停机时先停止全部投递者，再注销关闭 `eventfd`。
- 启动期调用 `getrlimit(RLIMIT_NOFILE)` 校验 `maxConnections <= rlim_cur - reservedFds`（超限 fail-fast）。运行期每轮 `accept` 预算按尝试次数统计（默认 `64`），单连接每轮读/写预算各 `64 KiB`；放弃 `idle-fd` 技巧，遇 `EMFILE`/`ENFILE` 时临时摘除监听描述符 `EPOLLIN` 并挂短退避定时器（默认 `50ms`）后恢复。

### 3. 单容器定时器与多维超时归并

- 每个 Loop 维护单一 `std::multimap<Deadline, ConnId>` 纯用户态定时器，基于 `steady_clock`（`CLOCK_MONOTONIC`）驱动；向 `epoll_wait` 传递正余量毫秒**向上取整**超时 `(remaining_ns + 999'999) / 1'000'000`，每轮 I/O 及 `EINTR` 后按绝对截止时间重检。首版不使用 `timerfd` 与时间轮。
- 每条 **Connection** 独立跟踪多维截止时间，归并取最早 `minDeadline` 并持有单一活跃迭代器以 O(log N) 刷新：
  - `handshakeTimeout`（默认 `10s`）、`headerTimeout`（默认 `10s`）、`bodyTimeout`（默认 `30s`）、`idleTimeout`（默认 `60s`）、`shutdownTimeout`（默认 `5s`）；
  - `writeStallTimeout`（默认 `15s`）：覆盖握手、读触发控制消息、业务响应与 `close_notify` 等全部出站来源，在待发总量从 `0` 变为 `> 0` 且直写 Fast Path 后仍 `> 0` 时立即启动，**仅当**底层 socket `send()` 实际写出 `> 0` 字节时滑动重置，归零时清除；
  - `workerTimeout`（默认 `30s`，支持 `0` 关闭）：端到端期限，自 `TrySubmit` 成功起算至归属 Loop 接受结果（覆盖排队 + 执行 + 回投待消费），`now >= deadline` 时超时优先，仅处置连接与响应侧（不强杀线程，运行中任务继续占配额）。
- 源站本地过载或卸载超时按 RFC 9110 §15.6 返回 `503 Service Unavailable`，内部故障返回 `500`，不使用代理语义的 `504`。

### 4. 混合 I/O 执行、Worker Pool 卸载与三阶段优雅停机（ADR-0002）

- 默认轻量 Handler 在归属 **Sub Loop** 同步执行；耗时路由在注册期显式标记 `ExecMode::WorkerPool`，使用明确结构的 `WorkerTask` 与 `WorkerResult` 通过 `std::move` 移交请求/响应所有权，避免重度类型擦除。
- 全局 **Offload Quota**（`maxOutstandingTasks`）同时覆盖排队任务 + 运行中任务 + 待消费结果；提交成功即扣占名额，仅当任务在启动前被丢弃或结果被归属 Loop 接收/丢弃后才归还；连接提前断开或 `workerTimeout` 触发绝不提前释放仍在执行任务的名额。
- 单飞卸载期间必须暂停 HTTP 请求解析与派发；是否暂停底层 socket 读事件由明文/TLS 推进需求与缓冲上限共同决定。请求 A 响应按序登记解除单飞后，只要状态与背压允许，立即主动安排一次有预算的用户态接收缓冲与 TLS/BIO 本地推进。
- `503` 与超时响应进入同一有序发送队列并受 `4 MiB` 硬上限约束；明文尾响应发完后先执行 `shutdown(SHUT_WR)` 并在受 `drainDeadline` 封顶的 `shutdownTimeout` 内读弃至对端 EOF 再关 socket，防未读流水线数据触发 RST。
- 提供线程安全、幂等、异步的 `Server::stop()`（可选 `pipe2(O_NONBLOCK | O_CLOEXEC)` 信号桥接由应用层管理生命周期）。停准入以 **Main Loop** 首次发布共享停机状态与唯一绝对 `drainDeadline`（默认 `+5s`，重复 `stop()` 不延长，单连接关闭期限不晚于 `drainDeadline`）为界；随后关闭监听描述符、取消退避定时器并广播通知。**Sub Loop** 每次接管 fd、开始解析下一请求或派发前检查共享状态，后至交接只回收 `UniqueFd` 与配额；**Worker Pool** 在队列互斥锁内关闭新提交并按 `drainDeadline` 停止领取新任务、丢弃未开始任务并归还配额。
- 严格分离 **Drain Window** 与线程回收阶段：**Drain Window** 到期后各 Loop 按四步关闭残留连接但保留 `EventLoop` 与 `eventfd` 以接收并丢弃迟到结果；绝不在任何活跃 `EventLoop` 上调用 `WorkerPool::join()`，亦绝不 `detach()`。由外部生命周期线程在 Loop 仍存活期间 `join()` **Worker Pool**（借 C++17 线程回收同步语义覆盖最后一次入队与 `eventfd` 唤醒），随后投递最终控制命令驱动各 Loop 消费/丢弃剩余结果并归还全部配额，再由归属线程注销关闭 `eventfd` 并退出，最后由外部线程 `join()` 全部 **Sub Loop** 与 **Main Loop**。

### 5. 用户态 Buffer 与统一 Transport / OpenSSL 3 Memory BIO TLS（ADR-0003）

- `Buffer` 采用单段连续 `std::vector<char>` 与 `readerIndex`/`writerIndex` 游标（初始容量 `4 KiB`，无固定 prepend 预留），严格区分 `size()` 与 `capacity()` 绝不越过 `size()` 写入；空间不足优先前移压缩再 `resize()`；当空载且 `capacity() > 64 KiB` 时通过 `swap` 强制归还堆容量。`readv()` 栈上 `64 KiB` `extrabuf` 聚散读须遵守零预算守卫（剩余读预算为 `0` 时直接返回不误判 EOF），单步预算封顶 `min(remainingReadBudget, 64 KiB)` 且当首段可写长度为 `0` 时仅使用单 `iovec`。`readableView()` 返回严格临时借用 `std::string_view`，任何写/移/缩操作立即使其失效。
- **Connection** 独占 `UniqueFd`、线缆发送缓冲、应用接收缓冲、收发预算、定时器与 `epoll` 事件维护，对外仅暴露统一发送与优雅关闭接口；内部组合无 socket 依赖的 **Transport** 策略（`PlainTransport` 直通零 `SSL*` 体积；`TlsTransport` 独占 `SSL*`、`rbio`/`wbio` 与固定在途块缓冲）。
- 入站可观测水位：明文为应用缓冲可读量，TLS 为应用缓冲可读量 + `BIO_ctrl_pending(rbio)` + `SSL_pending(ssl)`。默认软水位 `readHighWaterMark = 256 KiB`、`readLowWaterMark = 128 KiB`，但绝不无条件在触达高水位时摘除 `EPOLLIN`——当前合法请求或 TLS 协议操作仍需输入推进时，必须在预算与硬上限内继续读；仅当单飞暂停解析且无待推进 TLS 读需求时才暂停，回落后恢复并主动推进已有缓冲。配套独立硬上限 `maxAppInputBytes = 1 MiB` 与 `maxTlsInputBytes = 256 KiB`，触限即走异常关闭（禁调 `SSL_shutdown()`）。
- 出站总量统计：明文为线缆发送缓冲可读量，TLS 为 `pendingPlaintext + inflightLen + BIO_ctrl_pending(wbio) + wireOutputBuffer`。应用层 `maxWriteBufferBytes = 4 MiB` 准入与内部预留 `tlsWriteHeadroom = 64 KiB` 均采用防整数溢出算术。`TlsTransport` 采用 `BIO_s_mem`（`SSL_set0_rbio`/`SSL_set0_wbio`），保留 OpenSSL 默认写模式（不开启部分写或移动缓冲标志），首次需要写入时懒分配一次固定地址 `16 KiB` `inflightChunk_`；握手完成前禁调应用发送；遇 `WANT_READ`/`WANT_WRITE` 锁定原地址、内容与长度优先重试。
- 每次 SSL 调用前 `ERR_clear_error()`，失败时先同线程调用 `SSL_get_error()`，再先校验 `wbio` 待搬运字节是否超内部阈值、通过后搬运至线缆发送队列（超限即异常关闭）。密文积压达 `64 KiB` 节拍水位时优先发密文；明文与 TLS 均保留受预算约束的队空直写 Fast Path；若因预算用尽停止且线缆队列恰好清空（摘除 `EPOLLOUT`）但仍有可加密明文，必须主动向归属 Loop 安排下一轮推进。
- 关闭期限 `closeDeadline = min(closeStartedAt + shutdownTimeout, drainDeadline)` 从首次决定关闭起算，统一约束整个关闭流程。显式区分 `DrainingOutput` 与 `Closing`：仅当确认所有已准入明文与在途分块加密完成、本端 `close_notify` 已生成并排入队列、且整条队列已彻底交给内核（总量归零）时，才执行 `shutdown(SHUT_WR)`、清空废弃接收缓冲并迁入 `Closing`。`SSL_shutdown() == 0` 为正常中间态禁调 `SSL_get_error()`，仅 `< 0` 调用；致命错误严禁调用 `SSL_shutdown()`。
- 收到 `recv() == 0` 必须按三步处理：先喂完遗留密文 → 调用 `BIO_set_mem_eof_return(rbio, 0)` 切换真 EOF → 继续推进 TLS 状态机；保持 `SSL_OP_IGNORE_UNEXPECTED_EOF` 默认关闭以区分合法 `close_notify` 与异常 EOF。主动 `Closing` 下明文绕过协议层在剩余 `closeDeadline` 内有界读弃至真实 TCP EOF，TLS 循环 `SSL_read_ex()` 读弃并在收到对端 `close_notify` 后继续有界读至真实 TCP EOF。对端先发 `close_notify`（被动关闭）时，TLS 1.2 丢弃未加密明文尽快回告（若存在未完密文或写重试则直接异常关闭），TLS 1.3 冻结新请求并允许已接纳且序号匹配的响应在 `closeDeadline` 内完成登记后再回复 `close_notify`；两者均拒绝新不完整请求并在结果不可投递时丢弃并归还 **Offload Quota**。
- `TlsContext` 启动期校验并设置 `TLS1_2_VERSION` 为最低版本（并支持配置可选最高协议版本用于 TLS 1.2/1.3 基准隔离）、采用目标 Linux 系统默认密码套件、依次加载证书链与私钥并校验 `SSL_CTX_check_private_key()`（失败 fail-fast）、开启 `SSL_OP_NO_COMPRESSION` 与 `SSL_OP_NO_RENEGOTIATION`，配置完成后冻结为多线程只读共享。单 `Server` 实例监听单端点并持有可选 TLS 配置。

### 6. HTTP/1.1 增量解析、报文模型与静态文件

- 解析期通过 `Buffer::readableView()` 做零拷贝扫描与语法校验，解析完成后物化为完全自持有的 `HttpRequest`（强类型方法/版本枚举、`std::string` 字段、`HeaderMap`）。`Content-Length` 与 `chunked` 请求体均随字节到达增量搬运进请求体并即时消费缓冲，初始预留封顶为 `min(cl, 64 KiB)`；卸载至 **Worker Pool** 时归属 Loop 独立保留序列化上下文（方法、版本、关闭判定）。
- 请求与响应共享扁平 `std::vector<std::pair<std::string, std::string>>` 存储的 ASCII 小写归一化 `HeaderMap`，提供 `get`/`getAll`/`set`/`add`/`remove`/`has`；对外 `set`/`add` 返回 `[[nodiscard]] bool` 校验 `name` 非空且全为 RFC 9110 `tchar`、`value` 无 `\r`/`\n`/`\0` 及除 HTAB 外控制字符；入站严格校验 `tchar`、禁止冒号前空白与非法控制字符。
- 单一映射表覆盖 `GET`、`HEAD`、`POST`、`PUT`、`DELETE`、`OPTIONS`、`PATCH`（未知方法返 `501`）；支持 `HTTP/1.1`（默认保活，强制恰好 1 个非空 `Host`）与 `HTTP/1.0`（默认关闭，支持 `Connection: keep-alive`），其余 `HTTP/x.y` 返 `505`、非法格式返 `400`。拒绝请求行前导空行；首版支持 `origin-form` 与仅限 `OPTIONS` 的 `asterisk-form`（`OPTIONS *`），代理形态一律返 `400`。保留未解码的 `rawTarget`/`rawPath`/`rawQuery`，Query 按需懒解析且与路径纯百分号解码完全分离（路径保留 `+`）。
- 完整支持增量 `Transfer-Encoding: chunked` 解码，数值解析使用 `std::from_chars` 并同时校验非空切片上的无错与全消费（chunk-size 解析前先按 `;` 剥离 chunk-ext）；trailer 严检 CRLF 并计入头上限与 `bodyTimeout` 后丢弃不合并进请求头。多行逗号合并解析 `Transfer-Encoding`（仅允许总计恰好单个 `chunked`，否则 `501 + close`）与 `Connection`（含冲突 token 保守按 `close`）。以下走私载荷一律 `400 + close`：`TE` 与 `CL` 共存、多个或逗号 `CL`、冒号前空白、裸 `\n`、`obs-fold`。
- 串行单飞 Pipelining 精确消费当前请求字节，其余留在接收缓冲。`Expect: 100-continue` 按单值大小写不敏感匹配（多值或未知返 `417 + close`），HTTP/1.0 忽略，无体或体已在缓冲时省略，需要时须头校验通过后将 `100 Continue` 排入统一 FIFO 发送队列再启动 `bodyTimeout`。进入 **Drain Window** 后一律不再解析/派发新请求且绝不发 `100 Continue`：未开始解析的缓冲流水线请求等待已准入响应排空后关闭，已开始解析未派发的半截请求返 `503`（受 `4 MiB` 与 `drainDeadline` 约束）。
- `idleTimeout` 仅在出站待发总量归零且无残留入站请求字节时启用；收到新请求首字节切入 `headerTimeout`；头校验通过需收体时切入 `bodyTimeout`；`headerTimeout`/`bodyTimeout` 到期复用 `sendErrorAndClose(408)`。默认限制：`maxRequestLineBytes = 8 KiB`（URI 过长 `414`、余者 `400`）、`maxHeaderCount = 100`、`maxHeaderBytes = 64 KiB`（含请求行、头与 trailer，超限 `431`）、`maxBodyBytes = 10 MiB`（超限 `413`）。启动期 fail-fast 校验 `maxRequestLineBytes < maxHeaderBytes` 与 `maxHeaderBytes + tlsRecordHeadroom <= readHighWaterMark <= maxAppInputBytes`（明文下预留为 `0`）；错误响应若撞 `4 MiB` 出站硬上限则硬上限优先直接四步关闭。
- `HttpResponse` 构造默认 `HTTP/1.1` 与强类型 `HttpStatus` + 内置标准短语查表。非流式首版序列化期剥离误设的 `Transfer-Encoding`；`Connection` 由连接层托管并提供 `setCloseConnection(bool)` 单向降级关闭。四级 `Content-Length` 与 body 优先级：`1xx`/`204` 禁体且剥离 `Content-Length` → `304` 禁体、保留显式长度且绝不补 `0` → `HEAD` 抑体、保留显式或按 body 长度补齐 → 其余一律以 body 长度覆写唯一 `Content-Length`。Keep-Alive 复用采用值语义整对象赋值重置请求对象与解析状态聚合体。
- 独立 `StaticFileHandler` 保持 `HttpResponse` 纯内存（不使用 `sendfile()`），支持 `GET`/`HEAD` 与内置轻量 MIME 映射（默认回退 `application/octet-stream`），挂载为 `ExecMode::WorkerPool`，默认 `maxStaticFileBytes <= 2 MiB` 且启动期校验 `maxStaticFileBytes + headerHeadroom <= maxWriteBufferBytes`。路径执行单次纯百分号解码（保留 `+`，拒非法 `%XX`/`%00`/`\`/`%2f`/`%5c`/空段/`.`/`..`），从持有的根目录描述符出发中间目录逐段 `openat(..., O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)`、末段 `openat(..., O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)`，再经 `fstat()` 校验 `S_ISREG` 与大小上限并按同描述符封顶读取；非法编码/越界返 `400`，缺失/`ELOOP`/非常规文件统一返 `404`，超限返 `500` 并记告警。

### 7. 只读无锁路由树与无异常洋葱中间件

- 采用路径优先的 Segment Trie，同层优先级固定为静态段 > `:param` > 末段 `*filepath`；终结节点持有固定长度按方法索引的端点数组，单次查找同时完成路由分发、参数提取与 `404`/`405`（附精确 `Allow` 头）判定。注册期 fail-fast 检查重复 `(Method, Pattern)`、同层异名参数与非末段通配符。
- 查找按优先级执行短深度 DFS 回溯：仅当高优先级分支命中完整路径且该节点注册过任意方法（`hasAnyMethod() == true`）时停止回溯（方法不匹配直接返 `405 + Allow`）；纯中间节点必须继续回溯至低优先级分支。采用精确尾斜杠匹配，`*filepath` 强制捕获非空（长度 `>= 1`）。
- 路由与中间件仅允许在 `Server::start()` 前注册，启动线程前调用 `freeze()` 冻结为运行期只读，借助线程启动 happens-before 实现多线程零锁零原子分发；若 `workerThreads == 0` 且存在任何 `ExecMode::WorkerPool` 路由则启动期 fail-fast。
- 内部统一收敛至单一 `Handler = std::function<void(RequestContext&)>`（附 `ExecMode`，默认 `ExecMode::IoLoop`），对外提供通用注册与 7 个 HTTP 方法便捷接口。`RequestContext` 聚合 `HttpRequest`、`HttpResponse`、自持有 `RouteParams`、轻量字符串键值对 `attributes`、**Session** 访问器与 `isCancelled()` 探针（卸载时重绑定至任务独立 `std::atomic<bool>`，绝不携带 **Connection** 指针）。
- 路由消费未解码 `rawPath()`，仅对 `:name` 参数执行单次纯百分号解码（非法编码绝不卸载，直接留在 **Sub Loop** 走全局链返 `400`），`*filepath` 原样透传给 `StaticFileHandler`。未显式注册 `HEAD` 时自动回退到同路径 `GET` 并列入 `405` `Allow` 头；`OPTIONS *` 在进入路径树前单独返回 `204` + 支持方法 `Allow` 头。
- 首版采用单一全局洋葱中间件链，以栈上不可拷贝结构体 `Next&` 驱动（热路径零堆分配，单层误二次调用在 Debug 断言、Release 静默 no-op），写完响应不调用 `next()` 即实现无异常短路；中间件实例必须无状态或内部线程安全。**Sub Loop** 先无锁匹配路由判定 `ExecMode`：`IoLoop` 在本 Loop 同步执行整链，`WorkerPool` 申请 **Offload Quota** 后将整条全局洋葱链与匹配处理器同栈卸载至工作线程执行再回投结果。
- 内置 Fetch 合规 `CorsMiddleware`：启动期 fail-fast 校验 `allowCredentials == true` 时所有允许/暴露列表均严禁包含 `"*"`；含 `Origin` 请求命中白名单时动态回显精确 `Origin`（仅非凭据通配输出 `*`）并向 `Vary` 追加 `Origin` 而不覆盖已有值；仅对同时含 `OPTIONS`、`Origin` 与 `Access-Control-Request-Method` 的预检请求短路，校验 `Origin`、方法及大小写不敏感请求头后返 `204` 或 `403`（不附允许头）。

### 8. 高并发线程安全 Session 管理与安全 Cookie

- `MemorySessionStorage` 固定 `64` 个 `alignas(64)` 缓存行对齐分片，每分片持有独立 `std::shared_mutex` 与哈希表；对外抽象 `SessionStorage` 仅暴露 `get`/`put`/`erase`/`sweepShard` 等纯行为方法，不泄露锁与分片细节。
- 默认 `maxSessions = 100,000`，以原子 `activeSessions_` 与严格 1-to-1 返回契约协同：`put()` 在分片写锁内用 `try_emplace` 仅插不覆并返回 `inserted`，`erase()` 返回 `erased`，`sweepShard()` 返回精确 `evicted`；创建新会话前经原子 CAS 预占名额（触顶先清扫目标分片再重试一次，仍满拒建），插入失败则立即回滚预占。
- 读命中在分片读锁下拷贝 `std::shared_ptr<Session>` 后立即释放分片锁；**严禁**持有分片锁时获取 **Session** 锁或反向 nested 锁序。每个 **Session** 内部以独立 `std::mutex` 保护 `string -> string` 键值表，全部写操作在锁内检查 `destroyed_` 防复活。`regenerateId()` 先生成新 ID 并预占名额，再仅锁旧会话核验未销毁、拷贝键值至以当前时刻重置 `createdAt`/`expiresAt` 的新会话并置旧 `destroyed_ = true`，释放旧锁后写入新 ID 再删除旧 ID（写入失败回滚预占）。
- 过期判定全用 `steady_clock`，原子毫秒时间戳 `expiresAtMs_` 叠加绝对上限 `maxLifetime`（默认 `24h`）。命中且剩余寿命 `< ttl / 2` 时计算 `newExpiry = min(now + ttl, createdAt + maxLifetime)`，仅当推进成功且剩余绝对寿命 `>= 1s` 时 via 原子 CAS 更新并在当次请求补发同步 `Set-Cookie`（`Max-Age = min(ttl, remainingMaxLifetime)`），防整数秒截断误发 `Max-Age=0` 及并发重复发头。读到过期会话时释放读锁、重取写锁并二次核验指针同一性与过期态（防 ABA）后淘汰扣减；复用 **Main Loop** 定时器低频增量轮询清理（默认每秒 `4` 分片，单分片严守 `maxEvict` 上限），不新增清理线程。
- 会话 ID 调用 OpenSSL 3 `RAND_priv_bytes(32)`（严格校验返回值 `== 1`）并编码为 `64` 字符小写十六进制。`Cookie` 解析器遵循 RFC 6265 遍历多行 `cookie` 头按 `;` 与首个 `=` 切分并修剪 OWS，精确匹配键名、拒收同名重复 Cookie，并先校验 64 字符十六进制格式再查表。`Set-Cookie` 支持 `HttpOnly`（默认 `true`）、`Path`（默认 `"/"`）、`SameSite`（默认 `Lax`，`None` 强制配 `Secure == true` 启动期 fail-fast）、`Secure`（TLS 默认 `true`）与 `Max-Age`，注销时复用完全一致属性，一律通过 `HeaderMap::add` 追加。
- 可选全局 `SessionMiddleware` 仅按合法有效 Cookie 懒加载，绝不为匿名/无效请求自动创建会话；`RequestContext` 以单一 `CookieAction` 枚举（`Unchanged`/`EmitCookie`/`ClearCookie`）收口单次请求最多输出一条 `Set-Cookie`。停机时先取消 **Main Loop** 清理定时器，待所有 Loop 与 **Worker Pool** 全部 `join()` 后再销毁 `SessionManager` 与存储。

### 9. 高并发异步日志与运行期可观测性

- 自研双缓冲 `AsyncLogger`：前端共享互斥锁与 `1 MiB` 双缓冲及待刷队列（默认 `maxPendingBuffers = 16`），后台单刷盘线程按 `flushInterval = 1s` 或写满唤醒，锁内仅交换指针、锁外批量写盘；另提供同步直写 `stderr` 模式供单测断言。
- 单条日志硬截断上限（`4 KiB`–`8 KiB`）并补尾标识；后台写盘后最多保留 `2` 块空缓冲复用，其余归还堆。队列满时零阻塞丢弃新日志，同时递增单调原子 `totalDroppedLogs_` 与区间原子 `pendingDropped_`；恢复写盘时通过 `pendingDropped_.exchange(0, acq_rel)` 一次性取出补写丢弃摘要。写盘完整循环处理 `EINTR` 与部分写；遇 `ENOSPC`/`EIO` 等不可恢复错误计入丢弃并节流向 `stderr` 告警。
- 以原子 `LogLevel`（`relaxed` 读）在格式化前快路径过滤；采用显式 RAII 生命周期（禁止全局静态单例）并置于停机最外层——待 **Worker Pool**、全部 **Sub Loop** 与 **Main Loop** 全部 `join()` 后停止接收、刷完全部残留并 `join()` 刷盘线程。合并 `thread_local` 缓存 `SYS_gettid` 与 POSIX `gmtime_r`/`localtime_r` 秒级时间字符串；对外部可控日志字段清洗 `\r`/`\n` 防日志注入；首版仅输出至 `stderr` 或单个追加写文件。访问日志解耦为可选 `AccessLogMiddleware`。
- `Server::start()` 前按 `ioThreads + 1` 一次性定长分配 `alignas(64) LoopMetrics` 数组（运行期绝不 `resize`），存放高频单调计数（请求数、收发字节、状态码分桶、各维度超时、`503` 拒载、`EMFILE` 退避），严守归属 Loop 单写者执行 `store(load(relaxed) + 1, relaxed)`（卸载任务结果必须回投归属 Loop 登记）；全局实时水位（`activeConnections`、`outstandingWorkerTasks`、`activeSessions`、`totalDroppedLogs`）各自独立 `alignas(64)` 对齐隔离伪共享。
- 提供纯值类型 `Server::metricsSnapshot() const` 及可选、零 JSON 依赖、固定 Prometheus 纯文本格式（`text/plain; version=0.0.4; charset=utf-8`）的 `MetricsHandler`。

### 10. 构建预设、容器工作流、示例服务与真实 Linux 压测

- 构建矩阵基于 Ninja 与 Clang 管理四套预设（另预留 GCC 备用 Release 预设）：`debug`（`-O0 -g3`，关 `-Werror`）、`release`（`-O3 -DNDEBUG -g` 留符号供 `perf`，不默认 `-march=native`）、`asan-ubsan` 与 `tsan`（`-O1 -g -fno-omit-frame-pointer`，开 `-Werror`）；仅对自有目标启用 `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wnon-virtual-dtor`。
- Linux 开发容器基于 Ubuntu 24.04（原生适配 ARM64 与主流云服务器），预装 Clang/LLD/LLVM（构建期验证无后缀 `clang++` 与 `llvm-symbolizer` 可用）、备用 GCC 13、CMake、Ninja、OpenSSL 3 开发包、预缓存 GoogleTest 源码、示例用 JSON 库、`gdb`、`curl` 与 `wrk`；启动包装器统一附带 `SYS_PTRACE`、`seccomp=unconfined` 与 `nofile=65536`。容器仅用于日常研发与 Sanitizer 验证，不作为正式压测基线。
- 服务端通过编译期注入元信息，在启动日志与 `--version` 中自证构建模式、编译器与 Sanitizer 状态。只读裸机预检工具核查内核/CPU/内存、`ulimit -n >= 65536`、`file-max`、TCP 参数（`somaxconn >= 4096`、`tcp_max_syn_backlog`、`ip_local_port_range`、`tcp_tw_reuse`）、`perf_event_paranoid`、OpenSSL `>= 3.0` 与工具链，并结合 `--version` 与符号检查防呆误测 Sanitizer 二进制，绝不静默修改宿主机参数。
- 单示例服务二进制覆盖 6 组端点：纯内存 `GET /ping`、`GET /api/items/:id` + `POST /api/echo`（JSON 与 Query）、**Session** 登录/查询/轮换/注销 + CORS、挂载于 **Worker Pool** 的 `/`（映射 `/index.html`）与 `/static/*filepath`、`GET /api/slow?ms=N&kind=sleep|cpu`（带上限与 `isCancelled()`）、`GET /metrics`。支持标准化参数切换监听地址/端口、I/O 与工作线程数、`--slow-mode=io|worker`、TLS 证书/私钥与 `--tls-max-version=1.2|1.3`、静态根目录、`--access-log=on|off`、日志级别及 `--version`；启用 TLS 时 Cookie `Secure` 默认自动设为 `true`。配套本地自签 SAN 证书生成工具（私钥不入库）。
- 真实 Linux 裸机 6 场景压测矩阵（预热 5–10s 后采样 30s，支持 `taskset` 核隔离与双机目标 URL 参数化）：明文 HTTP/1.1 Keep-Alive 多线程扩展、HTTPS Keep-Alive TLS 1.2 vs TLS 1.3 对比、短连接高并发、`IoLoop` vs `WorkerPool` 混合卸载对比（区分 `sleep`/`cpu` 并同步记录同 Loop `GET /ping` P99 尾延迟）、高并发 **Session** 读写混合、慢客户端背压与在线 `SIGTERM` 优雅停机。采集 QPS、P50/P90/P99/P999 延迟、非 2xx 错误率、CPU 利用率、`/metrics` 前后增量与核心热路径 `perf` CPU 火焰图；所有场景实际执行的完整命令行与原始输出落盘归档（忽略入库）并沉淀正式报告。

## Testing Decisions

### 测试原则

- 仅断言外部可观测行为（线缆字节、HTTP 状态码/响应头/正文、指标快照、连接与配额归零不变量、Sanitizer 零报错），不耦合私有实现字段。
- 所有并发竞态窗口一律由显式同步原语（如 `std::promise`/`std::future`）驱动，严禁依赖脆弱短 `sleep` 猜测时序；仅对必须等待真实时钟的超时用例在 Sanitizer 构建下应用宽松倍率（如 3x）。

### 已确认的四层测试 Seam

1. **最高层主 Seam：真实 `Server` + Linux Loopback TCP/TLS（`integration` 套件）**
   - 直接通过公开 `Server` 接口在真实 Linux loopback 临时端口 `0`（由 `getsockname()` 读取实际端口，防 `EADDRINUSE`）上测试，覆盖单 Loop（`ioThreads == 0`）与多 **Sub Loop** + **Worker Pool** 拓扑。
   - **不引入 Mock `EpollPoller` 或 Fake Socket**；通过可配置短超时（如 `drain = 300ms`）与 Handler 内 `promise`/`future` 同步点替代硬等 `5s + 7s`。
   - 极端内核错误路径亦直连真实 Linux 边界（例如写入 `/dev/full` 触发真实 `ENOSPC` 验证日志不可恢复错误处理；测试内临时压低/占满 fd 触发真实 `accept4` `EMFILE` 50ms 退避）。
   - 重点覆盖：单飞 Pipelining（明文 & TLS 依序收齐 A/B）、三阶段优雅停机与晚回投丢弃、真实 Linux TLS 1.2 & TLS 1.3 握手/分块/关闭、各维度超时与 `4 MiB` 背压/`503` 拒载、同用户高并发 **Session** 混合操作 + `sweepShard` + `maxSessions` 触顶 + 停机屏障、`AsyncLogger` 满队零阻塞丢弃与最外层刷盘 `join()`、`LoopMetrics` 并发更新与 `metricsSnapshot()` TSan 零竞争。

2. **既有架构内建 Seam：无 socket 的 `Transport` 边界（`unit` 套件，ADR-0003）**
   - 复用无 socket 依赖的 `PlainTransport` 与 `TlsTransport` 接口，在进程内以双 `SSL` 对象对喂 Memory BIO 做零 socket 确定性压力测试。
   - 重点覆盖：TLS 1.2/1.3 任意 1 字节分片握手、默认写模式固定 `16 KiB` 块重试（`WANT_READ`/`WANT_WRITE`）、`tlsWriteHeadroom` 防溢出校验、发送预算耗尽但仍有明文时的续推信号、`recv() == 0` 三步法区分合法 `close_notify` 与 `UNEXPECTED_EOF`，以及 TLS 1.2 与 TLS 1.3 被动关闭写约束差异。

3. **无额外 Seam 的公开 API 边界（`unit` 套件）**
   - 直接面向公开接口执行纯内存或真实临时文件系统测试：`Buffer`（`size`/`capacity`、强制缩容、零预算 `readv` 守卫）、`HttpParser`/`HttpResponse`/`HeaderMap`（7 方法、走私红线、`chunked` + trailer、大请求体增量消费、四级 `Content-Length`、值语义重置）、`Router`/`MiddlewareChain`/`CorsMiddleware`（Segment Trie DFS 回溯与 `405`、尾斜杠与 `*filepath` 非空、`:param` 单次解码、`HEAD` 回退、`OPTIONS *`、不可拷贝 `Next&`、CORS 校验）、`StaticFileHandler`（真实临时目录 + 符号链接 + `mkfifo` 验证 `openat(O_NOFOLLOW | O_NONBLOCK)`）、`AsyncLogger`（同步 `stderr` 模式验证格式与 `\r`/`\n` 防注入清洗）。

4. **唯一新增轻量 Seam：`SessionManager` 可选时钟注入（`unit` 套件）**
   - 除 `MemorySessionStorage::sweepShard(shardIdx, now, maxEvict)` 本身接收 `now` 外，允许向 `SessionManager` 注入可选时钟可调用对象（默认 `steady_clock::now`），以在单元测试中毫秒级确定性验证 `< ttl/2` CAS 滑动续期、绝对剩余 `< 1s` 防误发 `Max-Age=0` 与 `maxLifetime` 绝对过期。`EventLoop` 与 `Server` 侧继续使用真实 `steady_clock` + 可配置短超时，不注入假时钟。

### 三段式 Sanitizer 自动化验收门禁

1. **零警告编译**：`asan-ubsan` 与 `tsan` 预设在 `-Werror` 下干净构建通过。
2. **双 Sanitizer 全量绿灯**：两套构建分别运行全部 `unit` 与 `integration` 用例：
   - `ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1:detect_stack_use_after_return=1:halt_on_error=1`（严禁加 `abort_on_error=1`，防止 `SIGABRT` 跳过退出期 LSan 泄漏报告）；
   - `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`；
   - `TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1`，执行前探测 `setarch "$(uname -m)" -R` 可用时包裹执行以避开高 ASLR 冲突，受限时提示并回退直跑；
   - 严禁对框架自有代码添加任何 Sanitizer suppression。
3. **独立进程并发复跑门禁**：通过 `ctest -L integration --repeat until-fail:5`（日常快速自检可降至 `1`）以独立进程隔离复跑并发集成套件，且关键并发与停机用例退出前断言 `activeConnections == 0`、`outstandingWorkerTasks == 0`。

### 既有测试参考

- 本工作区自研代码为绿地项目，尚无既有自研测试集；只读参考仓库仅包含一份手动 HTTPS 客户端测试示例，缺乏自动化单元、并发与 Sanitizer 测试。

## Out of Scope

- MySQL 数据库连接池与关系型持久层（如参考项目中的数据库工具模块）。
- 五子棋业务应用与前端页面。
- C++20 无栈协程（`co_await`）及重度模板元编程。
- HTTP/2、HTTP/3 (QUIC)、WebSocket、流式/chunked 响应输出、`sendfile()` 零拷贝发送、`Range` 断点续传、`ETag`/`If-None-Match` 协商缓存与目录自动 `index.html` 映射。
- 原生 macOS 事件循环适配（`kqueue`、`EVFILT_USER`、`SO_NOSIGPIPE` 及 `#ifdef` 平台分支）——本期通过 Linux 系统调用封装隔离留待后期增量扩展。
- SNI、TLS 证书热重载、ALPN 协商、kTLS、`BIO_s_bio` pair 以及手写自定义密码套件列表。
- 路由组、路由级局部中间件链、隐式尾斜杠重定向、HTTP 代理请求目标形态（`absolute-form`、`authority-form`）以及框架内日志文件轮转与压缩。
- 将 macOS Docker VM 内测得的吞吐或延迟数据作为正式性能基准。

## Further Notes

- **只读参考约束**：只读参考仓库严禁任何修改；本规格说明已逐项覆盖并消除 `docs/reference/kama-pitfalls.md` 中核实的 HTTP、路由、中间件、**Session**、TLS、工具耦合与构建缺陷。
- **全局大请求体内存边界说明**：单连接 `maxBodyBytes = 10 MiB` 仅约束单条连接，不等价于并发上传场景下的全局防 OOM 配额；后续可按需增量引入全局请求体字节配额。
- **协作式取消边界**：鉴于框架拒绝 `detach()` 与强杀线程，若业务 Handler 永久阻塞且完全忽略 `isCancelled()`，进程无法在有限时间内完成优雅停机。
- **压测判据说明**：真实 Linux 压测报告须注明 `wrk` 的 coordinated omission 测量特性；因 glibc `ptmalloc2` 会保留部分已释放堆页，运行时内存稳定性以“多轮重复压测后稳态 RSS 趋于平台期、不单调增长”为判据，并与 ASan/LSan 零泄漏结果交叉印证。
