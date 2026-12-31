# Connection 内部 Loop-Host Seam 与 Transport Step-Directive 架构深化规格说明

Status: ready-for-agent
ADR References: ADR-0001, ADR-0002, ADR-0003

## Problem Statement

本框架的核心网络状态机与协议适配层已完成首轮功能闭环，但在最高变更热区（**Connection** 与 **Transport**）仍存在两处显著的架构摩擦，直接制约后续演进速度、定位效率与测试确定性：

- **最高热区缺乏局部性与测试面**：**Connection** 是全仓规模最大、提交最密集的 module，集中承载 7 类超时归并、读写背压高低水位、分轮 I/O 预算、HTTP/1.1 Pipelining 与 `100 Continue` FIFO、半关闭与关闭态丢弃、**Worker Pool** 单飞卸载以及 **Drain Window** 收紧逻辑。然而当前它与 **Sub Loop** / **Main Loop** 存在双向接缝泄漏（直接持有具体 `EventLoop` 引用并把 `EventLoop` 内部定时器容器的迭代器暴露到 **Connection** 的公开 interface 上），同时直接执行 Linux socket 系统调用、直接读取真实墙钟时间并直接装配 `WorkerTask` 归属 Loop 指针。结果导致 **Connection** 的 interface 无法作为测试面，全仓没有任何 **Connection** 单元测试，所有协议与超时状态机均被迫依赖慢速、含 `sleep_for` 的全量集成测试间接验证。
- **`Transport` interface 过宽且泄漏协议细节**：**Transport** 当前暴露了 18 个虚函数（包含 11 个零散状态/字节查询谓词与 1 个零调用死方法 `isShutdownComplete`），并且把明文与加密的差异（3 处 `isEncrypted` 分支）、TLS 1.2 与 TLS 1.3 被动关闭可写策略（`allowsWriteAfterPeerClose`）以及写路径 `WANT_READ` 编排（跨 5 个方法传递的 `waitForWireRead` 与 `needsWireInputForWrite`）泄漏到 **Connection** 之中。这使得 TLS 协议语义改动必须与 **Connection** 联动修改，削弱了 **Transport** seam 的 depth 与 locality。

## Solution

采用**两阶段顺序深化**策略，在不打破 ADR-0001、ADR-0002、ADR-0003 任何核心不变量、且不改动对外领域词表的前提下，重塑 **Connection** 上下两条核心 seam：

- **Phase 1 — 在 **Connection** 下方建立统一薄虚函数内部 `ConnectionHost` seam，收回定时器索引并补齐确定性单测安全网**：
  - 将定时器迭代器与 `EPOLL_CTL_DEL` 所需的描述符索引完全收归 `EventLoop` 内部连接槽位，从 **Connection** interface 中删除所有定时器与裸 fd 泄漏方法。
  - 在 **Connection** 下方引入唯一一条内部 `ConnectionHost` seam，统一封装字节通道 I/O、poller 关注集变更、定时器登记/取消、continuation 调度、关闭请求、drain 状态与截止时间查询、单调时钟读取以及 **Worker Pool** 任务提交（由生产 adapter 负责填入归属 Loop 并转交 **Worker Pool**）。
  - 围绕 `ConnectionHost` 的内存虚拟时钟测试 adapter，装配**真实** `PlainTransport` 与 `TlsTransport`（绝不 mock 旧 **Transport**），构建毫秒级、完全确定性的 **Connection** 状态机单元测试套件，为 Phase 2 提供无损穿越的安全网。
- **Phase 2 — 将 18 方法 `Transport` interface 收缩为正交 `TransportStep` 步进指令 seam**：
  - 直接演进公开 **Transport** interface，移除死方法与 11 个零散状态谓词，让每次步进操作统一返回结构化的 `TransportStep`（包含正交的 `status`、`phase`、`wireReadNeed`、独立 `needsClosingWireDiscard` 与带硬不变量的 `needsOutboundFlush`），并提供轻量只读状态快照与待处理字节数查询。
  - 将加密态关闭丢弃、TLS 1.2/1.3 被动关闭策略及写路径 `WANT_READ` 阻塞语义全部收回 **Transport** adapter 内部，使 **Connection** 对明文与 TLS 版本彻底盲视，同时保留明文关闭的零拷贝丢弃快路径。
  - 依据 CTest 实测耗时分布，将已被确定性单测覆盖的冗余 `sleep_for` 超时集成测试瘦身，同时保留真实 `epoll_wait` + `steady_clock` 端到端冒烟验证。

