#!/usr/bin/env bash
# Starts moq2ts-cli with --metrics-port, scrapes /metrics and /info, and checks
# the answers: status, content type, the Step 1 families, the namespace label
# in the moqx form, 404 and 405, and that a second CLI whose port is already in
# use logs the error, keeps publishing, and opens the endpoint once the port is
# free. Runs `promtool check metrics` when promtool is installed.
#
# usage: metrics-endpoint-guards.sh [path/to/moq2ts-cli]
#
# The source is a FIFO that stays quiet, and the relay is the mock endpoint,
# so the test needs no network. Set RELAY_ENDPOINT (for example
# moqt://127.0.0.1:4433, with RELAY_INSECURE=1 for a self-signed certificate)
# to publish to a local relay instead, such as moqx; feed the FIFO with
# FEED_TS=/path/to/file.ts to send media.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CLI="${1:-$SCRIPT_DIR/../build/moq2ts-cli}"
[ -x "$CLI" ] || { echo "moq2ts-cli not found at $CLI" >&2; exit 1; }

fail() { printf 'FAIL: %s\n' "$1" >&2; exit 1; }

WORK="$(mktemp -d)"
CLI_PID=""
SECOND=""
cleanup() {
    for pid in "$CLI_PID" "$SECOND"; do
        if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
            kill -TERM "$pid" 2>/dev/null || true
            wait "$pid" 2>/dev/null || true
        fi
    done
    exec 3>&- 2>/dev/null || true
    rm -rf "$WORK"
}
trap cleanup EXIT

free_port() {
    if command -v python3 >/dev/null 2>&1; then
        python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()'
    else
        echo $((20000 + RANDOM % 20000))
    fi
}

# GET path on 127.0.0.1:port; prints the whole answer, head included.
http_get() {
    local port="$1" path="$2" method="${3:-GET}"
    if command -v curl >/dev/null 2>&1; then
        curl -s -i -X "$method" --max-time 5 "http://127.0.0.1:${port}${path}" || true
    else
        exec 4<>"/dev/tcp/127.0.0.1/${port}"
        printf '%s %s HTTP/1.1\r\nHost: localhost\r\n\r\n' "$method" "$path" >&4
        timeout 5 cat <&4 || true
        exec 4>&-
    fi
}

PORT="$(free_port)"
FIFO="$WORK/source.ts"
mkfifo "$FIFO"
exec 3<>"$FIFO"   # keeps the FIFO open, so the source stays live and quiet

ENDPOINT="${RELAY_ENDPOINT:-mock://local}"
EXTRA=()
[ "${RELAY_INSECURE:-0}" = "1" ] && EXTRA+=(--insecure)
"$CLI" --endpoint "$ENDPOINT" --namespace "live/ch1" --video "$FIFO" --unmodified \
    --metrics-port "$PORT" "${EXTRA[@]}" >"$WORK/cli.out" 2>"$WORK/cli.err" &
CLI_PID=$!

if [ -n "${FEED_TS:-}" ]; then
    cat "$FEED_TS" >&3 &
fi

# Wait for the endpoint.
for _ in $(seq 1 50); do
    grep -q 'Serving /metrics' "$WORK/cli.err" 2>/dev/null && break
    kill -0 "$CLI_PID" 2>/dev/null || { cat "$WORK/cli.err" >&2; fail "moq2ts-cli exited at start-up"; }
    sleep 0.1
done
grep -q "Serving /metrics and /info on http://127.0.0.1:${PORT}" "$WORK/cli.err" \
    || { cat "$WORK/cli.err" >&2; fail "the CLI did not report its metrics endpoint"; }

ANSWER="$(http_get "$PORT" /metrics)"
printf '%s' "$ANSWER" | head -1 | grep -q ' 200 ' || fail "GET /metrics did not give 200"
printf '%s' "$ANSWER" | grep -qi '^Content-Type: text/plain; version=0.0.4; charset=utf-8' \
    || fail "GET /metrics did not give the Prometheus content type"
