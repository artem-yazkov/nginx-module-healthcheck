#!/usr/bin/env bash
#
# test-run-hc.sh
# Starts back-server + nginx with health-check test configs,
# then walks through HTTP scenarios (curl) and STREAM scenarios (nc)
# and verifies whether the peer is reachable (UP) or not (DOWN).
# Aborts immediately if the nginx worker process crashes.
#
# Requirements:
#   - python3
#   - nginx built with ngx_healthcheck module (HTTP + STREAM)
#   - curl, nc (netcat-openbsd or nmap-ncat)
#   - permission to bind ports > 1024
#
# Usage:
#   chmod +x test-run-hc.sh
#   ./test-run-hc.sh
#
# Optional environment variables:
#   NGINX_BIN         - path to nginx binary (default "nginx")
#   NGINX_PREFIX      - nginx -p prefix for relative load_module and log paths
#                       (default: directory of NGINX_BIN)
#   BACK_SERVER       - path to back-server.py (default: next to this script)
#   WAIT_SEC          - seconds to wait after nginx start for HC to run (default 5)
#   BACK_SERVER_QUIET - if 1/true/yes, suppress back-server.py stdout/stderr
#                       (default: 1 - quiet; set 0 to show backend output)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
NGINX_BIN="${NGINX_BIN:-nginx}"

