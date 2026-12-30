# C++17 HTTP/HTTPS Server Framework

Core domain vocabulary for the self-built Linux HTTP/HTTPS server framework, establishing unambiguous boundaries across network concurrency, connections, protocol handling, and user state.

## Language

**Main Loop**:
The single event loop that owns the listening endpoint, admits incoming **Connections**, assigns each a **ConnId**, and dispatches them to a **Sub Loop** (or handles their I/O directly in single-loop mode).
_Avoid_: Master Loop, Boss Thread, Acceptor Thread

**Sub Loop**:
A dedicated I/O event loop that exclusively owns its assigned **Connections** for their entire lifetime, driving network I/O, protocol framing, and timeout enforcement.
_Avoid_: Slave Loop, I/O Worker, Reactor Thread

**Connection**:
A single client network channel (plaintext TCP or TLS-over-TCP) exclusively owned by one **Sub Loop** (or the **Main Loop** in single-loop mode) and never accessed directly from any other thread.
_Avoid_: Session, Client, Channel

**Transport**:
The per-connection protocol adapter exclusively owned by a **Connection** that translates between wire bytes and application plaintext bytes (plaintext pass-through or TLS), without owning a socket descriptor or scheduling I/O events.
_Avoid_: SslConnection, SocketWrapper, Codec

**ConnId**:
A monotonically increasing, never-reused identifier assigned by the **Main Loop** that uniquely names a **Connection** across event dispatch, timers, and cross-thread callbacks.
_Avoid_: Socket FD (as identity), Connection Handle

**Worker Pool**:
An optional bounded pool of compute threads to which blocking or CPU-intensive request handlers can be offloaded before posting results back to the owning **Sub Loop** via **ConnId**.
_Avoid_: Thread Pool (when ambiguous with I/O loops), I/O Pool

**Offload Quota**:
The global capacity cap on offloaded work across queued tasks, running tasks, and unconsumed results, acquired upon submission to the **Worker Pool** and released only when dropped before start or consumed/discarded by the owning **Sub Loop**.
_Avoid_: Queue Size, Pool Capacity

**Drain Window**:
The bounded shutdown period anchored to a single global deadline during which already-admitted requests and queued responses may finish before remaining **Connections** are forcefully closed, distinct from the thread teardown phase that follows.
_Avoid_: Shutdown Timeout (when conflated with thread join duration)

**Session**:
Server-side user state persisted across multiple HTTP requests via a cookie token and shared concurrently across threads, distinct from a single network **Connection**.
_Avoid_: Connection, Request Context