## User Stories

### Phase 1：`EventLoop` 所有权收口与 `ConnectionHost` 内部 Seam

1. 作为框架维护者，我希望 `EventLoop` 将每条连接的定时器迭代器与用于 `EPOLL_CTL_DEL` 的描述符索引完全封装在自身内部连接槽位中，以便 **Connection** 的公开 interface 不再暴露任何定时器容器类型或裸文件描述符。
2. 作为框架维护者，我希望 `EventLoop` 在执行定时器容器擦除或触发连接超时回调之前，总是先提取并清空内部槽位中的定时器迭代器，以便防止回调重入导致悬空迭代器或重复擦除。
3. 作为框架维护者，我希望 **Connection** 在本地缓存上次已向 host 登记的截止时间并在 `syncTimer` 计算结果未变化时短路返回，以便避免在高频 I/O 循环中反复对底层定时器容器执行无意义的删改操作。
4. 作为框架维护者，我希望每条 **Connection** 独占一个 `ConnectionHost` 实例，所有控制面与字节通道操作均隐式绑定到当前连接，以便 **Connection** 发起读写、更新关注集、装卸定时器、调度 continuation 与请求关闭时无需反复传递 **ConnId** 或文件描述符。
5. 作为框架维护者，我希望 `ConnectionHost` 生产 adapter 独占该连接的 `UniqueFd`，并在 `EventLoop` 四步同步关闭（失效 **ConnId** → 删定时项 → `EPOLL_CTL_DEL` → 关闭 fd 后释放连接配额）的第 4 步由 **Connection** 显式触发释放，以便完整保持 ADR-0001 与 ADR-0003 的确定性生命周期与线程归属不变量。
6. 作为框架维护者，我希望 **Connection** 通过 `ConnectionHost` 提交 **Worker Pool** 任务并由生产 adapter 在内部填充归属 Loop 指针后转交 **Worker Pool**，以便 **Connection** 彻底解除对具体 `EventLoop` 与 `WorkerPool` 类型的直接依赖。
7. 作为框架维护者，我希望 `ConnectionHost` 使用薄虚函数基类且保留 **Connection** 实现在独立编译单元中，以便在不引入头文件模板膨胀的同时将生产热路径的间接调用开销控制在可忽略水平。
8. 作为框架维护者，我希望 **Connection** 的全部时间感知逻辑均通过 `ConnectionHost` 提供的单调时钟获取当前时刻，以便测试环境能够精确控制虚拟时间推进而无需真实等待。

### Phase 1：`Connection` 确定性状态机测试安全网

9. 作为测试作者，我希望使用内存双向字节通道、虚拟时钟与可控任务队列构建 `ConnectionHost` 测试 adapter，以便在不创建任何真实 socket、epoll 实例或后台线程的情况下完整驱动 **Connection**。
10. 作为测试作者，我希望 Phase 1 的 **Connection** 单元测试全部装配真实的 `PlainTransport` 与 `TlsTransport`（不 mock 旧的 18 方法 **Transport**），以便在 Phase 2 重构 **Transport** interface 时这套状态机测试安全网能够直接校验行为等价性而不会随之破碎。
11. 作为测试作者，我希望能够在毫秒内确定性验证 **Connection** 全部 7 类超时（`handshakeTimeout`、`headerTimeout`、`bodyTimeout`、`idleTimeout`、`writeStallTimeout`、`closeDeadline`、`workerTimeout`）的激活、重置、优先级归并与到期关闭行为，以及 `syncTimer` 不变短路不产生多余定时器更新。
12. 作为测试作者，我希望能够在无 socket 环境下确定性验证入站读背压高低水位滞回、每轮读写字节预算耗尽后的 continuation 调度、以及队列由空转非空时的直写快路径与 `writeStallTimeout` 不因追加写入而误重置。
13. 作为测试作者，我希望能够在无 socket 环境下确定性验证 HTTP/1.1 Pipelining 单飞暂停与恢复、`Expect: 100-continue` 与前序响应的严格 FIFO 顺序、以及请求报文超限/语法错误的错误响应与关闭流程。
14. 作为测试作者，我希望能够在无真实线程池的环境下确定性验证 **Worker Pool** 任务提交成功、配额满返回 `503 Service Unavailable`、超时触发协作取消令牌、提前断连取消任务以及迟到或序号不匹配结果的无害丢弃。
15. 作为测试作者，我希望能够在无 socket 环境下确定性验证 **Drain Window** 启动后对空闲连接、在途请求、新请求与 `closeDeadline` 收紧的精确行为，以及明文、TLS 1.2 与 TLS 1.3 下的对端半关闭和服务端主动优雅关闭流程。

