# Hybrid I/O Execution with Bounded Offload Quota and Non-Blocking Three-Phase Shutdown

Lightweight request handlers run synchronously on the owning **Sub Loop** by default (with throughput gains verified by benchmarks), while blocking or CPU-intensive routes opt into an optional **Worker Pool** using explicit `WorkerTask` and `WorkerResult` structs with `std::move` ownership transfer. Total offloaded work is bounded globally by **Offload Quota** (`maxOutstandingTasks`: queued + running + pending results ≤ cap), acquired on submission and released only when dropped prior to execution or consumed/discarded by the owning loop. Shutdown separates the bounded **Drain Window** (a single global `drainDeadline`, default 5s, governing network admission and connection draining) from the thread teardown phase: no active `EventLoop` ever blocks on `WorkerPool::join()`, threads are never detached, and an external lifecycle thread joins workers while loops remain alive to drain/discard late results and return remaining quota before closing `eventfd` and joining loops.

## Considered Options

- **Dispatching all requests through a thread pool**: rejected because lightweight endpoints would pay unnecessary cross-thread wakeups and queue contention.
- **Enforcing a single hard timeout over both network drain and thread teardown via `detach()` or forced cancellation**: rejected because detaching or killing threads risks use-after-free, resource leaks under ASan/TSan, and unsafe C++ state corruption.
- **Bounding only the worker queue length**: rejected because early disconnects, timeouts, or slow result consumption allow running tasks and pending results to grow unbounded.

## Consequences

- Listening endpoints and connections close deterministically at `drainDeadline`, while late results from slow handlers (e.g., a 7s handler under a 5s drain window) are safely discarded with **Offload Quota** returning to zero before loop `eventfd` teardown.
- Because the framework refuses to `detach()` or forcibly terminate threads, a handler that blocks indefinitely and ignores cooperative cancellation will prevent finite-time teardown.
