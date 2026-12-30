-- Scenario 5: High-concurrency Session read/write/rotate/logout mix.
-- Exercises MemorySessionStorage (64 cache-line-aligned shared_mutex shards),
-- Session CSPRNG creation (login), concurrent reads (me), regenerateId() (rotate),
-- and destruction (logout) using the exact SID Cookie contract of httpserver_demo.
--
-- Design to eliminate spurious 401s under concurrent connections per wrk thread:
--   - `live_pool` holds up to BENCH_SESSION_POOL long-lived SIDs used strictly by
--     GET /api/session/me (read-only).
--   - Lifecycle pipeline (`login` -> `rotate` -> `logout`) uses exclusive pop-before-send
--     queues (`rotate_ready`, `logout_ready`), bounded by BENCH_SESSION_EPHEMERAL per thread,
--     so no SID is concurrently rotated/logged out while another request reads it.
--   - Responses are self-identified via JSON fields + Set-Cookie header so out-of-order
--     completion across connections within a thread stays 100% consistent.

local pool_size     = tonumber(os.getenv("BENCH_SESSION_POOL") or "32") or 32
local max_ephemeral = tonumber(os.getenv("BENCH_SESSION_EPHEMERAL") or "64") or 64
local read_weight   = tonumber(os.getenv("BENCH_SESSION_READ_WEIGHT") or "70") or 70

if pool_size < 1 then pool_size = 1 end
if max_ephemeral < 4 then max_ephemeral = 4 end
if read_weight < 0 then read_weight = 0 end
if read_weight > 99 then read_weight = 99 end

local threads = {}

local live_pool = {}
local live_set = {}
local live_idx = 0
local rotate_ready = {}
local logout_ready = {}

-- Global primitive counters so wrk's thread:get() can aggregate across threads
-- (wrk LuaJIT thread:get() supports primitive globals, not tables).
stat_req_login = 0
stat_req_me = 0
stat_req_rotate = 0
stat_req_logout = 0
stat_resp_200 = 0
stat_resp_401 = 0
stat_resp_503 = 0
stat_resp_other = 0

local ephemeral_inflight = 0

setup = function(thread)
    table.insert(threads, thread)
end

local function extract_sid(headers)
    if not headers then
        return nil, false
    end
    for k, v in pairs(headers) do
        if string.lower(k) == "set-cookie" then
            local vals = (type(v) == "table") and v or {v}
            for _, line in ipairs(vals) do
                -- Check if this is a clear cookie (empty value or Max-Age=0)
                if string.match(line, "^SID=;") or string.match(line, "^SID=%s*;") or
                   string.match(string.lower(line), "max%-age=0") then
                    return nil, true
                end
                local sid = string.match(line, "^SID=([0-9a-f]+)")
                if sid and #sid == 64 then
                    return sid, false
                end
            end
        end
    end
    return nil, false
end

local json_headers = {
    ["Content-Type"] = "application/json",
    ["Connection"] = "keep-alive",
}
local login_body = '{"username":"bench","role":"user"}'

local function make_cookie_headers(sid, with_json)
    if with_json then
        return {
            ["Cookie"] = "SID=" .. sid,
            ["Content-Type"] = "application/json",
            ["Connection"] = "keep-alive",
        }
    end
    return {
        ["Cookie"] = "SID=" .. sid,
        ["Connection"] = "keep-alive",
    }
end

local turn = 0

