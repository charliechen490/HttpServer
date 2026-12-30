# Isolate Socket I/O in Connection with a Socket-Free Transport and Memory-BIO TLS

Each **Connection** exclusively owns its socket descriptor, wire send buffer, application receive buffer, per-round I/O budgets, timers, and `epoll` interest management, and composes a socket-free **Transport** (`PlainTransport` or `TlsTransport`) that only translates between wire bytes and application plaintext bytes. For TLS, `TlsTransport` uses OpenSSL 3 `BIO_s_mem` (`SSL_set0_rbio` / `SSL_set0_wbio`) in OpenSSL's default write mode (without `SSL_MODE_ENABLE_PARTIAL_WRITE` or `SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER`) backed by a lazily allocated, fixed-address 16 KiB in-flight staging chunk.

## Considered Options

- **Non-blocking Socket BIO (`SSL_set_fd`)**: rejected because OpenSSL issues socket syscalls directly, coupling `EpollPoller` `EPOLLIN`/`EPOLLOUT` toggling to cross-direction `WANT_READ`/`WANT_WRITE` states, bypassing unified `MSG_NOSIGNAL` / per-round budget / wire-queue backpressure enforcement, and preventing socket-free deterministic unit testing.
- **Enabling `SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER` on a growing dynamic buffer**: rejected because buffer reallocation and partial-write retry edge cases introduce subtle OpenSSL retry violations (`SSL_R_BAD_WRITE_RETRY`), whereas a fixed-address 16 KiB in-flight chunk gives an unambiguous retry invariant at negligible memory cost.
- **Inheritance hierarchy (`PlainConnection` / `TlsConnection`) or global `sslConns_` map**: rejected because splitting connection subclasses duplicates socket I/O, budgeting, and `epoll` logic, and external connection maps risk cross-thread races or upper layers accidentally bypassing encryption.

## Consequences

- TLS traffic incurs one extra user-space copy between `BIO_s_mem` and the wire/application buffers compared to direct Socket BIO or kTLS.
- In exchange, upper layers cannot bypass TLS encryption, plaintext connections pay zero `SSL*` memory overhead, outbound accounting and `MSG_NOSIGNAL` / `EPOLLOUT` control stay unified in `Connection`, and `TlsTransport` can be deterministically stress-tested in GoogleTest with arbitrary byte fragmentation, TCP EOF, and TLS 1.2/1.3 close sequences without real sockets.
