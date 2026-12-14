#!/usr/bin/env python3
"""Black-box security checks against a locally running Forge management API."""

import json
import os
import secrets
import subprocess
import sys
import time
import urllib.error
import urllib.request

BASE = "http://127.0.0.1:8081"
TOKEN = secrets.token_hex(32)


def request(method, path, token=None, origin=None):
    headers = {}
    if token is not None:
        headers["Authorization"] = "Bearer " + token
    if origin is not None:
        headers["Origin"] = origin
    req = urllib.request.Request(BASE + path, method=method, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=3) as response:
            return response.status, json.loads(response.read())
    except urllib.error.HTTPError as error:
        return error.code, json.loads(error.read())


def main():
    env = os.environ.copy()
    env["FORGE_REQUIRE_MANAGEMENT_TOKEN"] = "1"

    # A deployment without an authentic configured token must fail to start.
    missing_token = env.copy()
    missing_token.pop("FORGE_MANAGEMENT_TOKEN", None)
    probe = subprocess.run(
        ["./build/forge"],
        env=missing_token,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        timeout=5,
        check=False,
    )
    if probe.returncode == 0:
        raise AssertionError("Forge started a deployment without a management token")

    env["FORGE_MANAGEMENT_TOKEN"] = TOKEN
    server = subprocess.Popen(
        ["./build/forge"],
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    try:
        for _ in range(60):
            if server.poll() is not None:
                raise RuntimeError("Forge terminated before API readiness")
            try:
                if request("GET", "/api/status")[0] == 200:
                    break
            except (urllib.error.URLError, TimeoutError, OSError):
                time.sleep(0.1)
        else:
            raise RuntimeError("Forge management API did not start")

        cases = [
            ("GET", "/api/status", None, None, 200),
            ("GET", "/api/metrics", None, None, 200),
            ("POST", "/api/control/pause", None, None, 403),
            ("POST", "/api/control/pause", "invalid-token", None, 403),
            ("POST", "/api/control/pause", TOKEN, "https://evil.example", 403),
            ("POST", "/api/control/pause", TOKEN, BASE, 200),
            ("POST", "/api/control/resume", TOKEN, None, 200),
        ]
        for method, path, token, origin, expected in cases:
            actual, _ = request(method, path, token, origin)
            if actual != expected:
                raise AssertionError(
                    f"{method} {path} origin={origin!r}: expected {expected}, got {actual}"
                )
        print("Management security integration tests passed.")
    finally:
        server.terminate()
        try:
            server.wait(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait(timeout=5)


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print(f"Management security test failed: {exc}", file=sys.stderr)
        sys.exit(1)
