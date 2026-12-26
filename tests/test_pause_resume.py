#!/usr/bin/env python3
"""Regression: pausing acceptance must not spin on a readable TCP listener.

Runs its own Forge process on localhost; does not touch a deployed instance.
"""
import json
import os
import secrets
import socket
import struct
import subprocess
import time
import urllib.request

HOST = "127.0.0.1"
API = "http://127.0.0.1:8081"
TOKEN = secrets.token_hex(32)
PING = struct.pack("!HBBHIIH", 0x4647, 1, 1, 0, 0, 42, 0)


def request(method, path, token=None):
    headers = {}
    if token is not None:
        headers["Authorization"] = "Bearer " + token
        headers["Origin"] = API
    req = urllib.request.Request(API + path, method=method, headers=headers)
    with urllib.request.urlopen(req, timeout=3) as response:
        return response.status, json.load(response)


def cpu_seconds(pid):
    # /proc/[pid]/stat fields 14 and 15 are user and system CPU ticks.
    # Split after the comm field, which may contain spaces or parentheses.
    stat = open(f"/proc/{pid}/stat", encoding="ascii").read()
    fields = stat.rsplit(") ", 1)[1].split()
    ticks = int(fields[11]) + int(fields[12])
    return ticks / os.sysconf("SC_CLK_TCK")


def receive_exact(sock, length):
    result = b""
    while len(result) < length:
        part = sock.recv(length - len(result))
        if not part:
            raise AssertionError("Server closed connection before PONG")
        result += part
    return result


def main():
    env = os.environ.copy()
    env["FORGE_REQUIRE_MANAGEMENT_TOKEN"] = "1"
    env["FORGE_MANAGEMENT_TOKEN"] = TOKEN
    server = subprocess.Popen(
        ["./build/forge"], env=env,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    client = None
    try:
        for _ in range(80):
            if server.poll() is not None:
                raise AssertionError("Forge exited before readiness")
            try:
                if request("GET", "/api/status")[0] == 200:
                    break
            except (OSError, TimeoutError):
                time.sleep(0.1)
        else:
            raise AssertionError("Forge management API never became ready")

        assert request("POST", "/api/control/pause", TOKEN)[0] == 200
        client = socket.create_connection((HOST, 8080), timeout=3)
        client.settimeout(3)
        client.sendall(PING)

        # The TCP handshake may complete, but Forge must not admit
        # or process the pending connection until acceptance resumes.
        time.sleep(0.1)
        _, status = request("GET", "/api/status")
        assert status["active_connections"] == 0, status

        cpu_before = cpu_seconds(server.pid)
        time.sleep(0.6)
        cpu_used = cpu_seconds(server.pid) - cpu_before
        assert cpu_used < 0.25, (
            f"Paused listener busy-spun for {cpu_used:.3f}s CPU in 0.6s"
        )

        assert request("POST", "/api/control/resume", TOKEN)[0] == 200
        header = receive_exact(client, 16)
        magic, version, kind = struct.unpack_from("!HBB", header)
        assert (magic, version, kind) == (0x4647, 1, 2), (
            f"Unexpected PONG header: {header.hex()}"
        )
        print("PASS: pause idle CPU, pending client, resume and PING/PONG")
    finally:
        if client is not None:
            client.close()
        server.terminate()
        try:
            server.wait(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait(timeout=5)


if __name__ == "__main__":
    main()