### Phase 2：`Transport` Step-Directive Seam 收缩

16. 作为框架维护者，我希望直接演进公开 **Transport** interface，移除零调用死方法 `isShutdownComplete` 以及 11 个分散的布尔状态查询谓词，以便消除宽浅接口负担并避免保留废弃兼容桥。
17. 作为协议开发者，我希望 **Transport** 的每次步进操作（消费入站线缆字节、处理入站 EOF、关闭态丢弃入站字节、关闭态丢弃 EOF、写入应用明文、刷出待发送出站数据、发起优雅关闭）都统一返回结构化的 `TransportStep`，以便调用方单次获取本次操作的状态与后续调度指令。
18. 作为协议开发者，我希望 `TransportStep` 使用协议无关的 `phase` 字段（`kHandshaking`、`kOpen`、`kPeerClosedWritable`、`kPeerClosedReadOnly`、`kLocalShutdownQueued`）统一表达握手、正常通行、TLS 1.3/明文被动关闭可写、TLS 1.2 被动关闭只读与本地关闭告警入队状态，以便 **Connection** 无需查询 `allowsWriteAfterPeerClose` 或感知 TLS 版本差异。
19. 作为协议开发者，我希望 `TransportStep` 使用独立的 `needsClosingWireDiscard` 布尔字段表明关闭态入站字节是否仍需经由线缆接收缓冲喂给 **Transport** 识别协议关闭帧，以便在明文或已收齐 `close_notify` 的 TLS 连接上继续走零拷贝栈缓冲丢弃快路径，同时彻底删掉 **Connection** 中全部 3 处 `isEncrypted` 分支。
20. 作为协议开发者，我希望 `TransportStep` 使用正交的 `wireReadNeed`（`kNone`、`kForProgress`、`kForWrite`）与 `needsOutboundFlush` 表达入站读取需求与出站续跑需求，并强制满足硬不变量“当 `wireReadNeed == kForWrite` 时 `needsOutboundFlush` 必须为 `false`”，以便彻底消除 **Connection** 中跨多个函数传递的 `waitForWireRead` / `flushWaitingForRead` 临时标志。
21. 作为框架维护者，我希望 **Transport** 提供轻量的只读当前状态快照与入/出站待处理字节数查询，以便 **Connection** 在初始握手启动、定时器同步、读背压水位与写缓冲硬上限记账时直接读取而无需冗余查询接口。
22. 作为安全与协议测试作者，我希望保留 `TlsTransport` 上现有的 6 个底层 `*ForTest()` 内部测试钩子以继续验证 ADR-0003 固定地址 16 KiB staging chunk 与 OpenSSL `BIO_set_callback_ex` 故障注入，同时删除 `PlainTransport` 测试中针对死方法 `isShutdownComplete` 的旧断言，并将明文与 TLS 协议行为单元测试全面迁移到 `TransportStep` interface。

### 集成测试瘦身与质量门禁

23. 作为框架维护者，我希望在裁剪集成测试之前先采集真实 CTest 用例耗时分布，仅移除已被 Phase 1 确定性单测完整覆盖且高度依赖 `sleep_for` 的冗余边界超时组合，以便有据可依地缩短日常与 CI 验证耗时。
24. 作为运维与质量保障人员，我希望集成测试套件始终保留至少一组基于真实 Linux `epoll_wait` 与 `steady_clock` 的超时冒烟用例，以及完整的真实 socket、OpenSSL TLS、多 **Sub Loop**、**Worker Pool** 与三阶段优雅停机端到端覆盖。
25. 作为框架维护者，我希望 Phase 1 与 Phase 2 完成后均通过仓库静态护栏检查、全量 CTest、ASan+UBSan+LSan 与 TSan 重复门禁，以及压测脚本冒烟检查，确保零回归、零数据竞争、零内存泄漏。

