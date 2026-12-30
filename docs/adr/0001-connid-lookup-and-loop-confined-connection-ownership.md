# Use Main-Loop ConnId Lookup and Loop-Confined Connection Ownership

On the Linux `EpollPoller` Reactor, the **Main Loop** assigns a monotonically increasing, never-reused 64-bit **ConnId** using a plain non-atomic counter (with a low sentinel range reserved for control descriptors such as `listenFd`, `wakeupFd`, and `signalFd`). Events (`epoll_event.data.u64`), timers (`std::multimap<Deadline, ConnId>`), and cross-thread callbacks all identify a **Connection** exclusively by **ConnId** rather than raw pointers or `std::shared_ptr<Connection>`. `std::shared_ptr<Connection>` lives strictly inside the owning loop's connection map and the active callback stack frame; closing executes synchronously in four steps: `erase(connId)` → remove timer entry → `EPOLL_CTL_DEL(nullptr)` → `close(fd)`.

## Considered Options

- **Muduo-style `epoll_event.data.ptr = Channel*` with `weak_ptr` `tie()` anchoring and deferred batch deletion**: rejected because raw pointers expose a use-after-free surface on stale events within the same `epoll_wait` batch, external callbacks capturing `shared_ptr<Connection>` can accidentally destroy socket descriptors or OpenSSL `SSL*` state on the wrong thread, and deferred cleanup queues complicate loop teardown.

## Consequences

- Every `epoll_wait` event, timer firing, and cross-thread result pays one O(1) hash-table lookup on the owning loop.
- In exchange, stale events in the same `epoll_wait` batch, OS file descriptor reuse (ABA), and late **Worker Pool** callbacks degrade into safe no-op table misses, and every **Connection** (including its socket fd and OpenSSL state) is deterministically destroyed on its owning I/O thread.