BODY="$(printf '%s' "$ANSWER" | sed '1,/^\r\{0,1\}$/d')"
printf '%s\n' "$BODY" >"$WORK/metrics.prom"
for family in moq_publisher_info moq_publisher_relay_info moq_publisher_start_time_seconds \
              moq_publisher_namespace_accepted moq_publisher_objects_pulled_total \
              moq_publisher_reconnects_total moq_publisher_session_failures_total; do
    grep -q "^# TYPE ${family} " "$WORK/metrics.prom" || fail "/metrics lacks ${family}"
done
grep -q 'namespace="live-ch1"' "$WORK/metrics.prom" || fail "the namespace label is not in the moqx form"
grep -q 'moq_publisher_relay_info{path="0",endpoint="'"$ENDPOINT"'"' "$WORK/metrics.prom" \
    || fail "relay_info does not name the endpoint"

BARE="$(http_get "$PORT" '/metrics?omit_metadata=1')"
printf '%s' "$BARE" | grep -q '^# ' && fail "omit_metadata=1 kept the metadata"

INFO="$(http_get "$PORT" /info)"
printf '%s' "$INFO" | head -1 | grep -q ' 200 ' || fail "GET /info did not give 200"
printf '%s' "$INFO" | grep -q '"service":"moq2ts"' || fail "/info does not name the service"
printf '%s' "$INFO" | grep -q '"uptime_seconds":' || fail "/info has no uptime"

http_get "$PORT" /nothing | head -1 | grep -q ' 404 ' || fail "an unknown path did not give 404"
http_get "$PORT" /metrics POST | head -1 | grep -q ' 405 ' || fail "POST did not give 405"

if command -v promtool >/dev/null 2>&1; then
    promtool check metrics <"$WORK/metrics.prom" || fail "promtool rejected /metrics"
else
    echo "promtool not installed: skipping promtool check metrics"
fi

# A second CLI on the same port logs the error and publishes without the
# endpoint: a channel stays on air when its metrics port is taken. Once the
# port is free, it opens the endpoint itself, without a restart.
"$CLI" --endpoint mock://local --namespace live/ch2 --video "$FIFO" --unmodified --metrics-port "$PORT" \
    >"$WORK/cli2.out" 2>"$WORK/cli2.err" &
SECOND=$!
for _ in $(seq 1 50); do grep -q 'Cannot open the metrics endpoint' "$WORK/cli2.err" 2>/dev/null && break; sleep 0.1; done
grep -q 'Cannot open the metrics endpoint.*Publishing without it' "$WORK/cli2.err" || fail "the port error was not reported"
sleep 1
kill -0 "$SECOND" 2>/dev/null || fail "a CLI whose metrics port is in use stopped"

# The first CLI is still up and still serving.
http_get "$PORT" /metrics | head -1 | grep -q ' 200 ' || fail "the first CLI stopped serving"

# Free the port: the second CLI takes it within one retry (5 s).
kill -TERM "$CLI_PID" 2>/dev/null || true
wait "$CLI_PID" 2>/dev/null || true
CLI_PID=""
for _ in $(seq 1 100); do grep -q 'Serving /metrics' "$WORK/cli2.err" 2>/dev/null && break; sleep 0.1; done
grep -q "Serving /metrics and /info on http://127.0.0.1:${PORT}" "$WORK/cli2.err" \
    || { cat "$WORK/cli2.err" >&2; fail "the second CLI did not open the endpoint once the port was free"; }
kill -0 "$SECOND" 2>/dev/null || fail "the second CLI stopped while it retried"
http_get "$PORT" /metrics | grep -q 'namespace="live-ch2"' || fail "the endpoint that came up is not the second CLI's"
kill -TERM "$SECOND" 2>/dev/null || true
wait "$SECOND" 2>/dev/null || true
SECOND=""

printf 'metrics endpoint guards passed\n'
