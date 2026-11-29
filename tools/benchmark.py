"""Run reproducible loopback benchmarks against a fresh Forge per sample."""

import argparse
from contextlib import contextmanager
import errno
import json
import os
from pathlib import Path
import platform
import resource
import selectors
import socket
import subprocess
import tempfile
import time
from urllib.request import urlopen


CAPACITY_TIERS = (100, 1000, 5000, 10000)
PROTOCOL_TIERS = (100, 1000)
MESSAGES_PER_CONNECTION = 100
CONNECT_BATCH_SIZE = 32
CONNECT_TIMEOUT_SECONDS = 0.25
GAME_ADDRESS = ("127.0.0.1", 8080)
MANAGEMENT_URL = "http://127.0.0.1:8081"


def get_json(path):
    with urlopen(MANAGEMENT_URL + path, timeout=2) as response:
        return json.load(response)


def wait_for_metrics(condition):
    deadline = time.monotonic() + 10
    while True:
        metrics = get_json("/api/metrics")
        if condition(metrics):
            return metrics
        if time.monotonic() >= deadline:
            raise RuntimeError(f"Forge metrics did not settle: {metrics}")
        time.sleep(0.01)


@contextmanager
def running_forge(build):
    env = os.environ.copy()
    env.pop("FORGE_MANAGEMENT_TOKEN", None)
    with tempfile.TemporaryFile() as errors:
        server = subprocess.Popen(
            [build / "forge"], env=env,
            stdout=subprocess.DEVNULL, stderr=errors,
        )
        try:
            deadline = time.monotonic() + 5
            while True:
                if server.poll() is not None or time.monotonic() >= deadline:
                    errors.seek(0)
                    raise RuntimeError(f"Forge failed to start: {errors.read().decode()}")
                try:
                    get_json("/api/status")
                    break
                except OSError:
                    time.sleep(0.03)
            yield server
        finally:
            if server.poll() is None:
                server.terminate()
            try:
                server.wait(timeout=5)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
                raise
            if server.returncode != 0:
                errors.seek(0)
                raise RuntimeError(f"Forge exited {server.returncode}: {errors.read().decode()}")


def cpu_seconds(pid):
    fields = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")


def resource_sample(pid, began, cpu_before):
    wall = time.perf_counter() - began
    cpu = cpu_seconds(pid) - cpu_before
    status = Path(f"/proc/{pid}/status").read_text().splitlines()
    try:
        peak_kib = next(int(line.split()[1]) for line in status if line.startswith("VmHWM:"))
    except StopIteration:
        # Some managed environments mask process status fields.
        peak_kib = None
    return {
        "server_cpu_seconds": round(cpu, 4),
        "server_cpu_pct_of_one_core": round(100 * cpu / wall, 2),
        "server_peak_rss_kib": peak_kib,
    }


def connect_batch(count, sockets):
    connected_before = len(sockets)
    with selectors.DefaultSelector() as pending:
        for _ in range(count):
            sock = socket.socket()
            sock.setblocking(False)
            result = sock.connect_ex(GAME_ADDRESS)
            if result == 0:
                sockets.append(sock)
            elif result == errno.EINPROGRESS:
                pending.register(sock, selectors.EVENT_WRITE)
            else:
                sock.close()

        deadline = time.perf_counter() + CONNECT_TIMEOUT_SECONDS
        while pending.get_map():
            remaining = deadline - time.perf_counter()
            if remaining <= 0:
                break
            for event, _ in pending.select(remaining):
                sock = event.fileobj
                pending.unregister(sock)
                if sock.getsockopt(socket.SOL_SOCKET, socket.SO_ERROR) == 0:
                    sockets.append(sock)
                else:
                    sock.close()

        for event in pending.get_map().values():
            event.fileobj.close()

    return count - (len(sockets) - connected_before)


