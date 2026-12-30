-- Scenario 1 & Scenario 2: HTTP/1.1 & HTTPS Keep-Alive GET /ping benchmark.
-- Reused for:
--   - Scenario 1: Plaintext HTTP/1.1 Keep-Alive multi-thread scaling
--   - Scenario 2: HTTPS Keep-Alive TLS 1.2 vs TLS 1.3 comparison
--
-- Usage:
--   wrk -t4 -c128 -d30s --latency -s benchmarks/scripts/keepalive_ping.lua http://127.0.0.1:8080/ping
--   wrk -t4 -c128 -d30s --latency -s benchmarks/scripts/keepalive_ping.lua https://127.0.0.1:8443/ping

wrk.method = "GET"
wrk.path   = os.getenv("BENCH_PATH") or "/ping"
wrk.headers["Connection"] = "keep-alive"

done = function(summary, latency, requests)
    local duration_s = summary.duration / 1000000.0
    local qps = (duration_s > 0) and (summary.requests / duration_s) or 0.0
    local total_err = summary.errors.connect + summary.errors.read +
                      summary.errors.write + summary.errors.timeout +
                      summary.errors.status
    local err_pct = (summary.requests > 0) and (summary.errors.status * 100.0 / summary.requests) or 0.0

    io.write("\n--- BENCH_SUMMARY ---\n")
    io.write(string.format("SCENARIO_LABEL=%s\n", os.getenv("BENCH_LABEL") or "keepalive_ping"))
    io.write(string.format("REQUESTS=%d\n", summary.requests))
    io.write(string.format("DURATION_S=%.3f\n", duration_s))
    io.write(string.format("QPS=%.2f\n", qps))
    io.write(string.format("BYTES_TOTAL=%d\n", summary.bytes))
    io.write(string.format("LATENCY_P50_US=%.2f\n", latency:percentile(50.0)))
    io.write(string.format("LATENCY_P90_US=%.2f\n", latency:percentile(90.0)))
    io.write(string.format("LATENCY_P99_US=%.2f\n", latency:percentile(99.0)))
    io.write(string.format("LATENCY_P999_US=%.2f\n", latency:percentile(99.9)))
    io.write(string.format("LATENCY_MAX_US=%.2f\n", latency.max))
    io.write(string.format("NON_2XX_3XX_STATUS=%d\n", summary.errors.status))
    io.write(string.format("NON_2XX_3XX_PCT=%.4f\n", err_pct))
    io.write(string.format("ERR_CONNECT=%d\n", summary.errors.connect))
    io.write(string.format("ERR_READ=%d\n", summary.errors.read))
    io.write(string.format("ERR_WRITE=%d\n", summary.errors.write))
    io.write(string.format("ERR_TIMEOUT=%d\n", summary.errors.timeout))
    io.write(string.format("ERR_TOTAL=%d\n", total_err))
    io.write("--- END_BENCH_SUMMARY ---\n")
end
