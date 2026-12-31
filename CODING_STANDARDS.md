# Coding Standards

Review-time judgement standards enforced by `/code-review`. Mechanical invariants (read-only `Kama-HTTPServer/`, public header hygiene, `nlohmann/json` isolation, banned `.detach()`/`sendfile()`, explicit CMake source lists, `bash -n`/`shellcheck`, and `-Werror`) are enforced deterministically by `scripts/check.sh` and `cmake/CompilerOptions.cmake` — do not duplicate them here.

## Concurrency & Lifecycle

- **Honor `GLOSSARY.md` ownership and ADRs**: **Connections** and **Transports** belong exclusively to their owning **Sub Loop** (or **Main Loop** in single-loop mode) and are addressed cross-thread only via **ConnId** (`docs/adr/0001`, `0002`, `0003`). Flag any design that weakens an ADR unless explicitly reopening it.
- **Avoid nested locks**: Release a shard or storage lock before acquiring a per-object lock (such as a `Session` mutex) or invoking user callbacks.
- **Make leases and teardown exception-safe**: Acquire bounded resources (such as **Offload Quota** or session capacity) via RAII or explicit rollback on every throw and early-return path. Keep buffer shrink, close, and stop barriers `noexcept` where failure cannot be recovered.
- **Honor member destruction order**: Declare **Worker Pools**, **Main/Sub Loops**, and bridges so members owning callbacks or shared state outlive threads that touch them.

## State & Single Source of Truth

- **Keep mutable counters in one authoritative place**: Avoid mirroring the same metric or size across two cooperating classes (for example, `SessionManager` and `SessionStorage`) where direct mutation of one can silently drift from the other.
- **Re-read state snapshots after mutating side effects**: Never reuse a cached state snapshot (such as `TransportStep`) across calls that mutate transport or connection state (e.g., `driveOutbound`), and document the invalidation contract whenever a derived value is cached across a seam.
- **Expire and validate consistently**: Every lookup, renewal, or ID regeneration path on time-bounded state (`Session`, timers, **Drain Window**) must apply the same expiration checks. For global cutoffs like **Drain Window**, every entry point that can fire ahead of timer dispatch (cross-thread worker results, I/O read paths, local drain callbacks, and timer callbacks) must share the same `now >= drainDeadline` check and close immediately without writing responses once expired.
- **Keep lifecycle and ordering docs aligned with code**: When changing startup/shutdown ordering, freeze timing, or state-machine failure semantics, verify that prose in `docs/api/` and `docs/learn/` still matches the implementation (`scripts/check-docs.py` verifies signatures and examples, not behavioral ordering prose).

## Numeric, Protocol & Security Hygiene

- **Guard arithmetic before narrowing or wrapping**: Check bounds before adding sizes, computing offsets, converting `uint64_t`/`size_t` to signed/32-bit types, or passing byte counts to POSIX/OpenSSL APIs.
- **Sanitize untrusted input before logging**: Strip or escape `\r`, `\n`, and control characters on every request-derived log field.
- **Validate configuration fail-fast at startup**: Reject contradictory or insecure configs (`SameSite=None` without `Secure`, CORS `allowCredentials` with wildcard `*`, invalid capacities/root dirs) during construction/setup rather than silently degrading at runtime.

## Helper Reuse & Test Discipline

- **Reuse existing internal utilities**: Check shared helpers (`src/http/ascii_utils.h`, `src/http/http_types.cpp`, `tests/tls_test_helpers.h`) before introducing duplicate parsing, ASCII case-folding, or test harness code.
- **Test through public seams (and sanctioned internal seams)**: Write unit and integration tests against public interfaces (`Server`, `HttpParser`, `Router`, `SessionManager`, CLI binaries) or sanctioned internal seams (`ConnectionHost` with real `PlainTransport`/`TlsTransport`—never mock `Transport`). Wrap global test hooks or OpenSSL BIO callbacks in RAII guards, acquire quota/state via real RAII leases rather than raw atomic stores, and keep integration shutdown tests deterministic without arbitrary long sleeps.
- **Cover deadline races with controllable clocks and consistent fixtures**: Test timeout precedence, event-before-timer ordering, and global-drain-before-local-drain boundaries deterministically at both `now < deadline` and `now >= deadline` using `FakeConnectionHost`'s virtual clock rather than relying on integration tests that synchronize after EOF. Construct test preconditions with the minimal non-conflicting config (for example, `shutdownTimeout = 0` rather than an expired `beginDrain` to anchor a zero-delay close).

## Shell & Benchmark Scripts

- **Guard CLI option arity**: Verify `$# -ge 2` before every `shift 2` option branch so missing values fail with exit code `2` and a clear usage error.
- **Keep scripts portable across Ubuntu `mawk` and Bash `set -u`**: Format 64-bit monotonic counters in `awk` with `%.0f` (never `%d`, which overflows 32-bit signed integers in Ubuntu's default `mawk`). Expand potentially empty arrays with `${arr[@]+"${arr[@]}"}`.
- **Preserve failure diagnostics**: Capture tool stderr (such as `openssl` or server startup errors) and print it on failure rather than discarding it to `/dev/null`.
