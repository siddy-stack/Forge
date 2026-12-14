#!/usr/bin/env python3
"""M9 capacity benchmark: 100/1000/5000/10000 simultaneous client attempts.

Unlike TCP connect() success, a valid Forge PONG confirms the connection
was actually admitted. Forge currently caps active clients at 1024.
All scenarios run against a fresh Forge process and yield JSON evidence.
"""
import argparse
import asyncio
import json
import os
import pathlib
import resource
import signal
import struct
import subprocess
import sys
import time
import urllib.error
import urllib.request

PING = struct.pack("!HBBHIIH", 0x4647, 1, 1, 0, 0, 0, 0)
HEADER_SIZE = 16
MAX_ACTIVE = 1024


def metrics():
    with urllib.request.urlopen("http://127.0.0.1:8081/api/metrics", timeout=3) as response:
        return json.load(response)


def percentile(values, percentile_value):
    if not values:
        return None
    ordered = sorted(values)
    return ordered[(len(ordered) - 1) * percentile_value // 100]


def raise_fd_limit(required):
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    if soft < required:
        resource.setrlimit(resource.RLIMIT_NOFILE, (min(required, hard), hard))
    current = resource.getrlimit(resource.RLIMIT_NOFILE)[0]
    if current < required:
        raise RuntimeError(f"Need at least {required} file descriptors; limit is {current}")


async def open_one(semaphore):
    async with semaphore:
        started = time.monotonic_ns()
        try:
            reader, writer = await asyncio.wait_for(
                asyncio.open_connection("127.0.0.1", 8080), timeout=5
            )
            return reader, writer, (time.monotonic_ns() - started) / 1000.0
        except (OSError, asyncio.TimeoutError):
            return None, None, None


async def scenario(requested, parallel):
    semaphore = asyncio.Semaphore(parallel)
    started = time.monotonic()
    clients = await asyncio.gather(*(open_one(semaphore) for _ in range(requested)))
    connect_elapsed = time.monotonic() - started
    tcp_connected = sum(writer is not None for _, writer, _ in clients)
    latency_us = []
    ping_semaphore = asyncio.Semaphore(parallel)

    async def verify(reader, writer):
        if writer is None:
            return False
        async with ping_semaphore:
            start = time.monotonic_ns()
            try:
                writer.write(PING)
                await asyncio.wait_for(writer.drain(), timeout=3)
                header = await asyncio.wait_for(reader.readexactly(HEADER_SIZE), timeout=3)
                magic, version, kind = struct.unpack_from("!HBB", header)
                valid = (magic == 0x4647 and version == 1 and kind == 2)
                if valid:
                    latency_us.append((time.monotonic_ns() - start) / 1000.0)
                return valid
            except (OSError, asyncio.IncompleteReadError, asyncio.TimeoutError):
                return False

    try:
        verified = await asyncio.gather(
            *(verify(reader, writer) for reader, writer, _ in clients if writer is not None)
        )
        actual = sum(verified)
        server = metrics()
        return {
            "requested": requested,
            "tcp_connected": tcp_connected,
            "protocol_verified": actual,
            "not_admitted_or_failed": requested - actual,
            "server_total_connections": server["total_connections"],
            "server_rejected_connections": server["rejected_connections"],
            "server_active_connections": server["active_connections"],
            "tcp_connect_seconds": round(connect_elapsed, 3),
            "verified_ping_pong_per_second": round(actual / max(time.monotonic() - started, 0.001), 2),
            "ping_latency_us_p50": percentile(latency_us, 50),
            "ping_latency_us_p95": percentile(latency_us, 95),
            "ping_latency_us_p99": percentile(latency_us, 99),
        }
    finally:
        for _, writer, _ in clients:
            if writer is not None:
                writer.close()
        await asyncio.gather(
            *(writer.wait_closed() for _, writer, _ in clients if writer is not None),
            return_exceptions=True,
        )


def run_profile(count, parallel, output):
    log_path = output / f"forge-{count}.log"
    with log_path.open("wb") as logfile:
        server = subprocess.Popen(
            ["./build/forge"], stdout=logfile, stderr=subprocess.STDOUT,
            start_new_session=True,
        )
        try:
            for _ in range(100):
                if server.poll() is not None:
                    raise RuntimeError(f"Forge failed to start: {log_path}")
                try:
                    metrics()
                    break
                except (OSError, urllib.error.URLError):
                    time.sleep(0.1)
            else:
                raise RuntimeError("Forge management port not ready")
            result = asyncio.run(scenario(count, parallel))
            # TCP handshakes are not equivalent to admission. Require the
            # server's own active-connection count to respect its limit.
            if result["server_active_connections"] > MAX_ACTIVE:
                raise AssertionError("Forge exceeded its configured active-connection limit")
            if count <= MAX_ACTIVE and result["protocol_verified"] != count:
                raise AssertionError("Below-capacity scenario lost clients")
            if count > MAX_ACTIVE and result["server_rejected_connections"] == 0:
                raise AssertionError("Above-capacity scenario did not record rejections")
            return result
        finally:
            if server.poll() is None:
                os.killpg(server.pid, signal.SIGTERM)
                try:
                    server.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    os.killpg(server.pid, signal.SIGKILL)
                    server.wait(timeout=8)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--counts", nargs="+", type=int, default=[100, 1000, 5000, 10000])
    parser.add_argument("--parallel", type=int, default=128)
    parser.add_argument("--output", default="build/stress-results")
    args = parser.parse_args()
    if not args.counts or any(count <= 0 or count > 10000 for count in args.counts):
        parser.error("Counts must be between 1 and 10000.")
    if not 1 <= args.parallel <= 512:
        parser.error("--parallel must be between 1 and 512")

    output = pathlib.Path(args.output)
    output.mkdir(parents=True, exist_ok=True)
    raise_fd_limit(max(args.counts) + 512)
    results = []
    try:
        for count in args.counts:
            print(f"Running Forge connection stress: {count} clients", flush=True)
            result = run_profile(count, args.parallel, output)
            results.append(result)
            (output / "summary.json").write_text(json.dumps(results, indent=2) + "\n")
            print(json.dumps(result, indent=2), flush=True)
    except Exception:
        (output / "summary.json").write_text(json.dumps(results, indent=2) + "\n")
        raise


if __name__ == "__main__":
    main()