## Implementation Decisions

### 1. 两阶段执行依赖与零回归策略

- 本规格按严格的两阶段顺序拆解与交付：
  - **Phase 1（Loop-Host Seam + `Connection` 单测网）**：落地 `ConnectionHost` 内部 seam、`EventLoop` 内部连接槽位改造与 **Connection** 全状态机单元测试套件。此阶段不改动 **Transport** 公开 interface，且所有 **Connection** 单元测试必须使用真实 `PlainTransport` 与 `TlsTransport`。
  - **Phase 2（`Transport` Step-Directive Seam + 集成测试实测瘦身）**：在 Phase 1 单测网持续绿灯的保护下，收缩公开 **Transport** interface 为 `TransportStep` 契约，清理 **Connection** 中的协议泄漏与分散状态编排，对齐 `PlainTransport` / `TlsTransport` 单元测试，最后基于 CTest 实测耗时精简冗余慢速超时集成用例。

### 2. Phase 1：`ConnectionHost` 统一内部 Seam 设计

- **Seam 归属与分发方式**：`ConnectionHost` 是位于网络内部命名空间的薄虚函数基类，不向框架外部公开导出；**Connection** 的核心状态机实现继续保留在独立编译单元中，不进行头文件模板化。
- **每连接独占实例**：每条 **Connection** 独占一个 `ConnectionHost` 实例。所有面向当前连接的 I/O 与控制面调用均不需要传入 **ConnId** 或文件描述符。
- **统一职责面**：`ConnectionHost` 统一覆盖四类外部依赖，不再拆分成多条子 seam：
  1. **字节通道操作**：按单轮预算读取线缆字节至接收 `Buffer`（区分读到字节、预算为 0、`EAGAIN`/暂时无数据、EOF、错误）、发送线缆字节片段（`MSG_NOSIGNAL` 语义，区分写出字节、`EAGAIN`、错误）、有界零拷贝原始丢弃（用于无需协议解析的关闭态丢弃）、半关闭写端（`shutdown(SHUT_WR)`）、查询底层 socket 待决错误码、同步关闭通道并释放底层资源。
  2. **事件循环控制面**：更新 poller 关注事件掩码、登记或更新单活跃定时截止时间、取消当前连接定时器、请求安排下一轮 continuation、请求归属 Loop 关闭当前连接。
  3. **运行期共享状态与时钟**：查询归属 Loop 是否进入 **Drain Window**、获取全局 `drainDeadline`、读取单调时钟当前时间 `now()`。
  4. **异步卸载提交**：向 **Worker Pool** 提交构造好的 `WorkerTask`（当未配置 **Worker Pool**、配额已满或已进入排空期时返回提交失败）。生产 adapter 在提交前于内部为任务填入归属 `EventLoop` 指针并转交 **Worker Pool**，从而使 **Connection** 完全不再持有 `EventLoop` 引用或 `WorkerPool` 指针。

### 3. Phase 1：`EventLoop` 连接槽位与生命周期不变量（守恒 ADR-0001 / ADR-0003）

- **内部连接槽位**：`EventLoop` 的连接映射表由直接映射智能指针升级为映射内部连接槽位结构，槽位独占持有该连接的 `std::shared_ptr<Connection>`、用于 `EPOLL_CTL_DEL` 的 `int fd` 以及 `std::optional<TimerIter>`。
- **彻底清理 **Connection** 泄漏面**：从 **Connection** 的公开 interface 中删除 `fd()`、`TimerMap`、`TimerIter`、`hasTimer()`、`timerIter()`、`setTimer()` 与 `clearTimer()`。
- **四步同步关闭保序（ADR-0001 + ADR-0003）**：
  1. 从 `EventLoop` 连接映射表中取出并擦除 **ConnId** 对应槽位（立即失效 **ConnId**）。
  2. 在 `timers_.erase` 前先提取并清空槽位中的 `timerIter`，再从定时器容器删除该条目。
  3. 若槽位记录的 `fd` 有效，执行 `EPOLL_CTL_DEL`。
  4. 调用 **Connection** 的关闭收尾方法：标记已关闭、取消在途 `Worker` 请求的协作取消令牌，并通过 `ConnectionHost` 立即释放其生产 adapter 独占的 `UniqueFd`；随后 `EventLoop` 递减全局活跃连接计数。由此确保 **Connection** 独占 socket 描述符且在所属 **Sub Loop** / **Main Loop** 线程同步释放，与 ADR-0001 和 ADR-0003 完全一致。
