#!/usr/bin/env bash
# Scenario 6: Slow-client backpressure + live SIGTERM graceful shutdown check.
#
# Uses core Perl (IO::Socket::INET + Time::HiRes) so no python3/nc dependency is
# required. Launches slow-header drip clients, slow-reader clients (sending
# pipelined requests without reading responses), and live wrk background traffic,
# then sends SIGTERM and verifies:
#   1. Server exits cleanly with status 0
#   2. Shutdown duration is bounded within MAX_SHUTDOWN_S
#   3. Zero lingering connections remain on the listening port

set -euo pipefail

BINARY="./build/release/examples/httpserver_demo"
HOST="127.0.0.1"
PORT=0
IO_THREADS=2
WORKER_THREADS=2
SLOW_CLIENTS=8
LOAD_DURATION=4
MAX_SHUTDOWN_S=10
OUTPUT_DIR=""
SERVER_CPUS=""
CLIENT_CPUS=""

usage() {
    cat <<'EOF'
Usage: benchmarks/scripts/slow_client_and_sigterm.sh [OPTIONS]

Options:
  --binary=PATH          httpserver_demo binary (default: ./build/release/examples/httpserver_demo)
  --host=ADDR            Bind host (default: 127.0.0.1)
  --port=PORT            Bind port, 0 for ephemeral (default: 0)
  --io-threads=N         Server Sub Loop threads (default: 2)
  --worker-threads=N     Server worker pool threads (default: 2)
  --slow-clients=N       Number of slow clients per type (drip + slow reader, default: 8)
  --duration=S           Live traffic duration before SIGTERM in seconds (default: 4)
  --max-shutdown=S       Maximum allowed graceful shutdown time in seconds (default: 10)
  --server-cpus=LIST     Optional taskset -c CPU list for server
  --client-cpus=LIST     Optional taskset -c CPU list for wrk client
  --output-dir=DIR       Directory to write logs/metrics/summary (default: temp dir)
  --help, -h             Show this help message
EOF
}

require_opt_val() {
    if [[ "$2" -lt 2 ]]; then
        echo "Error: missing value for $1" >&2
        usage >&2
        exit 2
    fi
}

while [[ "$#" -gt 0 ]]; do
    case "$1" in
        --binary=*) BINARY="${1#*=}"; shift ;;
        --binary) require_opt_val "$1" "$#"; BINARY="$2"; shift 2 ;;
        --host=*) HOST="${1#*=}"; shift ;;
        --host) require_opt_val "$1" "$#"; HOST="$2"; shift 2 ;;
        --port=*) PORT="${1#*=}"; shift ;;
        --port) require_opt_val "$1" "$#"; PORT="$2"; shift 2 ;;
        --io-threads=*) IO_THREADS="${1#*=}"; shift ;;
        --io-threads) require_opt_val "$1" "$#"; IO_THREADS="$2"; shift 2 ;;
        --worker-threads=*) WORKER_THREADS="${1#*=}"; shift ;;
        --worker-threads) require_opt_val "$1" "$#"; WORKER_THREADS="$2"; shift 2 ;;
        --slow-clients=*) SLOW_CLIENTS="${1#*=}"; shift ;;
        --slow-clients) require_opt_val "$1" "$#"; SLOW_CLIENTS="$2"; shift 2 ;;
        --duration=*) LOAD_DURATION="${1#*=}"; shift ;;
        --duration) require_opt_val "$1" "$#"; LOAD_DURATION="$2"; shift 2 ;;
        --max-shutdown=*) MAX_SHUTDOWN_S="${1#*=}"; shift ;;
        --max-shutdown) require_opt_val "$1" "$#"; MAX_SHUTDOWN_S="$2"; shift 2 ;;
        --server-cpus=*) SERVER_CPUS="${1#*=}"; shift ;;
        --server-cpus) require_opt_val "$1" "$#"; SERVER_CPUS="$2"; shift 2 ;;
        --client-cpus=*) CLIENT_CPUS="${1#*=}"; shift ;;
        --client-cpus) require_opt_val "$1" "$#"; CLIENT_CPUS="$2"; shift 2 ;;
        --output-dir=*) OUTPUT_DIR="${1#*=}"; shift ;;
        --output-dir) require_opt_val "$1" "$#"; OUTPUT_DIR="$2"; shift 2 ;;
        --help|-h) usage; exit 0 ;;
        *) echo "Error: unknown argument '$1'" >&2; exit 2 ;;
    esac
done

if ! command -v perl >/dev/null 2>&1; then
    echo "Error: perl is required for slow-client socket simulation." >&2
    exit 1