def connection_sample(server, count):
    sockets = []
    failures = 0
    cpu_before = cpu_seconds(server.pid)
    began = time.perf_counter()
    try:
        for offset in range(0, count, CONNECT_BATCH_SIZE):
            failures += connect_batch(min(CONNECT_BATCH_SIZE, count - offset), sockets)
        tcp_elapsed = time.perf_counter() - began
        metrics = wait_for_metrics(
            lambda value: value["total_connections"] + value["rejected_connections"]
            >= len(sockets)
        )
        accounted_elapsed = time.perf_counter() - began
        snapshot = get_json("/api/connections")
        if snapshot["count"] != metrics["active_connections"]:
            raise RuntimeError("Management connection list disagrees with counters")
        resources = resource_sample(server.pid, began, cpu_before)
    finally:
        for sock in sockets:
            sock.close()

    drained = wait_for_metrics(lambda value: value["active_connections"] == 0)
    admitted = metrics["total_connections"]
    return {
        "scenario": "held_connections", "requested": count,
        "tcp_connected": len(sockets), "tcp_connect_errors": failures,
        "admitted": admitted, "server_rejected": metrics["rejected_connections"],
        "server_closed_after_client_close": metrics["active_connections"] - drained["active_connections"],
        "unexpected_disconnects_while_held": admitted - metrics["active_connections"],
        "tcp_connects_per_second": round(len(sockets) / tcp_elapsed, 2),
        "server_admissions_per_second": round(admitted / accounted_elapsed, 2),
        "server_protocol_errors": drained["protocol_errors"], **resources,
    }


def protocol_sample(build, server, count):
    cpu_before = cpu_seconds(server.pid)
    began = time.perf_counter()
    result = subprocess.run(
        [build / "forge_protocol_load_client", str(count), str(MESSAGES_PER_CONNECTION)],
        capture_output=True, text=True, timeout=45, check=True,
    )
    resources = resource_sample(server.pid, began, cpu_before)
    fields = {
        name: float(value) if "." in value else int(value)
        for name, value in (token.split("=") for token in result.stdout.split())
    }
    metrics = wait_for_metrics(lambda value: value["active_connections"] == 0)
    messages = count * MESSAGES_PER_CONNECTION
    if metrics["messages_received"] != messages or metrics["messages_sent"] != messages:
        raise RuntimeError(f"Protocol workload disagrees with server counters: {metrics}")
    return {
        "scenario": "ping_pong", "requested": count,
        "messages_per_connection": MESSAGES_PER_CONNECTION,
        "client_message_errors": messages - fields["messages"],
        "server_protocol_errors": metrics["protocol_errors"],
        "server_rejected": metrics["rejected_connections"],
        "server_closed_after_client_close": metrics["total_connections"],
        **fields, **resources,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path, help="CMake Release build directory")
    parser.add_argument("--repeats", type=int, default=3)
    args = parser.parse_args()
    if args.repeats < 1:
        parser.error("--repeats must be positive")
    limit, _ = resource.getrlimit(resource.RLIMIT_NOFILE)
    if limit != resource.RLIM_INFINITY and limit < max(CAPACITY_TIERS) + 32:
        parser.error("raise the open-file limit to at least 10032")
    build = args.build.resolve()
    print(json.dumps({
        "scenario": "environment", "platform": platform.platform(),
        "open_file_limit": limit, "cpu_count": len(os.sched_getaffinity(0)),
        "cpu_model": next(
            (line.split(":", 1)[1].strip()
             for line in Path("/proc/cpuinfo").read_text().splitlines()
             if line.startswith("model name")), None),
        "repeats": args.repeats, "connect_batch_size": CONNECT_BATCH_SIZE,
        "connect_timeout_seconds": CONNECT_TIMEOUT_SECONDS,
        "server_clock_ticks_per_second": os.sysconf("SC_CLK_TCK"),
    }), flush=True)
    for repetition in range(1, args.repeats + 1):
        for count in CAPACITY_TIERS:
            with running_forge(build) as server:
                sample = connection_sample(server, count)
            print(json.dumps({"repeat": repetition, **sample}), flush=True)
        for count in PROTOCOL_TIERS:
            with running_forge(build) as server:
                sample = protocol_sample(build, server, count)
            print(json.dumps({"repeat": repetition, **sample}), flush=True)


if __name__ == "__main__":
    main()