- **两条硬实现不变量**：
  - **`syncTimer()` 不变短路缓存**：**Connection** 在内部维护最近一次向 `ConnectionHost` 成功登记的 `std::optional<Clock::time_point>` 截止时间缓存。每次计算最早活跃截止时间后，若与缓存值相等则直接短路返回，不触发 `ConnectionHost` 的定时更新或取消调用；当 `onTimerExpired` 触发或连接关闭时同步清空本地缓存，确保下次重新登记不会被误短路。
  - **定时器触发/取消先提后清**：`EventLoop` 在 `processExpiredTimers` 分发 `onTimerExpired` 之前，以及在更新/取消定时器执行 `timers_.erase` 之前，必须先提取并清空槽位中的 `timerIter` 再执行后续操作，避免回调重入触发二次擦除或访问失效迭代器。

### 4. Phase 2：`Transport` Step-Directive Seam 契约

- **直接演进，不留兼容桥**：公开 **Transport** 抽象基类直接升级为紧凑的步进指令契约；删除死方法 `isShutdownComplete()`，以及 `isEncrypted()`、`isHandshakeComplete()`、`isLocalShutdownQueued()`、`peerCloseReceived()`、`allowsWriteAfterPeerClose()`、`needsWireInput()`、`needsWireInputForWrite()`、`needsOutboundContinuation()` 等零散谓词。
- **核心步进操作集合**：保留 7 个步进操作（消费入站线缆字节、处理入站 EOF、关闭态丢弃线缆字节、关闭态丢弃 EOF、写入应用明文、刷出待发送出站数据、发起优雅关闭），但返回类型从裸状态枚举统一升级为结构化的 `TransportStep` 值对象；外加轻量的只读当前步进状态快照（`state()`）与入站/出站待处理字节数查询（供 **Connection** 进行初始握手检查、背压水位与写缓冲上限记账）。
- **正交 `TransportStep` 字段契约**：
  - `status`：本次步进执行结果，取值为 `kOk`（正常推进或正常挂起等待条件）、`kClosed`（通道已因对端/本端关闭而不再接受当前方向操作）或 `kError`（协议致命错误或超出安全上限，调用方应立即关闭连接）。
  - `phase`：连接协议阶段枚举，取值为：
    - `kHandshaking`：握手未完成（仅 TLS 握手期间存在）。
    - `kOpen`：握手完成，双向可正常收发应用数据。
    - `kPeerClosedWritable`：已收到对端优雅关闭信号，但协议允许继续写完已受理响应后再发送本端关闭（覆盖明文半关闭与 TLS 1.3 RFC 8446）。
    - `kPeerClosedReadOnly`：已收到对端关闭信号，且协议禁止继续写入应用数据，仅可推进或排空本端关闭告警（覆盖 TLS 1.2 RFC 5246）。
    - `kLocalShutdownQueued`：本端优雅关闭信号已进入有序出站队列（明文立即标记，TLS 在 `close_notify` 成功写入出站链路后标记）。
  - `wireReadNeed`：协议推进对入站线缆字节的需求枚举，取值为：
    - `kNone`：当前不依赖新增入站字节。
    - `kForProgress`：握手或常规解码需要更多入站线缆字节才能前进。
    - `kForWrite`：写路径或关闭告警发包因底层协议状态（如 TLS 重协商/握手期写阻塞 `WANT_READ`）被入站字节阻塞，须等待新入站字节到达后再重试出站。
  - `needsClosingWireDiscard`（独立布尔字段）：仅用于 `kClosing` 阶段（及进入 `kClosing` 时的切换决策）——当为 `true` 时，**Connection** 保留线缆接收缓冲并将关闭态收到的字节送入 `Transport` 的关闭丢弃操作以识别对端 `close_notify`；当为 `false` 时（明文连接或已收到对端 `close_notify` 的 TLS 连接），**Connection** 直接丢弃已有线缆接收缓冲并走零拷贝栈缓冲原始丢弃直至真实 TCP EOF。
  - `needsOutboundFlush`（布尔字段，含硬不变量）：表示 **Transport** 内部仍有待加密明文、固定在途分块、`wbio` 密文或尚未入队的 `close_notify` 需要通过后续 `flushOutbound` 推进。**硬不变量：当 `wireReadNeed == kForWrite` 时，`needsOutboundFlush` 必须为 `false`**，从契约层杜绝 **Connection** 在写路径等待入站字节时错误调度空转 continuation。