fi
if [[ ! -x "${BINARY}" ]]; then
    echo "Error: binary is not executable: ${BINARY}" >&2
    exit 1
fi

TEMP_DIR_CREATED=0
if [[ -z "${OUTPUT_DIR}" ]]; then
    OUTPUT_DIR="$(mktemp -d)"
    TEMP_DIR_CREATED=1
else
    mkdir -p "${OUTPUT_DIR}"
fi

SERVER_PID=""
CLIENT_PIDS=()

cleanup() {
    for pid in ${CLIENT_PIDS[@]+"${CLIENT_PIDS[@]}"}; do
        if [[ -n "${pid}" ]] && kill -0 "${pid}" 2>/dev/null; then
            kill -TERM "${pid}" 2>/dev/null || true
        fi
    done
    for pid in ${CLIENT_PIDS[@]+"${CLIENT_PIDS[@]}"}; do
        if [[ -n "${pid}" ]]; then
            wait "${pid}" 2>/dev/null || true
        fi
    done
    if [[ -n "${SERVER_PID}" ]] && kill -0 "${SERVER_PID}" 2>/dev/null; then
        kill -KILL "${SERVER_PID}" 2>/dev/null || true
        wait "${SERVER_PID}" 2>/dev/null || true
    fi
    if (( TEMP_DIR_CREATED == 1 )); then
        rm -rf "${OUTPUT_DIR}"
    fi
}
trap cleanup EXIT

SERVER_CMD=()
if [[ -n "${SERVER_CPUS}" ]] && command -v taskset >/dev/null 2>&1; then
    SERVER_CMD+=(taskset -c "${SERVER_CPUS}")
fi
SERVER_CMD+=(
    "${BINARY}"
    --host="${HOST}"
    --port="${PORT}"
    --io-threads="${IO_THREADS}"
    --worker-threads="${WORKER_THREADS}"
    --slow-mode=worker
    --access-log=off
    --log-level=warn
)

SERVER_LOG="${OUTPUT_DIR}/server.log"
: > "${SERVER_LOG}"

echo "Starting server: ${SERVER_CMD[*]}"
"${SERVER_CMD[@]}" > "${OUTPUT_DIR}/server.stdout.log" 2> "${SERVER_LOG}" &
SERVER_PID=$!

# Wait for bound port from stderr ("Listening on http://host:port")
BOUND_PORT=""
for _ in $(seq 1 100); do
    if ! kill -0 "${SERVER_PID}" 2>/dev/null; then
        echo "Error: server exited prematurely during startup." >&2
        cat "${SERVER_LOG}" >&2
        exit 1
    fi
    if [[ -s "${SERVER_LOG}" ]]; then
        BOUND_PORT="$(sed -n 's/.*Listening on https\{0,1\}:\/\/[^:]*:\([0-9][0-9]*\).*/\1/p' "${SERVER_LOG}" | head -n 1 || true)"
        if [[ -n "${BOUND_PORT}" ]]; then
            break
        fi
    fi
    sleep 0.05
done

if [[ -z "${BOUND_PORT}" ]]; then
    echo "Error: timed out waiting for server listening port." >&2
    cat "${SERVER_LOG}" >&2
    exit 1
fi

TARGET_URL="http://${HOST}:${BOUND_PORT}"
echo "Server PID=${SERVER_PID} listening at ${TARGET_URL}"

# Save command metadata
{
    echo "SERVER_CMD=${SERVER_CMD[*]}"
    echo "TARGET_URL=${TARGET_URL}"
    echo "SLOW_CLIENTS_PER_KIND=${SLOW_CLIENTS}"
    echo "LOAD_DURATION_S=${LOAD_DURATION}"
    echo "MAX_SHUTDOWN_S=${MAX_SHUTDOWN_S}"
} > "${OUTPUT_DIR}/commands.txt"

curl -sS --max-time 5 "${TARGET_URL}/metrics" > "${OUTPUT_DIR}/metrics_before.txt"

# Helper Perl script for slow-header drip and slow-reader backpressure clients.
DRIP_HOLD_S=$((LOAD_DURATION + MAX_SHUTDOWN_S + 2))
perl -MIO::Socket::INET -MTime::HiRes=sleep -e '
    my ($host, $port, $count, $hold_s) = @ARGV;
    my @socks;
    for my $i (1..$count) {
        my $s = IO::Socket::INET->new(
            PeerAddr => $host, PeerPort => $port, Proto => "tcp", Timeout => 5
        );
        next unless $s;
        $s->autoflush(1);
        print $s "GET /ping HTTP/1.1\r\nHost: localhost\r\n";
        push @socks, $s;
    }
    my $deadline = time() + $hold_s;
    my $seq = 0;
    while (time() < $deadline && @socks) {
        $seq++;
        my @alive;
        for my $s (@socks) {
            my $ok = eval { print $s "X-Drip-$seq: a\r\n" };
            push @alive, $s if $ok;
        }
        @socks = @alive;
        sleep(0.25);
    }
    close $_ for @socks;
