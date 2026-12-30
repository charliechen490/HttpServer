-- Scenario 4: IoLoop vs WorkerPool hybrid offload workload.
-- Supports three modes via BENCH_SLOW_MODE:
--   - "slow":  only GET /api/slow?ms=<N>&kind=<sleep|cpu>
--   - "ping":  only GET /ping (used concurrently with a "slow" wrk process to isolate
--              same-loop /ping P99 tail latency cleanly)
--   - "mixed": alternates slow and /ping requests within one wrk run using BENCH_SLOW_RATIO (%)
--
-- Environment variables:
--   BENCH_LABEL      label printed in summary (default: "slow_mixed")
--   BENCH_SLOW_MODE  "mixed" | "slow" | "ping" (default: "mixed")
--   BENCH_SLOW_MS    duration parameter for /api/slow (default: "5")
--   BENCH_SLOW_KIND  "sleep" | "cpu" (default: "sleep")
--   BENCH_SLOW_RATIO integer 0..100 percentage of slow requests in mixed mode (default: 20)

local mode       = os.getenv("BENCH_SLOW_MODE") or "mixed"
local slow_ms    = os.getenv("BENCH_SLOW_MS") or "5"
local slow_kind  = os.getenv("BENCH_SLOW_KIND") or "sleep"
local slow_ratio = tonumber(os.getenv("BENCH_SLOW_RATIO") or "20") or 20
local slow_path  = "/api/slow?ms=" .. slow_ms .. "&kind=" .. slow_kind
local ping_path  = "/ping"

if slow_ratio < 0 then slow_ratio = 0 end
if slow_ratio > 100 then slow_ratio = 100 end

local counter = 0

request = function()
    if mode == "slow" then
        return wrk.format("GET", slow_path, {["Connection"] = "keep-alive"})
    elseif mode == "ping" then
        return wrk.format("GET", ping_path, {["Connection"] = "keep-alive"})
    end
    counter = (counter + 1) % 100
    if counter < slow_ratio then
        return wrk.format("GET", slow_path, {["Connection"] = "keep-alive"})
    end
    return wrk.format("GET", ping_path, {["Connection"] = "keep-alive"})
end

done = function(summary, latency, requests)
    local duration_s = summary.duration / 1000000.0
    local qps = (duration_s > 0) and (summary.requests / duration_s) or 0.0
    local total_err = summary.errors.connect + summary.errors.read +
                      summary.errors.write + summary.errors.timeout +
                      summary.errors.status
    local err_pct = (summary.requests > 0) and (summary.errors.status * 100.0 / summary.requests) or 0.0

    io.write("\n--- BENCH_SUMMARY ---\n")
    io.write(string.format("SCENARIO_LABEL=%s\n", os.getenv("BENCH_LABEL") or "slow_mixed"))
    io.write(string.format("MODE=%s\n", mode))
    io.write(string.format("SLOW_PATH=%s\n", slow_path))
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