request = function()
    -- Seed live_pool first so concurrent GET /api/session/me traffic has valid sessions.
    if #live_pool < pool_size and ephemeral_inflight < max_ephemeral then
        stat_req_login = stat_req_login + 1
        ephemeral_inflight = ephemeral_inflight + 1
        return wrk.format("POST", "/api/session/login", json_headers, login_body)
    end

    turn = (turn + 1) % 100
    if turn < read_weight and #live_pool > 0 then
        live_idx = (live_idx % #live_pool) + 1
        local sid = live_pool[live_idx]
        stat_req_me = stat_req_me + 1
        return wrk.format("GET", "/api/session/me", make_cookie_headers(sid, false))
    end

    -- Progress lifecycle queue: logout -> rotate -> login (keeps activeSessions bounded).
    if #logout_ready > 0 then
        local sid = table.remove(logout_ready)
        stat_req_logout = stat_req_logout + 1
        return wrk.format("POST", "/api/session/logout", make_cookie_headers(sid, true), "")
    end

    if #rotate_ready > 0 then
        local sid = table.remove(rotate_ready)
        stat_req_rotate = stat_req_rotate + 1
        return wrk.format("POST", "/api/session/rotate", make_cookie_headers(sid, true), "")
    end

    if ephemeral_inflight < max_ephemeral then
        stat_req_login = stat_req_login + 1
        ephemeral_inflight = ephemeral_inflight + 1
        return wrk.format("POST", "/api/session/login", json_headers, login_body)
    end

    if #live_pool > 0 then
        live_idx = (live_idx % #live_pool) + 1
        local sid = live_pool[live_idx]
        stat_req_me = stat_req_me + 1
        return wrk.format("GET", "/api/session/me", make_cookie_headers(sid, false))
    end

    stat_req_login = stat_req_login + 1
    ephemeral_inflight = ephemeral_inflight + 1
    return wrk.format("POST", "/api/session/login", json_headers, login_body)
end

response = function(status, headers, body)
    if status == 200 then
        stat_resp_200 = stat_resp_200 + 1
    elseif status == 401 then
        stat_resp_401 = stat_resp_401 + 1
        return
    elseif status == 503 then
        stat_resp_503 = stat_resp_503 + 1
        -- Only decrement ephemeral_inflight when POST /api/session/login failed with 503
        -- (self-identified by body so out-of-order responses across connections stay accurate).
        if body and string.find(body, '"session limit reached"', 1, true) then
            if ephemeral_inflight > 0 then
                ephemeral_inflight = ephemeral_inflight - 1
            end
        end
        return
    else
        stat_resp_other = stat_resp_other + 1
        return
    end

    if body and string.find(body, '"logged_out":true', 1, true) then
        if ephemeral_inflight > 0 then
            ephemeral_inflight = ephemeral_inflight - 1
        end
        return
    end

    if body and string.find(body, '"rotated":true', 1, true) then
        local sid = extract_sid(headers)
        if sid then
            table.insert(logout_ready, sid)
        elseif ephemeral_inflight > 0 then
            ephemeral_inflight = ephemeral_inflight - 1
        end
        return
    end

    local sid, cleared = extract_sid(headers)
    if sid and not cleared then
        -- Ignore sliding-renewal Set-Cookie headers returned by GET /api/session/me
        -- for sessions already tracked in live_pool (prevents spurious 401s).
        if live_set[sid] then
            return
        end
        if #live_pool < pool_size then
            live_set[sid] = true
            table.insert(live_pool, sid)
            if ephemeral_inflight > 0 then
                ephemeral_inflight = ephemeral_inflight - 1
            end
        else
            table.insert(rotate_ready, sid)
        end
    end
end

done = function(summary, latency, requests)
    local duration_s = summary.duration / 1000000.0
    local qps = (duration_s > 0) and (summary.requests / duration_s) or 0.0
    local err_pct = (summary.requests > 0) and (summary.errors.status * 100.0 / summary.requests) or 0.0

    local req_login, req_me, req_rotate, req_logout = 0, 0, 0, 0
    local resp_200, resp_401, resp_503, resp_other = 0, 0, 0, 0
    for _, t in ipairs(threads) do
        req_login  = req_login  + (tonumber(t:get("stat_req_login"))  or 0)
        req_me     = req_me     + (tonumber(t:get("stat_req_me"))     or 0)
        req_rotate = req_rotate + (tonumber(t:get("stat_req_rotate")) or 0)
        req_logout = req_logout + (tonumber(t:get("stat_req_logout")) or 0)
        resp_200   = resp_200   + (tonumber(t:get("stat_resp_200"))   or 0)
        resp_401   = resp_401   + (tonumber(t:get("stat_resp_401"))   or 0)
        resp_503   = resp_503   + (tonumber(t:get("stat_resp_503"))   or 0)
        resp_other = resp_other + (tonumber(t:get("stat_resp_other")) or 0)
    end

    io.write("\n--- BENCH_SUMMARY ---\n")
    io.write(string.format("SCENARIO_LABEL=%s\n", os.getenv("BENCH_LABEL") or "session_mix"))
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
    io.write(string.format("SESSION_REQ_LOGIN=%d\n", req_login))
    io.write(string.format("SESSION_REQ_ME=%d\n", req_me))
    io.write(string.format("SESSION_REQ_ROTATE=%d\n", req_rotate))
    io.write(string.format("SESSION_REQ_LOGOUT=%d\n", req_logout))
    io.write(string.format("SESSION_RESP_200=%d\n", resp_200))
    io.write(string.format("SESSION_RESP_401=%d\n", resp_401))
    io.write(string.format("SESSION_RESP_503=%d\n", resp_503))
    io.write(string.format("SESSION_RESP_OTHER=%d\n", resp_other))
    io.write("--- END_BENCH_SUMMARY ---\n")
end
