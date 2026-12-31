# 01: 落地 ConnectionHost 内部 Seam 与 EventLoop 连接槽位收口

**What to build:** 在 **Connection** 下方建立统一的薄虚函数内部 `ConnectionHost` seam，将 `EventLoop` 的定时器迭代器与 `EPOLL_CTL_DEL` 所需描述符完全收归 `EventLoop` 内部连接槽位，并由生产 adapter 承担 `UniqueFd` 独占释放与 `WorkerTask` 归属 Loop 填充；同步交付内存虚拟时钟测试 adapter 与首批装配真实 `PlainTransport` 的端到端垂直单元测试，确保既有测试套件全绿且 ADR-0001 / ADR-0003 全部不变量守恒。

**Blocked by:** None (can start immediately)

**Status:** done

- [x] `EventLoop` 连接映射表升级为内部连接槽位，独占保存连接的智能指针、用于 `EPOLL_CTL_DEL` 的描述符值及 `std::optional<TimerIter>`；**Connection** 公开 interface 彻底删除裸描述符访问器与全部定时器容器类型及读写方法。
- [x] `EventLoop` 严格遵守“先提取并清空槽位中的定时器迭代器，再执行定时器容器擦除或分发 `onTimerExpired` 回调”的硬不变量，防止回调重入引发悬空迭代器或重复擦除。
- [x] **Connection** 下方引入位于网络内部命名空间的统一薄虚函数基类 `ConnectionHost`（保持 **Connection** 实现留在独立编译单元、不模板化），覆盖字节通道读写/零拷贝原始丢弃/写半关闭/socket 错误查询/通道关闭、poller 关注集变更、定时器装卸、continuation 调度、关闭请求、drain 状态与 `drainDeadline` 查询、单调时钟读取，以及 `WorkerTask` 提交（生产 adapter 在内部填充归属 Loop 指针后转交 **Worker Pool**）；**Connection** 不再持有具体 `EventLoop` 引用或 `WorkerPool` 指针。
- [x] 每条 **Connection** 独占一个 `ConnectionHost` 实例；生产 adapter 独占 `UniqueFd`，在 `EventLoop` 四步同步关闭（失效 **ConnId** → 删定时项 → `EPOLL_CTL_DEL` → 关闭 fd 后释放连接配额）的第 4 步由 **Connection** 取消在途卸载任务并触发 `ConnectionHost` 立刻释放 fd，随后递减全局活跃连接计数，与 ADR-0001 和 ADR-0003 完全一致。
- [x] **Connection** 的 `syncTimer()` 维护上次已登记截止时间的本地缓存，当计算结果未变化时短路跳过对 host 的定时器更新或取消调用；在超时回调触发或连接关闭时同步清空缓存以防误短路。
- [x] 提供内存双向字节通道 + 虚拟时钟 + 关注集/定时器/continuation/任务提交观测能力的测试 adapter，并以真实 `PlainTransport` 跑通首批 **Connection** 垂直单元测试（基础 Keep-Alive 收发、关闭路径、`syncTimer()` 不变短路验证）。
- [x] 全量既有单元测试、既有集成测试与仓库静态护栏检查在 Linux 容器构建下零警告、全绿通过。