' "${HOST}" "${BOUND_PORT}" "${SLOW_CLIENTS}" "${DRIP_HOLD_S}" > "${OUTPUT_DIR}/slow_drip.log" 2>&1 &
CLIENT_PIDS+=($!)

perl -MIO::Socket::INET -MTime::HiRes=time,sleep -MErrno=EAGAIN,EWOULDBLOCK -e '
    $SIG{PIPE} = "IGNORE";
    my ($host, $port, $count, $hold_s) = @ARGV;
    my @socks;
    # Pipeline 48 x ~64 KiB JSON POST /api/echo requests (~3 MiB per slow reader)
    # to pressure both kernel TCP send queues and per-connection outbound buffers.
    my $body = "{\"pad\":\"" . ("x" x 65500) . "\"}";
    my $len = length($body);
    my $req = "POST /api/echo HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: $len\r\n\r\n$body";
    my $payload = $req x 48;
    for my $i (1..$count) {
        my $s = IO::Socket::INET->new(
            PeerAddr => $host, PeerPort => $port, Proto => "tcp", Timeout => 5
        );
        next unless $s;
        # Shrink receive buffer to encourage server-side TCP send-queue backpressure.
        eval { $s->sockopt(SO_RCVBUF, 4096) };
        $s->blocking(0);
        push @socks, [$s, 0];
    }
    my $total = length($payload);
    my $write_deadline = time() + ($hold_s > 3 ? 3 : $hold_s);
    while (time() < $write_deadline) {
        my $any_pending = 0;
        for my $entry (@socks) {
            my ($s, $off) = @$entry;
            next if !$s || $off >= $total;
            my $chunk = substr($payload, $off, 65536);
            my $n = eval { $s->send($chunk) };
            if (defined $n && $n > 0) {
                $entry->[1] += $n;
                $any_pending = 1;
            } elsif ($!{EAGAIN} || $!{EWOULDBLOCK}) {
                $any_pending = 1;
            } else {
                # Server closed connection (e.g. outbound backpressure cap reached).
                close $s;
                $entry->[0] = undef;
            }
        }
        last unless $any_pending;
        sleep(0.005);
    }
    my $sleep_rem = ($write_deadline - time()) + ($hold_s > 3 ? $hold_s - 3 : 0);
    sleep($sleep_rem) if $sleep_rem > 0;
    for my $entry (@socks) {
        close $entry->[0] if $entry->[0];
    }
' "${HOST}" "${BOUND_PORT}" "${SLOW_CLIENTS}" "${DRIP_HOLD_S}" > "${OUTPUT_DIR}/slow_reader.log" 2>&1 &
CLIENT_PIDS+=($!)

# Background live traffic while slow clients are attached.
WRK_CMD=()
if [[ -n "${CLIENT_CPUS}" ]] && command -v taskset >/dev/null 2>&1; then
    WRK_CMD+=(taskset -c "${CLIENT_CPUS}")
fi
if command -v wrk >/dev/null 2>&1; then
    SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
    WRK_DURATION=$((LOAD_DURATION + 4))
    WRK_CMD+=(wrk -t2 -c32 -d"${WRK_DURATION}s" --latency -s "${SCRIPT_DIR}/keepalive_ping.lua" "${TARGET_URL}/ping")
    echo "CLIENT_CMD=${WRK_CMD[*]}" >> "${OUTPUT_DIR}/commands.txt"
    "${WRK_CMD[@]}" > "${OUTPUT_DIR}/wrk_during_load.txt" 2>&1 &
    CLIENT_PIDS+=($!)
fi

# Also send a short in-flight slow worker request right before SIGTERM.
sleep "${LOAD_DURATION}"

RSS_BEFORE_TERM="$(awk '/^VmRSS:/ {print $2; exit}' "/proc/${SERVER_PID}/status" 2>/dev/null || echo unknown)"
curl -sS --max-time 5 "${TARGET_URL}/metrics" > "${OUTPUT_DIR}/metrics_pre_sigterm.txt" || true
ACTIVE_PRE_TERM="$(awk '/^httpserver_active_connections / {print $2; exit}' "${OUTPUT_DIR}/metrics_pre_sigterm.txt" 2>/dev/null || echo unknown)"