# Resolve NGINX_BIN to an absolute path when possible, then default prefix to
# the directory that contains the binary (load_module *.so looks next to it).
if [[ "$NGINX_BIN" == */* ]]; then
    _nginx_bin_dir="$(cd "$(dirname "$NGINX_BIN")" && pwd)"
    NGINX_BIN="${_nginx_bin_dir}/$(basename "$NGINX_BIN")"
else
    _nginx_resolved="$(command -v "$NGINX_BIN" 2>/dev/null || true)"
    if [[ -n "$_nginx_resolved" ]]; then
        NGINX_BIN="$_nginx_resolved"
        _nginx_bin_dir="$(cd "$(dirname "$NGINX_BIN")" && pwd)"
    else
        _nginx_bin_dir="$(pwd)"
    fi
fi
NGINX_PREFIX="${NGINX_PREFIX:-$_nginx_bin_dir}"

BACK_SERVER="${BACK_SERVER:-$SCRIPT_DIR/back-server.py}"
BACK_CONF="$SCRIPT_DIR/test-back-server-hc.conf"
NGINX_CONF="$SCRIPT_DIR/test-nginx-hc.conf"
WAIT_SEC="${WAIT_SEC:-5}"
BACK_SERVER_QUIET="${BACK_SERVER_QUIET:-1}"
ERROR_LOG="${NGINX_PREFIX}/test-nginx-error.log"
BACK_SERVER_LOG="/tmp/test-back-server-hc.log"

NGINX_PID_FILE="${NGINX_PREFIX}/test-nginx.pid"
BACK_PID=""
NGINX_PID=""

pass_cnt=0
fail_cnt=0

cleanup() {
    echo ""
    echo "=== Cleanup ==="
    if [[ -n "$BACK_PID" ]] && kill -0 "$BACK_PID" 2>/dev/null; then
        kill "$BACK_PID" 2>/dev/null || true
        wait "$BACK_PID" 2>/dev/null || true
        echo "back-server stopped"
    fi
    if [[ -f "$NGINX_PID_FILE" ]]; then
        local pid
        pid=$(cat "$NGINX_PID_FILE" 2>/dev/null || true)
        if [[ -n "$pid" ]] && kill -0 "$pid" 2>/dev/null; then
            kill "$pid" 2>/dev/null || true
            wait "$pid" 2>/dev/null || true
            echo "nginx stopped (pid $pid)"
        fi
        rm -f "$NGINX_PID_FILE"
    elif [[ -n "$NGINX_PID" ]] && kill -0 "$NGINX_PID" 2>/dev/null; then
        kill "$NGINX_PID" 2>/dev/null || true
        wait "$NGINX_PID" 2>/dev/null || true
        echo "nginx stopped (pid $NGINX_PID)"
    fi
}
trap cleanup EXIT

log_ok()   { echo "[PASS] $1"; ((pass_cnt++)) || true; }
log_fail() { echo "[FAIL] $1"; ((fail_cnt++)) || true; }
log_info() { echo "[INFO] $1"; }

# Abort if nginx master or worker has crashed
check_nginx_alive() {
    local label="${1:-}"

    # Master process must still be running
    if [[ -z "$NGINX_PID" ]] || ! kill -0 "$NGINX_PID" 2>/dev/null; then
        echo ""
        echo "[ABORT] nginx master process is dead${label:+ after $label}"
        if [[ -f "$ERROR_LOG" ]]; then
            echo "----- last 40 lines of $ERROR_LOG -----"
            tail -40 "$ERROR_LOG" || true
        fi
        exit 2
    fi

    # Look for worker crash signatures in the error log
    if [[ -f "$ERROR_LOG" ]]; then
        if grep -E -q 'worker process [0-9]+ exited (on signal|with code)|segfault|SIGSEGV|SIGABRT|core dumped' "$ERROR_LOG" 2>/dev/null; then
            echo ""
            echo "[ABORT] nginx worker crash detected${label:+ after $label}"
            echo "----- matching log lines -----"
            grep -E 'worker process [0-9]+ exited (on signal|with code)|segfault|SIGSEGV|SIGABRT|core dumped' "$ERROR_LOG" || true
            echo "----- last 40 lines of $ERROR_LOG -----"
            tail -40 "$ERROR_LOG" || true
            exit 2
        fi
    fi
}

# ---------------------------------------------------------------------------
# Start backend
# ---------------------------------------------------------------------------
start_back_server() {
    log_info "Starting back-server.py with $BACK_CONF ..."
    if [[ ! -f "$BACK_SERVER" ]]; then
        echo "ERROR: back-server.py not found at $BACK_SERVER"
        exit 1
    fi
    if [[ ! -f "$BACK_CONF" ]]; then
        echo "ERROR: $BACK_CONF not found"
        exit 1
    fi
    # Truncate previous error log so crash detection starts clean
    : > "$ERROR_LOG"

    case "${BACK_SERVER_QUIET,,}" in
        1|true|yes|on)
            : > "$BACK_SERVER_LOG"
            log_info "back-server output suppressed (log: $BACK_SERVER_LOG)"
            python3 "$BACK_SERVER" "$BACK_CONF" >"$BACK_SERVER_LOG" 2>&1 &
            ;;
        *)
            python3 "$BACK_SERVER" "$BACK_CONF" &
            ;;
    esac
    BACK_PID=$!
    sleep 1
    if ! kill -0 "$BACK_PID" 2>/dev/null; then
        echo "ERROR: back-server failed to start"
        if [[ -f "$BACK_SERVER_LOG" ]]; then
            echo "--- back-server log ---"
            cat "$BACK_SERVER_LOG" || true
        fi
        exit 1
    fi
    log_info "back-server pid=$BACK_PID"
}

# ---------------------------------------------------------------------------
# Start nginx
# ---------------------------------------------------------------------------
start_nginx() {
    log_info "Starting nginx with $NGINX_CONF (prefix=$NGINX_PREFIX) ..."
    if [[ ! -f "$NGINX_CONF" ]]; then
        echo "ERROR: $NGINX_CONF not found"
        exit 1
    fi
    # -p: relative load_module / log paths from NGINX_PREFIX (dir of NGINX_BIN)
    # -e: set error log BEFORE config parse (overrides default PREFIX/logs/error.log).
    #     -g "error_log ..." is too late for that early open.
    # mkdir logs: fallback for nginx builds without -e
    mkdir -p "$NGINX_PREFIX/logs"
    : > "$ERROR_LOG"
    if ! "$NGINX_BIN" -t -e "$ERROR_LOG" -p "$NGINX_PREFIX" -c "$NGINX_CONF"             -g "daemon off;" 2>"${NGINX_PREFIX}/test-nginx-t.log"; then
        echo "ERROR: nginx -t failed:"
        cat "${NGINX_PREFIX}/test-nginx-t.log"
        exit 1
    fi
    "$NGINX_BIN" -e "$ERROR_LOG" -p "$NGINX_PREFIX" -c "$NGINX_CONF"             -g "daemon off;" &
    NGINX_PID=$!
    sleep 1
    if ! kill -0 "$NGINX_PID" 2>/dev/null; then
        echo "ERROR: nginx failed to start"
        cat "$ERROR_LOG" 2>/dev/null || true
        exit 1
    fi
    log_info "nginx pid=$NGINX_PID (also in $NGINX_PID_FILE)"
    check_nginx_alive "startup"
}

# ---------------------------------------------------------------------------
# HTTP helpers
# ---------------------------------------------------------------------------
# Expect peer UP -> curl returns 2xx and body contains marker (if given)
http_expect_up() {
    local name="$1"
    local path="$2"
    local marker="${3:-}"
    local code body

    check_nginx_alive "$name"

    code=$(curl -s -o /tmp/hc-http-body -w "%{http_code}" --max-time 3 "http://127.0.0.1:18080${path}" || echo "000")
    body=$(cat /tmp/hc-http-body 2>/dev/null || true)

    if [[ "$code" =~ ^2[0-9][0-9]$ ]]; then
        if [[ -n "$marker" && "$body" != *"$marker"* ]]; then
            log_fail "$name (expected UP, got code=$code but body missing marker '$marker')"
            echo "       body: $body"
            return
        fi
        log_ok "$name (UP, code=$code)"
    else
        log_fail "$name (expected UP, got code=$code)"
        echo "       body: $body"
    fi
}

# Expect peer DOWN -> nginx returns 502/503 (no live peers)
http_expect_down() {
    local name="$1"
    local path="$2"
    local code

    check_nginx_alive "$name"

    code=$(curl -s -o /dev/null -w "%{http_code}" --max-time 3 "http://127.0.0.1:18080${path}" || echo "000")

    if [[ "$code" == "502" || "$code" == "503" ]]; then
        log_ok "$name (DOWN, code=$code)"
    else
        log_fail "$name (expected DOWN/502, got code=$code)"
    fi
}

# ---------------------------------------------------------------------------
# gRPC helpers - assert peer state via /hc-report (proxy_pass is not gRPC)
# Report line example:
#   127.0.0.1:18131  upstream=u_g01  status=free  down=0  refs=...
# ---------------------------------------------------------------------------
peer_report_down() {
    local port="$1"
    local report line
    # HTTP SHM first, then STREAM SHM (nc :18081)
    report=$(curl -s --max-time 3 "http://127.0.0.1:18080/hc-report" 2>/dev/null || true)
    line=$(echo "$report" | grep -E ":${port}([[:space:]]|$)" || true)
    if [[ -z "$line" ]]; then
        report=$(nc -w 2 127.0.0.1 18081 2>/dev/null || true)
        line=$(echo "$report" | grep -E ":${port}([[:space:]]|$)" || true)
    fi
    if [[ -z "$line" ]]; then
        echo "missing"
        return
    fi
    # Multi-HC: fail-any — peer is down if ANY SHM object for this port is down.
    if echo "$line" | grep -qE 'down=1([^0-9]|$)'; then
        echo "1"
    elif echo "$line" | grep -qE 'down=0([^0-9]|$)'; then
        echo "0"
    else
        echo "unknown"
    fi
}

# Wait until peer appears in report (down is 0 or 1), or give up.
# Does NOT wait for a particular down value - avoids racing past probes.
peer_wait_present() {
    local port="$1"
    local tries="${2:-15}"
    local i down
    for ((i = 0; i < tries; i++)); do
        down=$(peer_report_down "$port")
        if [[ "$down" == "0" || "$down" == "1" ]]; then
            echo "$down"
            return
        fi
        sleep 0.1
    done
    echo "$down"
}

# Instant assert (after peer is present). Optional 3rd arg: max tries for presence only.
peer_expect_up() {
    local name="$1"
    local port="$2"
    local down

    check_nginx_alive "$name"
    down=$(peer_wait_present "$port")
    if [[ "$down" == "0" ]]; then
        log_ok "$name (UP, report down=0 port=$port)"
    else
        log_fail "$name (expected UP/down=0, got down=$down port=$port)"
    fi
}

peer_expect_down() {
    local name="$1"
    local port="$2"
    local down

    check_nginx_alive "$name"
    down=$(peer_wait_present "$port")
    if [[ "$down" == "1" ]]; then
        log_ok "$name (DOWN, report down=1 port=$port)"
    else
        log_fail "$name (expected DOWN/down=1, got down=$down port=$port)"
    fi
}

# ---------------------------------------------------------------------------
# Prometheus report helpers (GET /hc-metrics)
# ---------------------------------------------------------------------------
PROM_URL="http://127.0.0.1:18080/hc-metrics"
PROM_TEXT_URL="http://127.0.0.1:18080/hc-report-text"
TEXT_URL="http://127.0.0.1:18080/hc-report"

prom_http_code() {
    local url="${1:-$PROM_URL}"
    local method="${2:-GET}"
    curl -s -o /dev/null -w '%{http_code}' --max-time 3 -X "$method" "$url" 2>/dev/null || echo "000"
}

prom_content_type() {
    local url="${1:-$PROM_URL}"
    curl -s -D - -o /dev/null --max-time 3 "$url" 2>/dev/null \
        | tr -d '\r' \
        | grep -i '^Content-Type:' \
        | head -n1 \
        || true
}

prom_body() {
    local url="${1:-$PROM_URL}"
    curl -s --max-time 3 "$url" 2>/dev/null || true
}

# First series value whose line starts with metric{ and contains ALL
# following fixed strings (typically label fragments).
prom_val() {
    local body="$1"
    local metric="$2"
    shift 2
    local line
    line=$(echo "$body" | grep -E "^${metric}\\{" || true)
    local frag
    for frag in "$@"; do
        line=$(echo "$line" | grep -F "$frag" || true)
    done
    echo "$line" | head -n1 | awk '{print $NF}'
}

prom_has_type() {
    local body="$1"
    local metric="$2"
    local typ="$3"
    echo "$body" | grep -qE "^# TYPE ${metric} ${typ}$"
}

# Raw HEAD: curl -I/-X HEAD + Content-Length is unreliable (exit != 0,
# headers land in -o, code becomes "200000" via || echo 000).
prom_head_probe() {
    local url="${1:-$PROM_URL}"
    python3 - "$url" <<'PY'
import socket, sys
from urllib.parse import urlparse
u = urlparse(sys.argv[1])
host = u.hostname or "127.0.0.1"
port = u.port or 80
path = u.path or "/"
req = (
    f"HEAD {path} HTTP/1.1\r\n"
    f"Host: {host}\r\n"
    f"Connection: close\r\n"
    f"\r\n"
).encode()
s = socket.create_connection((host, port), 3)
s.settimeout(3)
s.sendall(req)
chunks = []
try:
    while True:
        b = s.recv(4096)
        if not b:
            break
        chunks.append(b)
except socket.timeout:
    pass
s.close()
data = b"".join(chunks)
if b"\r\n\r\n" in data:
    hdr, body = data.split(b"\r\n\r\n", 1)
else:
    hdr, body = data, b""
parts = hdr.split(None, 2)
status = parts[1].decode("ascii", "replace") if len(parts) >= 2 else "000"
print(f"{status} {len(body)}")
PY
}


# ---------------------------------------------------------------------------
# back-server control API (POST http://127.0.0.1:19999/set)
# ---------------------------------------------------------------------------
CONTROL_URL="http://127.0.0.1:19999"

backend_set() {
    local port="$1"
    local code="$2"
    local body="${3:-}"
    local payload
    if [[ -n "$body" ]]; then
        payload=$(printf '{"port":%s,"response_code":%s,"response_body":"%s"}' "$port" "$code" "$body")
    else
        payload=$(printf '{"port":%s,"response_code":%s}' "$port" "$code")
    fi
    if ! curl -s -S --max-time 2 -X POST -H "Content-Type: application/json" \
            -d "$payload" "$CONTROL_URL/set" >/tmp/hc-backend-set.json; then
        log_fail "backend_set port=$port code=$code (control API unreachable)"
        return 1
    fi
    if ! grep -q '"ok": true\|"ok":true' /tmp/hc-backend-set.json 2>/dev/null; then
        log_fail "backend_set port=$port code=$code (bad response: $(cat /tmp/hc-backend-set.json))"
        return 1
    fi
    return 0
}

# Poll report until down matches expect, or timeout (seconds).
wait_peer_state() {
    local port="$1"
    local expect="$2"
    local timeout="${3:-10}"
    local start now down
    start=$(date +%s)
    while true; do
        down=$(peer_report_down "$port")
        if [[ "$down" == "$expect" ]]; then
            echo "$down"
            return 0
        fi
        now=$(date +%s)
        if (( now - start >= timeout )); then
            echo "$down"
            return 1
        fi
        sleep 0.3
    done
}


# Extract a field=value from HTTP or STREAM SHM report line for a peer port.
# Usage: peer_report_field <port> <field> [http|stream]
# field examples: down, jitter|jit, interval|int
# Compact report uses short names (int=, jit=, f=, p=); accept both.
peer_report_field() {
    local port="$1"
    local field="$2"
    local which="${3:-http}"
    local report line aliases a val
    if [[ "$which" == "stream" ]]; then
        report=$(nc -w 2 127.0.0.1 18081 2>/dev/null || true)
    else
        report=$(curl -s --max-time 3 "http://127.0.0.1:18080/hc-report" 2>/dev/null || true)
    fi
    line=$(echo "$report" | grep -E ":${port}([[:space:]]|$)" | head -1 || true)
    if [[ -z "$line" ]]; then
        echo "missing"
        return
    fi
    case "$field" in
        interval) aliases="interval int" ;;
        jitter)   aliases="jitter jit" ;;
        fails)    aliases="fails f" ;;
        passes)   aliases="passes p" ;;
        *)        aliases="$field" ;;
    esac
    for a in $aliases; do
        val=$(echo "$line" | grep -oE "${a}=[0-9]+" | head -1 | cut -d= -f2 || true)
        if [[ -n "$val" ]]; then
            echo "$val"
            return
        fi
    done
    echo "unknown"
}

backend_get_count() {
    local port="$1"
    backend_get_counter "$port" request_count
}

backend_get_counter() {
    local port="$1"
    local field="${2:-request_count}"
    local json
    json=$(curl -s --max-time 2 "$CONTROL_URL/get?port=$port" 2>/dev/null || echo '{}')
    echo "$json" | grep -oE "\"${field}\":[[:space:]]*[0-9]+" | head -1 | grep -oE '[0-9]+$' || echo "0"
}

backend_reset_count() {
    local port="$1"
    curl -s -S --max-time 2 -X POST -H "Content-Type: application/json" \
        -d "{\"port\":$port,\"request_count\":0,\"accept_count\":0,\"handshake_count\":0}" \
        "$CONTROL_URL/set" >/dev/null || true
}

# ---------------------------------------------------------------------------
# STREAM helpers
# ---------------------------------------------------------------------------
stream_tcp_expect_up() {
    local name="$1"
    local port="$2"
    local marker="$3"
    local out

    check_nginx_alive "$name"

    out=$(echo "ping" | nc -w 2 127.0.0.1 "$port" 2>/dev/null || true)
    if [[ "$out" == *"$marker"* ]]; then
        log_ok "$name (UP, got expected response)"
    else
        log_fail "$name (expected UP, response missing marker '$marker')"
        echo "       response: '$out'"
    fi
}

stream_tcp_expect_down() {
    local name="$1"
    local port="$2"
    local marker="$3"
    local out

    check_nginx_alive "$name"

    out=$(echo "ping" | nc -w 2 127.0.0.1 "$port" 2>/dev/null || true)
    if [[ "$out" == *"$marker"* ]]; then
        log_fail "$name (expected DOWN, but got response with marker)"
        echo "       response: '$out'"
    else
        log_ok "$name (DOWN, no successful response)"
    fi
}

stream_udp_expect_up() {
    local name="$1"
    local port="$2"
    local marker="$3"
    local out

    check_nginx_alive "$name"

    out=$(echo "ping" | nc -u -w 2 127.0.0.1 "$port" 2>/dev/null || true)
    if [[ "$out" == *"$marker"* ]]; then
        log_ok "$name (UP, got expected UDP response)"
    else
        log_fail "$name (expected UP, UDP response missing marker '$marker')"
        echo "       response: '$out'"
    fi
}

stream_udp_expect_down() {
    local name="$1"
    local port="$2"
    local marker="$3"
    local out

    check_nginx_alive "$name"

    out=$(echo "ping" | nc -u -w 2 127.0.0.1 "$port" 2>/dev/null || true)
    if [[ "$out" == *"$marker"* ]]; then
        log_fail "$name (expected DOWN, but got UDP response with marker)"
        echo "       response: '$out'"
    else
        log_ok "$name (DOWN, no successful UDP response)"
    fi
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------
echo "=============================================="
echo " Health-check module scenario tests"
echo "=============================================="

start_back_server
start_nginx

# ---------------------------------------------------------------------------
# Param scenarios with their own timeline (mandatory / fails / passes)
# Config uses interval=1s; F01 fails=5; R01 passes=5 (wider mid window).
# Early assert must be FAST: do not poll for the expected down value
# (that races with the first successful probe clearing mandatory).
# ---------------------------------------------------------------------------
echo ""
echo "--- Param scenarios: early snapshot (mandatory, before probes) ---"
# Only wait for peers to show up in SHM, then assert once.
sleep 0.15
check_nginx_alive "param early"
peer_expect_down "M01 mandatory early (before first pass)" 18201
peer_expect_up   "M02 no mandatory early (starts up)"     18202
peer_expect_down "R01 mandatory+passes=5 early (still down)" 18222
# Wait until both SHM objects exist, otherwise OR sees only hc=0 (down=0).
for _i in 1 2 3 4 5 6 7 8 9 10; do
    _x05=$(curl -s --max-time 2 "http://127.0.0.1:18080/hc-report" 2>/dev/null || true)
    _n05=$(echo "$_x05" | grep -cE ':18155([[:space:]]|$)' || true)
    if [[ "$_n05" -ge 2 ]]; then
        break
    fi
    sleep 0.05
done
peer_expect_down "X05 mandatory on 2nd HC early" 18155

echo ""
echo "--- Param scenarios: mid snapshot (~1s, under fails/passes threshold) ---"
sleep 1.0
check_nginx_alive "param mid"
# fails=5: fewer than 5 failures so far -> still up
peer_expect_up   "F01 fails=5 mid (not yet down)" 18221
# passes=5: fewer than 5 successes so far -> still down
peer_expect_down "R01 passes=5 mid (not yet up)" 18222
peer_expect_down "X05 mandatory on 2nd HC mid" 18155

log_info "Waiting ${WAIT_SEC}s for remaining health checks to stabilize..."
sleep "$WAIT_SEC"
check_nginx_alive "initial wait"

echo ""
echo "--- Param scenarios: late snapshot (after stabilize) ---"
peer_expect_up   "M01 mandatory late (after passes)" 18201
peer_expect_up   "M02 no mandatory late"             18202
peer_expect_up   "X05 mandatory on 2nd HC late"      18155
peer_expect_down "F01 fails=5 late (down after 5 fails)" 18221
peer_expect_up   "R01 passes=5 late (up after 5 passes)" 18222

# port= : probe uses alternate port
http_expect_up   "P01 port= HC good (app+probe 200)" "/p01" "P01-APP-OK"
http_expect_down "P02 port= HC 503 (probe fail)"     "/p02"

# U01: uri=/health (route returns 200) -> UP
http_expect_up "U01 uri=/health" "/u01" "U01-URI-HEALTH-OK"

# U02: uri=/no-such (default 404, match status 200) -> DOWN
http_expect_down "U02 uri=/no-such" "/u02"

check_nginx_alive "param scenarios"

echo ""
echo "--- Dynamic fails/passes (control API) ---"

# D01: fails=3, start healthy -> flip to 503 -> must go DOWN
backend_set 18401 200 "D01-DYNAMIC-OK port=18401" || true
down=$(wait_peer_state 18401 0 12) || true
if [[ "$down" == "0" ]]; then
    log_ok "D01 setup UP before flip (down=0)"
else
    log_fail "D01 setup expected UP before flip, got down=$down"
fi
backend_set 18401 503 "D01-DYNAMIC-FAIL port=18401" || true
down=$(wait_peer_state 18401 1 12) || true
if [[ "$down" == "1" ]]; then
    log_ok "D01 after flip to 503 -> DOWN (fails=3)"
else
    log_fail "D01 after flip expected DOWN, got down=$down"
fi

# D02: mandatory + passes=3, start 503 -> flip to 200 -> must go UP
backend_set 18402 503 "D02-DYNAMIC-FAIL port=18402" || true
down=$(wait_peer_state 18402 1 12) || true
if [[ "$down" == "1" ]]; then
    log_ok "D02 setup DOWN before flip (down=1)"
else
    log_fail "D02 setup expected DOWN before flip, got down=$down"
fi
backend_set 18402 200 "D02-DYNAMIC-OK port=18402" || true
down=$(wait_peer_state 18402 0 12) || true
if [[ "$down" == "0" ]]; then
    log_ok "D02 after flip to 200 -> UP (passes=3)"
else
    log_fail "D02 after flip expected UP, got down=$down"
fi

check_nginx_alive "dynamic fails/passes"


echo ""
echo "--- Jitter / interval / multi-peer / closed / gRPC-3 ---"

# J01: HTTP jitter=500ms appears in report
j=$(peer_report_field 18501 jitter http)
if [[ "$j" == "500" ]]; then
    log_ok "J01 HTTP jitter in report (jitter=$j)"
else
    log_fail "J01 HTTP jitter expected 500, got '$j'"
fi

# J02: STREAM jitter=500ms
j=$(peer_report_field 19130 jitter stream)
if [[ "$j" == "500" ]]; then
    log_ok "J02 STREAM jitter in report (jitter=$j)"
else
    log_fail "J02 STREAM jitter expected 500, got '$j'"
fi

# I01/I02: interval values in report
iv1=$(peer_report_field 18511 interval http)
iv2=$(peer_report_field 18512 interval http)
if [[ "$iv1" == "1000" ]]; then
    log_ok "I01 HTTP interval in report (interval=$iv1)"
else
    log_fail "I01 HTTP interval expected 1000, got '$iv1'"
fi
if [[ "$iv2" == "2000" ]]; then
    log_ok "I02 HTTP interval in report (interval=$iv2)"
else
    log_fail "I02 HTTP interval expected 2000, got '$iv2'"
fi

# I01 vs I02 probe rate over ~5s window (HTTP)
backend_reset_count 18511
backend_reset_count 18512
sleep 5
c1=$(backend_get_count 18511)
c2=$(backend_get_count 18512)
if [[ "$c1" =~ ^[0-9]+$ && "$c2" =~ ^[0-9]+$ && "$c1" -gt "$c2" ]]; then
    log_ok "I01/I02 HTTP probe rate (count 1s=$c1 > 2s=$c2)"
else
    log_fail "I01/I02 HTTP probe rate expected count(1s) > count(2s), got $c1 vs $c2"
fi

# I03/I04 STREAM interval report + rate
iv3=$(peer_report_field 19131 interval stream)
iv4=$(peer_report_field 19132 interval stream)
if [[ "$iv3" == "1000" ]]; then
    log_ok "I03 STREAM interval in report (interval=$iv3)"
else
    log_fail "I03 STREAM interval expected 1000, got '$iv3'"
fi
if [[ "$iv4" == "2000" ]]; then
    log_ok "I04 STREAM interval in report (interval=$iv4)"
else
    log_fail "I04 STREAM interval expected 2000, got '$iv4'"
fi
backend_reset_count 19131
backend_reset_count 19132
sleep 5
c3=$(backend_get_count 19131)
c4=$(backend_get_count 19132)
if [[ "$c3" =~ ^[0-9]+$ && "$c4" =~ ^[0-9]+$ && "$c3" -gt "$c4" ]]; then
    log_ok "I03/I04 STREAM probe rate (count 1s=$c3 > 2s=$c4)"
else
    log_fail "I03/I04 STREAM probe rate expected count(1s) > count(2s), got $c3 vs $c4"
fi

# MP01: multi-peer HTTP - good peer UP, bad DOWN; client not fully 502
d_good=$(peer_report_down 18521)
d_bad=$(peer_report_down 18522)
code=$(curl -s -o /tmp/hc-mp01-body -w "%{http_code}" --max-time 3 "http://127.0.0.1:18080/mp01" || echo "000")
if [[ "$d_good" == "0" && "$d_bad" == "1" ]]; then
    log_ok "MP01 HTTP peers state (good down=0, bad down=1)"
else
    log_fail "MP01 HTTP peers state expected good=0 bad=1, got good=$d_good bad=$d_bad"
fi
if [[ "$code" =~ ^2[0-9][0-9]$ ]]; then
    log_ok "MP01 HTTP partial availability (client code=$code)"
else
    log_fail "MP01 HTTP partial availability expected 2xx, got code=$code"
fi

# MP02: multi-peer STREAM - good UP bad DOWN; nc still gets GOOD body
d_good=$(peer_report_down 19133)
d_bad=$(peer_report_down 19134)
out=$(echo "ping" | nc -w 2 127.0.0.1 19033 2>/dev/null || true)
if [[ "$d_good" == "0" && "$d_bad" == "1" ]]; then
    log_ok "MP02 STREAM peers state (good down=0, bad down=1)"
else
    log_fail "MP02 STREAM peers state expected good=0 bad=1, got good=$d_good bad=$d_bad"
fi
if [[ "$out" == *"MP02-PEER-GOOD"* ]]; then
    log_ok "MP02 STREAM partial availability (got GOOD body)"
else
    log_fail "MP02 STREAM partial availability missing GOOD body (got '$out')"
fi

# C01: HTTP closed port -> DOWN
peer_expect_down "C01 HTTP closed port" 18599
http_expect_down "C01 HTTP closed port client" "/c01"

# C02: STREAM closed port -> DOWN
peer_expect_down "C02 STREAM closed port" 19199
out=$(echo "ping" | nc -w 2 127.0.0.1 19099 2>/dev/null || true)
if [[ -z "$out" || "$out" != *"S01-TCP-OK"* ]]; then
    log_ok "C02 STREAM closed port client (no successful match body)"
else
    log_fail "C02 STREAM closed port client unexpectedly got: '$out'"
fi

# G05: gRPC SERVICE_UNKNOWN (3) -> DOWN
peer_expect_down "G05 grpc SERVICE_UNKNOWN" 18135

check_nginx_alive "jitter/interval/multi/closed/grpc3"

echo ""
echo "--- Pure TCP connect-only / timeout= / multi-HC ---"

# CO01: pure TCP no match, open port -> UP (success right after connect)
peer_expect_up "CO01 pure TCP connect-only open port" 19140
stream_tcp_expect_up "CO01 pure TCP client" 19040 "CO01-PURE-TCP-OK"

# CO02: pure TCP no match, closed port -> DOWN
peer_expect_down "CO02 pure TCP connect-only closed port" 19198
out=$(echo "ping" | nc -w 2 127.0.0.1 19041 2>/dev/null || true)
if [[ -z "$out" || "$out" != *"CO01-PURE-TCP-OK"* ]]; then
    log_ok "CO02 pure TCP closed port client (no response)"
else
    log_fail "CO02 pure TCP closed port client unexpectedly got: '$out'"
fi

# CO03: pure UDP no match, open port with reply -> UP
peer_expect_up "CO03 pure UDP open port" 19143

# CO04: pure UDP no match, closed port -> DOWN
peer_expect_down "CO04 pure UDP closed port" 19197

# T01: HTTP timeout=2s, healthy backend -> UP
http_expect_up "T01 HTTP timeout=2s" "/t01" "T01-TIMEOUT-OK"

# T02: STREAM pure TCP timeout=1s, open port -> UP
peer_expect_up "T02 STREAM timeout=1s pure TCP" 19140
stream_tcp_expect_up "T02 STREAM timeout=1s client" 19042 "CO01-PURE-TCP-OK"

# X01: two health_check on same upstream, both match 200 -> UP
http_expect_up "X01 multi-HC both live" "/x01" "X01-MULTI-HC-OK"
if grep -q 'already defined; ignoring subsequent' "$ERROR_LOG" 2>/dev/null; then
    log_fail "X01 unexpected 'ignoring subsequent' warning in error log"
else
    log_ok "X01 no ignore-subsequent warning"
fi
report=$(curl -s --max-time 3 "http://127.0.0.1:18080/hc-report" 2>/dev/null || true)
nlines=$(echo "$report" | grep -cE ':18151([[:space:]]|$)' || true)
if [[ "$nlines" -ge 2 ]]; then
    log_ok "X01 report has $nlines SHM objects for :18151"
else
    log_fail "X01 expected >=2 report lines for :18151, got $nlines"
fi

# X02: second check uri=/fail returns 503 -> fail-any DOWN
http_expect_down "X02 multi-HC fail-any" "/x02"

# X03: two health_check in one location, both pass -> UP
http_expect_up "X03 two HC in one location" "/x03" "X03-SAME-LOC-OK"

# X04: two STREAM health_check in one server, connect-only -> UP
peer_expect_up "X04 STREAM multi-HC connect-only" 19140
stream_tcp_expect_up "X04 STREAM multi-HC client" 19045 "CO01-PURE-TCP-OK"

# X06: two intervals visible in report
report=$(curl -s --max-time 3 "http://127.0.0.1:18080/hc-report" 2>/dev/null || true)
x06=$(echo "$report" | grep -E ':18156([[:space:]]|$)' || true)
if echo "$x06" | grep -q 'hc=0' && echo "$x06" | grep -q 'hc=1' \
   && echo "$x06" | grep -q 'int=1000' && echo "$x06" | grep -q 'int=3000'; then
    log_ok "X06 report has hc=0/1 and int=1000/3000"
else
    log_fail "X06 expected hc=0/1 and int=1000/3000 in report"
    echo "       lines: $x06"
fi
http_expect_up "X06 different interval client" "/x06" "X06-INT-OK"

# X07: HTTP + gRPC on one upstream
http_expect_up "X07 HTTP+gRPC client" "/x07" "X01-MULTI-HC-OK"
x07=$(echo "$(curl -s --max-time 3 http://127.0.0.1:18080/hc-report 2>/dev/null || true)" \
      | grep -E ':18151([[:space:]]|$)' | grep 'u_x07' || true)
if echo "$x07" | grep -q 'hc=0' && echo "$x07" | grep -q 'hc=1'; then
    log_ok "X07 two SHM objects on u_x07"
else
    # name in report is up=u_x07
    x07=$(curl -s --max-time 3 "http://127.0.0.1:18080/hc-report" 2>/dev/null || true)
    n07=$(echo "$x07" | grep -cE 'up=u_x07' || true)
    if [[ "$n07" -ge 2 ]]; then
        log_ok "X07 two SHM objects on u_x07 (n=$n07)"
    else
        log_fail "X07 expected >=2 report lines for u_x07, got $n07"
    fi
fi

# X09: STREAM fail-any (closed probe port)
stream_tcp_expect_down "X09 STREAM fail-any client" 19046 "X09-STREAM-OK"

# X10: duplicate identical health_check rejected by nginx -t
X10_CONF="$SCRIPT_DIR/test-nginx-hc-x10-dup.conf"
X10_LOG="${NGINX_PREFIX}/test-nginx-x10-t.log"
if "$NGINX_BIN" -t -e "${NGINX_PREFIX}/test-nginx-x10-error.log" -p "$NGINX_PREFIX" \
        -c "$X10_CONF" -g "daemon off;" >"$X10_LOG" 2>&1; then
    log_fail "X10 nginx -t unexpectedly succeeded on duplicate health_check"
else
    if grep -q 'duplicate "health_check"' "$X10_LOG" \
       || grep -q 'duplicate "health_check"' "${NGINX_PREFIX}/test-nginx-x10-error.log" 2>/dev/null; then
        log_ok "X10 duplicate health_check rejected"
    else
        log_fail "X10 nginx -t failed but without duplicate health_check message"
        echo "       --- $X10_LOG ---"
        cat "$X10_LOG" 2>/dev/null | tail -20 || true
    fi
fi

check_nginx_alive "connect-only/timeout/multi-HC"

echo ""
echo "--- HTTP scenarios (curl -> :18080) ---"

# H01: status exact 200 -> UP
http_expect_up "H01 status exact 200" "/h01" "H01-STATUS-OK"

# H02: status 503 while match expects 200 -> DOWN
http_expect_down "H02 status 503 vs match 200" "/h02"

# H03: status 201 in range 200-299 -> UP
http_expect_up "H03 status range 200-299 (201)" "/h03" "H03-STATUS-RANGE"

# H04: status negation !500-599 with backend 200 -> UP
http_expect_up "H04 status !500-599 (200)" "/h04" "H04-STATUS-NEGATION-OK"

# H05: status negation !500-599 with backend 503 -> DOWN
http_expect_down "H05 status !500-599 (503)" "/h05"

# H06: header = good-value -> UP
http_expect_up "H06 header = good-value" "/h06" "H06-HEADER-EQ-OK"

# H07: header = good-value fails (bad value) -> DOWN
http_expect_down "H07 header = mismatch" "/h07"

# H08: header != bad-value -> UP
http_expect_up "H08 header != bad-value" "/h08" "H08-HEADER-NE-OK"

# H09: header ~ good -> UP
http_expect_up "H09 header ~ good" "/h09" "H09-HEADER-LK-OK"

# H10: header ~ good fails -> DOWN
http_expect_down "H10 header ~ good fails" "/h10"

# H11: header !~ error|fail -> UP
http_expect_up "H11 header !~ error|fail" "/h11" "H11-HEADER-NL-OK"

# H12: header present -> UP
http_expect_up "H12 header present" "/h12" "H12-HEADER-PRESENT-OK"

# H31: required header present but missing in response -> DOWN
http_expect_down "H31 header present missing" "/h31"

# H32-H35: = / != / ~ / !~ with header absent -> DOWN (Plus-compatible)
http_expect_down "H32 header = missing" "/h32"
http_expect_down "H33 header != missing" "/h33"
http_expect_down "H34 header ~ missing" "/h34"
http_expect_down "H35 header !~ missing" "/h35"

# H36-H40: = / != are case-sensitive (strcmp)
http_expect_down "H36 header = case" "/h36"
http_expect_up   "H37 header != case" "/h37" "H37-HEADER-NE-CASE"
http_expect_down "H38 header name case" "/h38"
http_expect_down "H39 body = case" "/h39"
http_expect_up   "H40 body != case" "/h40" "h40-body-ne-case"

# H13: header absent -> UP
http_expect_up "H13 header absent" "/h13" "H13-HEADER-ABSENT-OK"

# H14: body exact equal -> UP
http_expect_up "H14 body =" "/h14" "exact-body-marker"

# H15: body exact equal fails -> DOWN
http_expect_down "H15 body = fails" "/h15"

# H16: body != forbidden -> UP
http_expect_up "H16 body !=" "/h16" "H16-BODY-NE-OK"

# H17: body ~ HEALTHY-MARKER -> UP
http_expect_up "H17 body ~ HEALTHY-MARKER" "/h17" "HEALTHY-MARKER"

# H18: body ~ fails -> DOWN
http_expect_down "H18 body ~ fails" "/h18"

# H19: body !~ ERROR|FAIL -> UP
http_expect_up "H19 body !~ ERROR|FAIL" "/h19" "H19-BODY-NL-OK"

# H20: status + header -> UP
http_expect_up "H20 status+header" "/h20" "H20-STATUS-HEADER-OK"

# H21: status + body -> UP
http_expect_up "H21 status+body" "/h21" "HEALTHY-MARKER"

# H22: header + body -> UP
http_expect_up "H22 header+body" "/h22" "HEALTHY-MARKER"

# H23: full combined status+header+body -> UP
http_expect_up "H23 combined all" "/h23" "HEALTHY-MARKER"

# H24: combined, body fails -> DOWN
http_expect_down "H24 combined body fails" "/h24"

# H25: no match, status 200 -> UP (default 2xx/3xx)
http_expect_up "H25 no match status 200" "/h25" "H25-NO-MATCH-OK"

# H26: no match, status 404 -> DOWN
http_expect_down "H26 no match status 404" "/h26"

# H27: status 201 in range 200-299 -> UP
http_expect_up "H27 status 201 in range 200-299" "/h27" "H27-STATUS-RANGE"

# H28: status 301 with match status 200 -> DOWN
http_expect_down "H28 status 301 vs match 200" "/h28"

# H29: HTTPS status 200 (mirrors H01) -> UP
http_expect_up "H29 HTTPS status 200" "/h29" "H29-HTTPS-STATUS-200"

# H30: HTTPS header exact match (mirrors H06) -> UP
http_expect_up "H30 HTTPS header =" "/h30" "H30-HTTPS-HEADER-EQ-OK"

check_nginx_alive "HTTP scenarios"

echo ""
echo "--- keepalive_time scenarios ---"

http_expect_up "K01 no keepalive client" "/k01" "K01-NO-KA"
http_expect_up "K03 HTTP keepalive client" "/k03" "K03-HTTP-KA"
http_expect_up "K04 HTTPS keepalive client" "/k04" "K04-HTTPS-KA"
http_expect_up "K05 server close client" "/k05" "K05-SRV-CLOSE"

backend_reset_count 18601
backend_reset_count 18603
backend_reset_count 18604
backend_reset_count 18605
sleep 4
k01_req=$(backend_get_counter 18601 request_count)
k01_acc=$(backend_get_counter 18601 accept_count)
k03_req=$(backend_get_counter 18603 request_count)
k03_acc=$(backend_get_counter 18603 accept_count)
k04_req=$(backend_get_counter 18604 request_count)
k04_hs=$(backend_get_counter 18604 handshake_count)
k04_acc=$(backend_get_counter 18604 accept_count)
k05_req=$(backend_get_counter 18605 request_count)
k05_acc=$(backend_get_counter 18605 accept_count)

if [[ "$k01_req" =~ ^[0-9]+$ && "$k01_acc" =~ ^[0-9]+$ \
      && "$k01_req" -ge 3 && "$k01_acc" -ge 3 \
      && "$k01_acc" -ge $((k01_req - 1)) ]]; then
    log_ok "K01 no keepalive_time (accept=$k01_acc request=$k01_req)"
else
    log_fail "K01 expected accept≈request>=3, got accept=$k01_acc request=$k01_req"
fi

if [[ "$k03_req" =~ ^[0-9]+$ && "$k03_acc" =~ ^[0-9]+$ \
      && "$k03_req" -ge 3 && "$k03_acc" -le 2 && "$k03_acc" -lt "$k03_req" ]]; then
    log_ok "K03 HTTP reuse (accept=$k03_acc request=$k03_req)"
else
    log_fail "K03 expected accept<=2 < request>=3, got accept=$k03_acc request=$k03_req"
fi

if [[ "$k04_req" =~ ^[0-9]+$ && "$k04_hs" =~ ^[0-9]+$ \
      && "$k04_req" -ge 3 && "$k04_hs" -le 2 && "$k04_hs" -lt "$k04_req" ]]; then
    log_ok "K04 HTTPS reuse (handshake=$k04_hs accept=$k04_acc request=$k04_req)"
else
    log_fail "K04 expected handshake<=2 < request>=3, got handshake=$k04_hs accept=$k04_acc request=$k04_req"
fi

if [[ "$k05_req" =~ ^[0-9]+$ && "$k05_acc" =~ ^[0-9]+$ \
      && "$k05_req" -ge 3 && "$k05_acc" -ge 3 \
      && "$k05_acc" -ge $((k05_req - 1)) ]]; then
    log_ok "K05 backend Connection: close (accept=$k05_acc request=$k05_req)"
else
    log_fail "K05 expected accept≈request>=3, got accept=$k05_acc request=$k05_req"
fi

peer_expect_up "K01 peer UP" 18601
peer_expect_up "K03 peer UP" 18603
peer_expect_up "K04 peer UP" 18604
peer_expect_up "K05 peer UP" 18605

# Do not reset: parked keepalive fds would make accept=0 after reset.
x08_req=$(backend_get_counter 18157 request_count)
x08_acc=$(backend_get_counter 18157 accept_count)
if [[ "$x08_req" =~ ^[0-9]+$ && "$x08_acc" =~ ^[0-9]+$ \
      && "$x08_req" -ge 4 && "$x08_acc" -ge 2 \
      && "$((x08_acc * 5))" -lt "$x08_req" ]]; then
    log_ok "X08 two uri keepalive not shared (accept=$x08_acc request=$x08_req)"
else
    log_fail "X08 expected accept>=2 and accept*5 < request>=4, got accept=$x08_acc request=$x08_req"
fi
http_expect_up "X08 two uri keepalive client" "/x08" "X08-KA-OK"

check_nginx_alive "keepalive_time scenarios"

echo ""
echo "--- gRPC scenarios (peer state via /hc-report) ---"

# G01: grpc SERVING(1) -> UP
peer_expect_up "G01 grpc SERVING" 18131

# G02: grpc NOT_SERVING(0) -> DOWN
peer_expect_down "G02 grpc NOT_SERVING" 18132

# G03: grpc UNKNOWN(2) -> DOWN
peer_expect_down "G03 grpc UNKNOWN" 18133

# G04: grpcs SERVING(1) -> UP
peer_expect_up "G04 grpcs SERVING" 18134

check_nginx_alive "gRPC scenarios"

echo ""
echo "--- STREAM scenarios (nc) ---"

# S01: TCP exact expect -> UP
stream_tcp_expect_up "S01 TCP exact" 19001 "S01-TCP-OK"

# S02: TCP wrong expect -> DOWN
stream_tcp_expect_down "S02 TCP wrong exact" 19002 "S02-TCP-FAIL"

# S03: TCP regex -> UP
stream_tcp_expect_up "S03 TCP regex" 19003 "S03-TCP-REGEX"

# S04: TCP regex fail -> DOWN
stream_tcp_expect_down "S04 TCP regex fail" 19004 "S04-TCP-REGEX-FAIL"

# S05: TCP != -> UP
stream_tcp_expect_up "S05 TCP !=" 19005 "S05-TCP-NE"

# S06: TCP !~ -> UP
stream_tcp_expect_up "S06 TCP !~" 19006 "S06-TCP-NL"

# S07: TLS regex -> UP
stream_tcp_expect_up "S07 TLS regex" 19007 "S07-TLS-OK"

# S08: TLS wrong expect -> DOWN
stream_tcp_expect_down "S08 TLS wrong" 19008 "S08-TLS-FAIL"

# S09: UDP regex -> UP
stream_udp_expect_up "S09 UDP regex" 19009 "S09-UDP-OK"

# S10: UDP wrong expect -> DOWN
stream_udp_expect_down "S10 UDP wrong" 19010 "S10-UDP-FAIL"

# S11: TCP multiple expects -> UP
stream_tcp_expect_up "S11 TCP multi expect" 19011 "S11-TCP-MULTI"

# S12: TCP short send -> UP
stream_tcp_expect_up "S12 TCP short send" 19012 "S12-TCP-EMPTY-SEND"

# S13: TLS regex -> UP
stream_tcp_expect_up "S13 TLS regex" 19013 "S13-TLS-REGEX"

# S14: TCP case-insensitive regex -> UP
stream_tcp_expect_up "S14 TCP case regex" 19014 "S14-TCP-CASE"

# S15: UDP regex -> UP
stream_udp_expect_up "S15 UDP regex" 19015 "S15-UDP-REGEX"

# S16: TCP partial match -> UP
stream_tcp_expect_up "S16 TCP partial" 19016 "S16-TCP-PARTIAL"

# S17: TLS != -> UP
stream_tcp_expect_up "S17 TLS !=" 19017 "S17-TLS-NE"

# S18: TCP long body -> UP
stream_tcp_expect_up "S18 TCP long body" 19018 "longer body content"

# S19: UDP exact -> UP
stream_udp_expect_up "S19 UDP exact" 19019 "S19-UDP-EXACT"

# S20: TCP !~ negation -> UP
stream_tcp_expect_up "S20 TCP !~ negation" 19020 "S20-TCP-NEGATION"

# S21: TLS combined expects -> UP
stream_tcp_expect_up "S21 TLS combined" 19021 "S21-TLS-COMBINED"

# S22: TCP basic regex -> UP
stream_tcp_expect_up "S22 TCP basic" 19022 "S22-TCP-BASIC"

# S23-S24: stream expect = / != are case-sensitive (strcmp)
stream_tcp_expect_down "S23 TCP expect = case" 19023 "s23-tcp-eq-case"
stream_tcp_expect_up   "S24 TCP expect != case" 19024 "s24-tcp-ne-case"

# S25-S26: TCP match without send (server speaks first)
stream_tcp_expect_up   "S25 TCP expect-first" 19025 "S25-TCP-EXPECT-FIRST"
stream_tcp_expect_down "S26 TCP expect-first miss" 19026 "THIS-IS-NOT-THE-BANNER"

check_nginx_alive "STREAM scenarios"

echo ""
echo "--- Prometheus report (P01-P11) ---"

# P01: HTTP protocol
p01_get=$(prom_http_code "$PROM_URL" GET)
p01_ct=$(prom_content_type "$PROM_URL")
p01_head_probe=$(prom_head_probe "$PROM_URL" 2>/dev/null || echo "000 0")
p01_head=${p01_head_probe%% *}
p01_head_len=${p01_head_probe##* }
p01_post=$(prom_http_code "$PROM_URL" POST)
if [[ "$p01_get" == "200" ]] \
   && echo "$p01_ct" | grep -qi 'text/plain' \
   && echo "$p01_ct" | grep -q 'version=0.0.4'; then
    log_ok "P01 GET /hc-metrics 200 + Content-Type version=0.0.4"
else
    log_fail "P01 GET expected 200 + version=0.0.4, got code=$p01_get ct='$p01_ct'"
fi
if [[ "$p01_head" == "200" && "${p01_head_len:-0}" == "0" ]]; then
    log_ok "P01 HEAD /hc-metrics 200 empty body"
else
    log_fail "P01 HEAD expected 200 empty body, got code=$p01_head len=$p01_head_len"
fi
if [[ "$p01_post" == "405" ]]; then
    log_ok "P01 POST /hc-metrics 405"
else
    log_fail "P01 POST expected 405, got $p01_post"
fi

# P02: default text vs explicit text vs prometheus
P02_TEXT_FILE="${NGINX_PREFIX}/hc-report-http-text.log"
P02_PROM_FILE="${NGINX_PREFIX}/hc-report-http-prometheus.log"
curl -s --max-time 3 "$TEXT_URL" >"$P02_TEXT_FILE" 2>/dev/null || true
curl -s --max-time 3 "$PROM_TEXT_URL" >"${NGINX_PREFIX}/hc-report-http-text-explicit.log" 2>/dev/null || true
curl -s --max-time 3 "$PROM_URL" >"$P02_PROM_FILE" 2>/dev/null || true
p02_def=$(cat "$P02_TEXT_FILE" 2>/dev/null || true)
p02_txt=$(cat "${NGINX_PREFIX}/hc-report-http-text-explicit.log" 2>/dev/null || true)
p02_prom=$(cat "$P02_PROM_FILE" 2>/dev/null || true)
if grep -q 'healthcheck shm "' "$P02_TEXT_FILE" && grep -q 'peers:' "$P02_TEXT_FILE"; then
    log_ok "P02 /hc-report is text"
else
    log_fail "P02 /hc-report missing text markers"
fi
if grep -q 'healthcheck shm "' "${NGINX_PREFIX}/hc-report-http-text-explicit.log" \
   && grep -q 'peers:' "${NGINX_PREFIX}/hc-report-http-text-explicit.log"; then
    log_ok "P02 /hc-report-text is text"
else
    log_fail "P02 /hc-report-text missing text markers"
fi
if ! grep -qE '^healthcheck shm' "$P02_PROM_FILE" \
   && grep -qF '# TYPE nginx_healthcheck_peers gauge' "$P02_PROM_FILE" \
   && grep -qF '# TYPE nginx_healthcheck_peer_down gauge' "$P02_PROM_FILE"; then
    log_ok "P02 /hc-metrics is prometheus"
else
    log_fail "P02 /hc-metrics is not prometheus exposition"
fi

# P03: parity with text on u_x06 :18156 hc=0
p03_text=$(echo "$p02_def" | grep -E ':18156([[:space:]]|$)' | grep 'up=u_x06' | grep 'hc=0' | head -n1 || true)
p03_tdown=$(echo "$p03_text" | grep -oE 'down=[01]' | head -n1 | cut -d= -f2 || true)
p03_tint=$(echo "$p03_text" | grep -oE 'int=[0-9]+' | head -n1 | cut -d= -f2 || true)
if echo "$p03_text" | grep -q 'checking('; then
    p03_tchk=1
    p03_tpid=$(echo "$p03_text" | grep -oE 'checking\([0-9]+\)' | grep -oE '[0-9]+' | head -n1 || echo 0)
else
    p03_tchk=0
    p03_tpid=0
fi
p03_pdown=$(prom_val "$p02_prom" nginx_healthcheck_peer_down \
            'upstream="u_x06"' 'peer="127.0.0.1:18156"' 'hc_id="0"')
p03_pint=$(prom_val "$p02_prom" nginx_healthcheck_peer_interval_milliseconds \
           'upstream="u_x06"' 'peer="127.0.0.1:18156"' 'hc_id="0"')
p03_pchk=$(prom_val "$p02_prom" nginx_healthcheck_peer_checking \
           'upstream="u_x06"' 'peer="127.0.0.1:18156"' 'hc_id="0"')
p03_ppid=$(prom_val "$p02_prom" nginx_healthcheck_peer_owner_pid \
           'upstream="u_x06"' 'peer="127.0.0.1:18156"' 'hc_id="0"')
p03_n=$(echo "$p02_def" | grep -oE 'peers=[0-9]+' | head -n1 | cut -d= -f2 || true)
p03_pn=$(prom_val "$p02_prom" nginx_healthcheck_peers)
if [[ -n "$p03_text" && "$p03_pdown" == "$p03_tdown" && "$p03_pint" == "$p03_tint" \
   && "$p03_pchk" == "$p03_tchk" && "$p03_ppid" == "$p03_tpid" \
   && -n "$p03_n" && "$p03_pn" == "$p03_n" ]]; then
    log_ok "P03 text/prom parity u_x06:18156 hc=0 (down=$p03_tdown int=$p03_tint chk=$p03_tchk peers=$p03_n)"
else
    log_fail "P03 parity mismatch text='$p03_text' pdown=$p03_pdown/$p03_tdown pint=$p03_pint/$p03_tint pchk=$p03_pchk/$p03_tchk ppid=$p03_ppid/$p03_tpid peers=$p03_pn/$p03_n"
fi

# P12: text last-probe RT on a peer that has finished checks
p12_trt=$(echo "$p03_text" | grep -oE 'rt=[0-9]+' | head -n1 | cut -d= -f2 || true)
if [[ "$p12_trt" =~ ^[0-9]+$ ]]; then
    log_ok "P12 text rt=$p12_trt on u_x06:18156 hc=0"
else
    log_fail "P12 expected numeric rt= on text line, got '$p03_text'"
fi

# P13: prom RT matches text
p13_prt=$(prom_val "$p02_prom" nginx_healthcheck_peer_rt_milliseconds \
          'upstream="u_x06"' 'peer="127.0.0.1:18156"' 'hc_id="0"')
if prom_has_type "$p02_prom" nginx_healthcheck_peer_rt_milliseconds gauge \
   && [[ "$p13_prt" == "$p12_trt" && -n "$p12_trt" ]]; then
    log_ok "P13 prom rt_milliseconds=$p13_prt matches text"
else
    log_fail "P13 rt mismatch prom=$p13_prt text=$p12_trt"
fi

# P04: multi-HC hc_id on :18151 (X01 / u_x01)
p04_0=$(prom_val "$p02_prom" nginx_healthcheck_peer_down 'peer="127.0.0.1:18151"' 'hc_id="0"')
p04_1=$(prom_val "$p02_prom" nginx_healthcheck_peer_down 'peer="127.0.0.1:18151"' 'hc_id="1"')
p04_n=$(echo "$p02_prom" | grep -E '^nginx_healthcheck_peer_down\{' | grep -F 'peer="127.0.0.1:18151"' | grep -c 'hc_id=' || true)
if [[ -n "$p04_0" && -n "$p04_1" && "$p04_n" -ge 2 ]]; then
    log_ok "P04 peer_down has hc_id=0 and hc_id=1 for :18151 (n=$p04_n)"
else
    log_fail "P04 expected two hc_id series for :18151, got n=$p04_n v0=$p04_0 v1=$p04_1"
fi

# P05: zone header metrics
p05_ok=1
for m in nginx_healthcheck_shm_size_bytes nginx_healthcheck_shm_used_bytes \
         nginx_healthcheck_shm_free_bytes nginx_healthcheck_peers \
         nginx_healthcheck_peers_capacity nginx_healthcheck_hash_buckets \
         nginx_healthcheck_generation nginx_healthcheck_shm_generation \
         nginx_healthcheck_workers; do
    if ! grep -qF "${m}{" "$P02_PROM_FILE"; then
        p05_ok=0
        log_fail "P05 missing metric $m"
    fi
done
p05_sz=$(prom_val "$p02_prom" nginx_healthcheck_shm_size_bytes)
if [[ "$p05_ok" == "1" && "$p05_sz" =~ ^[0-9]+$ && "$p05_sz" -gt 0 ]]; then
    log_ok "P05 zone header metrics present (size_bytes=$p05_sz)"
elif [[ "$p05_ok" == "1" ]]; then
    log_fail "P05 size_bytes not a positive integer: '$p05_sz'"
fi

# P06: worker metrics
if prom_has_type "$p02_prom" nginx_healthcheck_worker_checks_total counter \
   && prom_has_type "$p02_prom" nginx_healthcheck_worker_walks_total counter \
   && prom_has_type "$p02_prom" nginx_healthcheck_worker_probing gauge \
   && prom_has_type "$p02_prom" nginx_healthcheck_worker_reconciling gauge; then
    log_ok "P06 worker TYPE lines (counter/gauge)"
else
    log_fail "P06 missing worker TYPE lines"
fi
p06_c=$(prom_val "$p02_prom" nginx_healthcheck_worker_checks_total 'worker="0"')
p06_w=$(prom_val "$p02_prom" nginx_healthcheck_worker_walks_total 'worker="0"')
p06_p=$(prom_val "$p02_prom" nginx_healthcheck_worker_pid 'worker="0"')
if [[ "$p06_c" =~ ^[0-9]+$ && "$p06_w" =~ ^[0-9]+$ && "$p06_p" =~ ^[0-9]+$ ]]; then
    log_ok "P06 worker 0 checks=$p06_c walks=$p06_w pid=$p06_p"
else
    log_fail "P06 worker 0 values not numeric c=$p06_c w=$p06_w pid=$p06_p"
fi

# P07: truncation gauges present and zero in this fixture
p07_t=$(prom_val "$p02_prom" nginx_healthcheck_report_truncated)
p07_o=$(prom_val "$p02_prom" nginx_healthcheck_report_peers_omitted)
if [[ "$p07_t" == "0" && "$p07_o" == "0" ]]; then
    log_ok "P07 report_truncated=0 peers_omitted=0"
else
    log_fail "P07 expected truncated=0 omitted=0, got t=$p07_t o=$p07_o"
fi

# P08: STREAM prometheus on :18082
p08=$(nc -w 2 127.0.0.1 18082 2>/dev/null || true)
if echo "$p08" | grep -q '# TYPE nginx_healthcheck_peer_down gauge' \
   && ! echo "$p08" | grep -q '^HTTP/' \
   && echo "$p08" | grep -q 'zone='; then
    log_ok "P08 STREAM :18082 prometheus body"
else
    log_fail "P08 STREAM :18082 is not prometheus"
fi

# P09: nginx -t rejects bad format / extra args
P09_CONF="$SCRIPT_DIR/test-nginx-hc-p09-bad-fmt.conf"
P09_LOG="${NGINX_PREFIX}/test-nginx-p09-t.log"
if "$NGINX_BIN" -t -e "${NGINX_PREFIX}/test-nginx-p09-error.log" -p "$NGINX_PREFIX" \
        -c "$P09_CONF" -g "daemon off;" >"$P09_LOG" 2>&1; then
    log_fail "P09 nginx -t unexpectedly succeeded on health_check_report json"
else
    if grep -q 'must be text or prometheus' "$P09_LOG" \
       || grep -q 'must be text or prometheus' "${NGINX_PREFIX}/test-nginx-p09-error.log" 2>/dev/null; then
        log_ok "P09 unknown format rejected"
    else
        log_fail "P09 nginx -t failed without format error"
        echo "       --- $P09_LOG ---"
        cat "$P09_LOG" 2>/dev/null | tail -20 || true
    fi
fi
P09B_CONF="$SCRIPT_DIR/test-nginx-hc-p09-two-args.conf"
P09B_LOG="${NGINX_PREFIX}/test-nginx-p09b-t.log"
if "$NGINX_BIN" -t -e "${NGINX_PREFIX}/test-nginx-p09b-error.log" -p "$NGINX_PREFIX" \
        -c "$P09B_CONF" -g "daemon off;" >"$P09B_LOG" 2>&1; then
    log_fail "P09b nginx -t unexpectedly succeeded on two format args"
else
    if grep -qiE 'invalid number of arguments|must be text or prometheus' "$P09B_LOG" \
       || grep -qiE 'invalid number of arguments|must be text or prometheus' \
            "${NGINX_PREFIX}/test-nginx-p09b-error.log" 2>/dev/null; then
        log_ok "P09b extra argument rejected"
    else
        log_fail "P09b nginx -t failed without argument error"
        echo "       --- $P09B_LOG ---"
        cat "$P09B_LOG" 2>/dev/null | tail -20 || true
    fi
fi

# P10: two locations on one server stay distinct
P10_TEXT="${NGINX_PREFIX}/hc-report-p10-text.log"
P10_PROM="${NGINX_PREFIX}/hc-report-p10-prometheus.log"
curl -s --max-time 3 "$TEXT_URL" >"$P10_TEXT" 2>/dev/null || true
curl -s --max-time 3 "$PROM_URL" >"$P10_PROM" 2>/dev/null || true
if grep -qE '^healthcheck shm' "$P10_TEXT" \
   && ! grep -qF '# TYPE nginx_healthcheck_peers gauge' "$P10_TEXT" \
   && grep -qF '# TYPE nginx_healthcheck_peers gauge' "$P10_PROM" \
   && ! grep -qE '^healthcheck shm' "$P10_PROM"; then
    log_ok "P10 /hc-report and /hc-metrics stay distinct"
else
    log_fail "P10 locations clobbered each other"
fi

# P11: no SHM zone -> HTTP 404 for both formats
P11_CONF="$SCRIPT_DIR/test-nginx-hc-p11-nozone.conf"
P11_PID_FILE="${NGINX_PREFIX}/test-nginx-p11.pid"
P11_ERR="${NGINX_PREFIX}/test-nginx-p11-error.log"
: > "$P11_ERR"
if "$NGINX_BIN" -e "$P11_ERR" -p "$NGINX_PREFIX" -c "$P11_CONF" \
        >/dev/null 2>&1; then
    sleep 0.3
    p11_p=$(curl -s -o /dev/null -w '%{http_code}' --max-time 3 \
            "http://127.0.0.1:18083/hc-metrics" 2>/dev/null || echo "000")
    p11_t=$(curl -s -o /dev/null -w '%{http_code}' --max-time 3 \
            "http://127.0.0.1:18083/hc-report" 2>/dev/null || echo "000")
    if [[ "$p11_p" == "404" && "$p11_t" == "404" ]]; then
        log_ok "P11 no-zone Prom/text both 404"
    else
        log_fail "P11 expected 404/404, got prom=$p11_p text=$p11_t"
    fi
    if [[ -f "$P11_PID_FILE" ]]; then
        p11_pid=$(cat "$P11_PID_FILE" 2>/dev/null || true)
        if [[ -n "$p11_pid" ]]; then
            kill "$p11_pid" 2>/dev/null || true
            wait "$p11_pid" 2>/dev/null || true
        fi
        rm -f "$P11_PID_FILE"
    fi
else
    log_fail "P11 failed to start no-zone nginx"
    tail -20 "$P11_ERR" 2>/dev/null || true
fi

check_nginx_alive "prometheus report"

HC_REPORT_HTTP_TEXT="${NGINX_PREFIX}/hc-report-http-text.log"
HC_REPORT_HTTP_PROM="${NGINX_PREFIX}/hc-report-http-prometheus.log"
HC_REPORT_STREAM_TEXT="${NGINX_PREFIX}/hc-report-stream-text.log"
HC_REPORT_STREAM_PROM="${NGINX_PREFIX}/hc-report-stream-prometheus.log"

curl -s --max-time 3 "$TEXT_URL" >"$HC_REPORT_HTTP_TEXT" 2>/dev/null || true
curl -s --max-time 3 "$PROM_URL" >"$HC_REPORT_HTTP_PROM" 2>/dev/null || true
nc -w 2 127.0.0.1 18081 >"$HC_REPORT_STREAM_TEXT" 2>/dev/null || true
nc -w 2 127.0.0.1 18082 >"$HC_REPORT_STREAM_PROM" 2>/dev/null || true

echo ""
echo "--- SHM reports written ---"
echo "  http text:        $HC_REPORT_HTTP_TEXT"
echo "  http prometheus:  $HC_REPORT_HTTP_PROM"
echo "  stream text:      $HC_REPORT_STREAM_TEXT"
echo "  stream prometheus:$HC_REPORT_STREAM_PROM"

echo ""
echo "=============================================="
echo " Results: ${pass_cnt} passed, ${fail_cnt} failed"
echo "=============================================="

if [[ "$fail_cnt" -gt 0 ]]; then
    exit 1
fi
exit 0