- **`Connection` 侧状态机清理**：
  - 删除 **Connection** 中全部 3 处 `isEncrypted()` 分支，统一改为依据 `needsClosingWireDiscard` 路由关闭态丢弃路径。
  - 删除 **Connection** 中 `allowsWriteAfterPeerClose()` 分支，改为直接按 `phase`（`kPeerClosedWritable` vs `kPeerClosedReadOnly`）决定保留还是取消在途卸载/已受理请求。
  - 删除跨 `pumpWireInput`、`handleRead`、`send`、`driveOutbound`、`beginGracefulClose` 传递的 `waitForWireRead` / `flushWaitingForRead` 临时参数，完全由 `TransportStep` 的 `wireReadNeed` 与 `needsOutboundFlush` 驱动关注集与 continuation 调度。
- **内部钩子与文档边界**：
  - 保留 `TlsTransport` 现有的 6 个底层 `*ForTest()` 内部测试钩子用于验证 ADR-0003 固定地址 16 KiB staging chunk 与 OpenSSL BIO 故障注入，不向公开 **Transport** interface 增加任何测试专用方法。
  - 不修改 `GLOSSARY.md` 与现有 3 份 ADR（ADR-0001、ADR-0002、ADR-0003）。

## Testing Decisions

### 什么构成高质量测试

- **以 Seam 的 interface 作为测试面（Replace, Don't Layer）**：测试只通过模块公开或目标 seam 的输入与可观测输出进行断言（字节输出、poller 事件掩码、定时截止时间、关闭触发、任务提交/取消、返回的 `TransportStep` 字段），不穿透断言 **Connection** 私有标志位；新单测建立后，按实测耗时清理冗余慢速集成用例，而非只增不减地堆叠重复测试。
- **真实协作者优先**：Phase 1 的 **Connection** 单元测试必须装配真实的 `PlainTransport` 与 `TlsTransport`，杜绝 mock 旧 **Transport**；这既验证了真实 TLS 握手/分片/半关闭与 **Connection** 的协同行为，又确保 Phase 2 重构 **Transport** 时测试安全网可直接用于回归守护。

### 被测模块与三层测试 Seam

1. **Seam 1（新增内部 Seam）：`Connection` 单元测试（via 内存虚拟时钟 `ConnectionHost` + 真实 `PlainTransport` / `TlsTransport`）**
   - 覆盖范围：
     - **定时与缓存**：7 类超时各自独立触发与多截止时间归并；`syncTimer()` 截止时间不变时不重复调用 host 定时更新；到期回调重入边界。
     - **背压与预算**：入站高/低水位滞回暂停与恢复读事件；解析/握手需要更多输入时软高水位不死锁；每轮读写字节预算耗尽触发 continuation；写缓冲超 `maxWriteBufferBytes` 立即关闭；队空直写快路径与非空追加不重置 `writeStallTimeout`。
     - **HTTP/1.1 协议与卸载**：Pipelining 多请求单飞暂停与恢复推进；`Expect: 100-continue` 与前序响应 FIFO 保序；**Worker Pool** 任务提交、配额满 503、`workerTimeout` 协作取消、连接关闭取消、迟到或过期序号结果安全丢弃。
     - **优雅关闭与 TLS 协同**：**Drain Window** 下空闲连接立即关闭、活跃请求限期收尾、`closeDeadline` 被 `drainDeadline` 收紧；明文半关闭、TLS 1.3 被动 `close_notify` 允许写完已受理响应、TLS 1.2 被动 `close_notify` 立即取消在途卸载并禁止再写；服务端主动关闭时明文走零拷贝 `recvDiscard` 而未收 `close_notify` 的 TLS 走 `wireInputBuffer` 丢弃直至收到 `close_notify` 后切回零拷贝丢弃。
   - **既有测试参考（Prior Art）**：参考仓库既有无 socket 确定性 TLS 单元测试套件的双向内存对接模式（客户端/服务端成对内存驱动 + 任意字节分片投递）来构造 **Connection** 的 TLS 交互用例，以及既有单 Loop HTTP 合规测试与卸载集成测试的协议边界场景清单。