curl -sS --max-time 8 "${TARGET_URL}/api/slow?ms=300&kind=sleep" > "${OUTPUT_DIR}/inflight_slow_resp.txt" 2>&1 &
INFLIGHT_CURL_PID=$!
CLIENT_PIDS+=("${INFLIGHT_CURL_PID}")
sleep 0.08

echo "Sending SIGTERM to PID=${SERVER_PID} (VmRSS=${RSS_BEFORE_TERM} kB, active_connections=${ACTIVE_PRE_TERM})"
TERM_START_NS="$(date +%s%N)"
kill -TERM "${SERVER_PID}"

EXIT_CODE=0
TIMED_OUT=0
DEADLINE_NS=$((TERM_START_NS + MAX_SHUTDOWN_S * 1000000000))
while kill -0 "${SERVER_PID}" 2>/dev/null; do
    NOW_NS="$(date +%s%N)"
    if (( NOW_NS >= DEADLINE_NS )); then
        TIMED_OUT=1
        echo "Error: server did not exit within ${MAX_SHUTDOWN_S}s after SIGTERM!" >&2
        kill -KILL "${SERVER_PID}" 2>/dev/null || true
        break
    fi
    sleep 0.05
done

if wait "${SERVER_PID}"; then
    EXIT_CODE=0
else
    EXIT_CODE=$?
fi
TERM_END_NS="$(date +%s%N)"
SHUTDOWN_MS=$(( (TERM_END_NS - TERM_START_NS) / 1000000 ))
SERVER_PID=""

# Stop client helpers cleanly
for pid in ${CLIENT_PIDS[@]+"${CLIENT_PIDS[@]}"}; do
    if [[ -n "${pid}" ]] && kill -0 "${pid}" 2>/dev/null; then
        kill -TERM "${pid}" 2>/dev/null || true
    fi
done
for pid in ${CLIENT_PIDS[@]+"${CLIENT_PIDS[@]}"}; do
    if [[ -n "${pid}" ]]; then
        wait "${pid}" 2>/dev/null || true
    fi
done
CLIENT_PIDS=()

# Verify port is no longer accepting connections (zero lingering listener)
LINGERING=0
if curl -sS --connect-timeout 1 --max-time 1 "${TARGET_URL}/ping" >/dev/null 2>&1; then
    LINGERING=1
fi

# Check /proc/net/tcp and /proc/net/tcp6 for ESTABLISHED (state 01) sockets on the server port.
HEX_PORT="$(printf '%04X' "${BOUND_PORT}")"
LINGERING_ESTABLISHED=0
for proc_tcp in /proc/net/tcp /proc/net/tcp6; do
    if [[ -r "${proc_tcp}" ]]; then
        count="$(awk -v p=":${HEX_PORT}" '$2 ~ p"$" && $4 == "01" {c++} END {print c+0}' "${proc_tcp}")"
        LINGERING_ESTABLISHED=$((LINGERING_ESTABLISHED + count))
    fi
done

PASS=1
if (( TIMED_OUT != 0 || EXIT_CODE != 0 || LINGERING != 0 || LINGERING_ESTABLISHED != 0 )); then
    PASS=0
fi

{
    echo "SCENARIO=6_slow_client_and_sigterm"
    echo "RESULT=$( (( PASS == 1 )) && echo PASS || echo FAIL )"
    echo "EXIT_CODE=${EXIT_CODE}"
    echo "TIMED_OUT=${TIMED_OUT}"
    echo "SHUTDOWN_MS=${SHUTDOWN_MS}"
    echo "MAX_SHUTDOWN_MS=$((MAX_SHUTDOWN_S * 1000))"
    echo "VMRSS_PRE_SIGTERM_KB=${RSS_BEFORE_TERM}"
    echo "ACTIVE_CONNS_PRE_SIGTERM=${ACTIVE_PRE_TERM}"
    echo "PORT_STILL_ACCEPTING=${LINGERING}"
    echo "ESTABLISHED_SOCKS_AFTER_EXIT=${LINGERING_ESTABLISHED}"
    echo "INFLIGHT_SLOW_RESPONSE=$(cat "${OUTPUT_DIR}/inflight_slow_resp.txt" 2>/dev/null | tr '\n' ' ')"
} | tee "${OUTPUT_DIR}/summary.txt"

if (( PASS == 0 )); then
    echo "Scenario 6 FAILED! See logs under ${OUTPUT_DIR}" >&2
    exit 1
fi
exit 0
