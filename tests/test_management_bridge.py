#!/usr/bin/env python3
"""M11: verify the optional SSH gateway is reachable only on host loopback.

Requires Forge Compose + compose.management-ssh.yaml to be running.
No actual SSH key is stored or printed by this test.
"""
import json
import pathlib
import socket
import subprocess
import time
import urllib.error
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parent.parent
COMPOSE = ["docker", "compose", "-f", "compose.yaml", "-f", "compose.management-ssh.yaml"]
BASE = "http://127.0.0.1:18081"


def api(method, path, token=None, origin=None):
    headers = {}
    if token is not None:
        headers["Authorization"] = "Bearer " + token
    if origin is not None:
        headers["Origin"] = origin
    request = urllib.request.Request(BASE + path, method=method, headers=headers)
    try:
        with urllib.request.urlopen(request, timeout=5) as response:
            return response.status, response.read()
    except urllib.error.HTTPError as error:
        return error.code, error.read()


def assert_not_listening(port):
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.settimeout(1)
        if probe.connect_ex(("127.0.0.1", port)) == 0:
            raise AssertionError(f"Host TCP {port} must not be reachable")


def main():
    config = (ROOT / ".env").read_text()
    secrets = [line.split("=", 1)[1].strip()
               for line in config.splitlines()
               if line.startswith("FORGE_MANAGEMENT_TOKEN=")]
    assert len(secrets) == 1 and len(secrets[0]) >= 32, "Missing CI token"

    container_id = subprocess.check_output(
        COMPOSE + ["ps", "-q", "forge"], cwd=ROOT, text=True
    ).strip()
    assert container_id, "Forge Compose service is not running"

    published = json.loads(subprocess.check_output(
        ["docker", "inspect", "-f", "{{json .NetworkSettings.Ports}}", container_id],
        text=True,
    ))

    for port in ["8080/tcp", "18081/tcp"]:
        bindings = published.get(port)
        assert bindings, f"Host binding missing for {port}"
        assert all(binding["HostIp"] == "127.0.0.1" for binding in bindings), (
            f"{port} must be host-loopback only"
        )
    assert not published.get("8081/tcp"), "Management API 8081 is host-published"
    assert_not_listening(8081)

    code, body = api("GET", "/api/status")
    assert code == 200 and json.loads(body)["status"] == "running"

    # By design, the remote workstation forwards *local* port 8081 over SSH
    # to the VPS's host-loopback 18081. This preserves Forge's Origin check.
    cases = [
        ("POST", "/api/control/pause", None, None, 403),
        ("POST", "/api/control/pause", "invalid-token", None, 403),
        ("POST", "/api/control/pause", secrets[0], "https://evil.example", 403),
        ("POST", "/api/control/pause", secrets[0], "http://127.0.0.1:8081", 200),
        ("POST", "/api/control/resume", secrets[0], "http://127.0.0.1:8081", 200),
    ]
    for method, path, token, origin, expected in cases:
        result, _ = api(method, path, token, origin)
        assert result == expected, f"{method} {path}: {result}, expected {expected}"

    # Reproduce the EC2 failure: restart only the Forge container,
    # not the entire Compose project. The proxy must recover automatically.
    subprocess.run(["docker", "restart", container_id], check=True, timeout=30)

    deadline = time.monotonic() + 40
    while time.monotonic() < deadline:
        try:
            code, body = api("GET", "/api/status")
            if code == 200 and json.loads(body)["status"] == "running":
                health = subprocess.check_output(
                    ["docker", "inspect", "-f", "{{.State.Health.Status}}",
                     container_id], text=True,
                ).strip()
                if health == "healthy":
                    break
        except (OSError, urllib.error.URLError, ValueError, subprocess.CalledProcessError):
            pass
        time.sleep(0.5)
    else:
        raise AssertionError("Management bridge did not recover after docker restart")

    # Authentication and controls must still work after independent restart.
    for method, path, token, origin, expected in cases:
        result, _ = api(method, path, token, origin)
        assert result == expected, (
            f"After restart: {method} {path}: {result}, expected {expected}"
        )

    print("M12: bridge recovered automatically after Forge-only docker restart.")
    print("M11: loopback bridge, authenticated controls and Origin checks passed.")


if __name__ == "__main__":
    main()