2. **Seam 2（既有公开 Seam 收缩）：`PlainTransport` 与 `TlsTransport` 单元测试**
   - 删除 `PlainTransport` 单元测试中针对已移除死方法 `isShutdownComplete` 的断言，全面改为校验 `TransportStep` 的 `status`、`phase`、`wireReadNeed`、`needsClosingWireDiscard` 与 `needsOutboundFlush`。
   - 扩展 `TlsTransport` 单元测试以显式验证 `TransportStep` 正交契约与硬不变量：
     - 握手期与读阻塞期返回 `wireReadNeed == kForProgress`；
     - 写路径 `WANT_READ` 时返回 `wireReadNeed == kForWrite` 且 **`needsOutboundFlush == false`**；
     - TLS 1.3 被动 `close_notify` 跃迁至 `kPeerClosedWritable`，TLS 1.2 跃迁至 `kPeerClosedReadOnly`；
     - 未收对端 `close_notify` 前 `needsClosingWireDiscard == true`，收到后转为 `false`；
     - 保留既有 6 个 `*ForTest()` 驱动的固定地址 16 KiB staging chunk 与 OpenSSL `BIO_set_callback_ex` 故障注入测试。

3. **Seam 3（既有端到端 Seam 实测瘦身）：`Server` 集成测试与 `EventLoop` 闭环验证**
   - 在删除任何现有集成用例前，先运行 CTest 记录各集成测试的实际耗时分布。
   - 将耗时高、依赖 `sleep_for` 穷举多种超时数值/组合且已被 Seam 1 完整覆盖的集成子用例迁出或精简；**必须保留**至少一组真实 `epoll_wait` + `steady_clock` 触发超时的端到端冒烟用例，以及完整的真实 TCP/TLS、多 **Sub Loop**、**Worker Pool** 与三阶段优雅停机端到端验证（同时覆盖 `EventLoop` 四步同步关闭与 `slot.timerIter` 先提后清）。
   - 验收门禁：仓库静态护栏检查、全量 CTest、ASan+UBSan+LSan 与 TSan 重复验证、压测脚本冒烟均须全绿通过。

## Out of Scope

- 架构评审报告中的其余候选项（**候选 3** `RequestPipeline` 深化、**候选 4** `SessionStorage` 折叠与 **Session** 解耦、**候选 5** `SharedServerState` 封装与 **Main Loop** acceptor 拆分）不在本规格范围内。
- 修改 `GLOSSARY.md` 或修改/新增 ADR（ADR-0001、ADR-0002、ADR-0003 保持原样）。
- 对外提供旧版 18 方法 **Transport** 的向后兼容垫片或新增 CMake 安装/ABI 导出规则。
- 在 Phase 1 单元测试中构造 mock **Transport**。
- 删除或重写 `TlsTransport` 现有的 6 个底层 `*ForTest()` 内部测试钩子。
- 新增 HTTP/2、WebSocket、kTLS 或 `io_uring` 等新协议/内核特性。

## Further Notes

- Phase 1 完成后仓库即可处于完全可构建、全量测试与 Sanitizer 门禁全绿的中间稳定状态；Phase 2 在该稳定基线上直接演进 **Transport** seam，可最大化降低复杂状态机重构的风险。
- 下一步可直接基于本规格运行 `/to-tickets`，将 Phase 1 与 Phase 2 拆解为带依赖阻塞边的可执行 tracer-bullet tickets。
