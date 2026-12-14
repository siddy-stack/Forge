#!/usr/bin/env bash
set -euo pipefail

# Repeatable, bounded CI smoke benchmark (not a maximum-throughput claim).
PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$PROJECT_ROOT"

CONNECTIONS="${FORGE_BENCH_CONNECTIONS:-100}"
PROTOCOL_CLIENTS="${FORGE_BENCH_PROTOCOL_CLIENTS:-20}"
MESSAGES_PER_CLIENT="${FORGE_BENCH_MESSAGES_PER_CLIENT:-10}"
RESULTS_DIR="${FORGE_BENCH_RESULTS_DIR:-build/benchmark-results}"

mkdir -p "$RESULTS_DIR"
server_pid=""
cleanup() {
    if [[ -n "$server_pid" ]]; then
        kill -TERM "$server_pid" 2>/dev/null || true
        wait "$server_pid" 2>/dev/null || true
    fi
}
trap cleanup EXIT

./build/forge > "$RESULTS_DIR/server.log" 2>&1 &
server_pid=$!

ready=0
for ((i=0; i<60; i++)); do
    if curl --silent --fail --max-time 2 http://127.0.0.1:8081/api/status > /dev/null; then
        ready=1
        break
    fi
    if ! kill -0 "$server_pid" 2>/dev/null; then
        echo "Forge exited before becoming ready" >&2
        cat "$RESULTS_DIR/server.log" >&2
        exit 1
    fi
    sleep 0.1
done
if [[ "$ready" -ne 1 ]]; then
    echo "Forge did not become ready" >&2
    exit 1
fi

echo "Connection benchmark: $CONNECTIONS clients"
timeout 45s ./build/forge_load_client "$CONNECTIONS" 1 | tee "$RESULTS_DIR/connections.txt"
echo "Protocol benchmark: $PROTOCOL_CLIENTS clients, $MESSAGES_PER_CLIENT messages each"
timeout 45s ./build/forge_protocol_load_client "$PROTOCOL_CLIENTS" "$MESSAGES_PER_CLIENT" | tee "$RESULTS_DIR/protocol.txt"
curl --silent --show-error --fail --max-time 3 http://127.0.0.1:8081/api/metrics > "$RESULTS_DIR/metrics.json"

python3 - "$RESULTS_DIR" "$CONNECTIONS" "$PROTOCOL_CLIENTS" "$MESSAGES_PER_CLIENT" <<'PY'
import json
import pathlib
import re
import sys

folder = pathlib.Path(sys.argv[1])
connections_expected, clients_expected, messages_expected = map(int, sys.argv[2:])
con = (folder / "connections.txt").read_text()
proto = (folder / "protocol.txt").read_text()
metrics = json.loads((folder / "metrics.json").read_text())

def number(pattern, value):
    match = re.search(pattern, value)
    if not match:
        raise SystemExit(f"Missing benchmark metric: {pattern}")
    return float(match.group(1))

connected = int(number(r"connected=(\d+)", con))
rejected = int(number(r"rejected=(\d+)", con))
messages = int(number(r"messages=(\d+)", proto))
throughput = number(r"messages_per_second=([\d.]+)", proto)
p50 = int(number(r"latency_us_p50=(\d+)", proto))
p95 = int(number(r"latency_us_p95=(\d+)", proto))
p99 = int(number(r"latency_us_p99=(\d+)", proto))

result = {
    "connection_scenario": {"requested": connections_expected, "connected": connected, "rejected": rejected,
                            "connections_per_second": number(r"connections_per_second=([\d.]+)", con)},
    "protocol_scenario": {"clients": clients_expected, "messages_per_client": messages_expected,
                          "completed_messages": messages, "messages_per_second": throughput,
                          "latency_us_p50": p50, "latency_us_p95": p95, "latency_us_p99": p99},
    "server_metrics": metrics,
}
(folder / "summary.json").write_text(json.dumps(result, indent=2) + "\n")
assert connected == connections_expected, "Connection smoke test did not reach requested count"
assert rejected == 0, "Connection smoke test rejected clients"
assert messages == clients_expected * messages_expected, "Incomplete PING/PONG workload"
assert p50 <= p95 <= p99, "Latency percentiles out of order"
assert throughput > 0, "No throughput was reported"
assert metrics["messages_received"] >= messages, "Server message counter below completed workload"
print(json.dumps(result, indent=2))
PY
