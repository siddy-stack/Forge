"""Exercise management HTTP and Forge controls through the running server."""

import http.client
import json
import os
import signal
import socket
import struct
import subprocess
import sys
import time
import unittest
from urllib.request import urlopen


HOST = "127.0.0.1"
PORT = 8081
TOKEN = "forge-local-test-token"
PING = struct.pack("!HBBHIIH", 0x4647, 1, 1, 0, 0, 42, 0)
PONG = struct.pack("!HBBHIIH", 0x4647, 1, 2, 0, 0, 42, 0)


class ManagementHttpTest(unittest.TestCase):
    def start_server(self, token):
        server = subprocess.Popen(
            [self.binary], env={**os.environ, "FORGE_MANAGEMENT_TOKEN": token},
            stdout=subprocess.DEVNULL,
        )

        def cleanup():
            if server.poll() is None:
                server.terminate()
                try:
                    server.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait()
                    self.fail("Forge did not terminate after SIGTERM")
            self.assertEqual(server.returncode, 0)

        self.addCleanup(cleanup)
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline and server.poll() is None:
            try:
                with urlopen(f"http://{HOST}:{PORT}/", timeout=1) as response:
                    if response.status == 200 and server.poll() is None:
                        return server
            except OSError:
                time.sleep(0.03)
        self.fail("Forge did not become ready")

    def request(self, method, path, headers=None):
        connection = http.client.HTTPConnection(HOST, PORT, timeout=2)
        try:
            connection.request(method, path, headers=headers or {})
            response = connection.getresponse()
            return response.status, response.read()
        finally:
            connection.close()

    def wire(self, *parts):
        with socket.create_connection((HOST, PORT), timeout=2) as sock:
            for part in parts:
                sock.sendall(part)
            response = http.client.HTTPResponse(sock)
            response.begin()
            return response.status, response.read()

    def game_connection(self):
        sock = socket.create_connection((HOST, 8080), timeout=2)
        self.addCleanup(sock.close)
        return sock

    def assert_pong(self, sock):
        with sock.makefile("rb") as reader:
            self.assertEqual(reader.read(len(PONG)), PONG)

    def test_authorized_dashboard_stream_and_controls(self):
        server = self.start_server(TOKEN)
        headers = {"authorization": f"bearer {TOKEN}"}
        self.assertIn(b"Forge Control Room", self.request("GET", "/")[1])
        self.assertEqual(self.request("GET", "/api/status")[0], 401)
        self.assertEqual(self.request("POST", "/api/control/stop")[0], 401)
        self.assertEqual(self.request("GET", "/api/metrics?sample=1", headers)[0], 200)
        self.assertEqual(self.request("GET", "/api/status", {
            "Authorization": f"Bearer {TOKEN}x"
        })[0], 401)
        self.assertEqual(self.wire(
            b"GET /api/status HTTP/1.1\r\nHost: 127.0.0.1:8081\r\n",
            f"Authorization: Bearer {TOKEN}\r\n\r\n".encode(),
        )[0], 200)

        stream_connection = http.client.HTTPConnection(HOST, PORT, timeout=3)
        self.addCleanup(stream_connection.close)
        stream_connection.request("GET", "/api/events", headers=headers)
        stream = stream_connection.getresponse()
        self.addCleanup(stream.close)
        self.assertEqual(stream.status, 200)
        self.assertEqual(stream.getheader("Content-Type"), "text/event-stream")
        self.assert_event(stream, "metrics")

        active = self.game_connection()
        self.assert_event(stream, "connection_opened")
        active.sendall(PING)
        self.assert_pong(active)
        self.assert_event(stream, "message_received")

        status, body = self.request("GET", "/api/connections", headers)
        self.assertEqual(status, 200)
        connections = json.loads(body)["connections"]
        self.assertEqual(len(connections), 1)
        fd = connections[0]["fd"]
        self.assertEqual(self.request("GET", f"/api/connections/{fd}", headers)[0], 200)
        self.assertEqual(self.request("POST", f"/api/connections/{fd}", headers)[0], 405)
        self.assertEqual(self.request("POST", f"/api/connections/{fd}/disconnect-extra", headers)[0], 405)
        self.assertEqual(self.request("POST", "/api/connections/999999999999999999999/disconnect", headers)[0], 405)
        self.assertEqual(self.request("POST", "/api/connections/2147483647/disconnect", headers)[0], 404)
        active.sendall(PING)
        self.assert_pong(active)

        self.assertEqual(self.request("POST", "/api/control/pause", headers)[0], 200)
        pending = self.game_connection()
        pending.sendall(PING)
        pending.settimeout(0.2)
        with self.assertRaises(TimeoutError):
            pending.recv(1)
        active.sendall(PING)
        self.assert_pong(active)
        self.assertEqual(self.request("POST", "/api/control/resume", headers)[0], 200)
        pending.settimeout(2)
        self.assert_pong(pending)

        self.assertEqual(self.request("POST", f"/api/connections/{fd}/disconnect", headers)[0], 200)
        self.assertEqual(active.recv(1), b"")
        self.assertEqual(self.request("POST", "/api/control/stop", headers)[0], 200)
        self.assertEqual(server.wait(timeout=5), 0)
        self.assertEqual(pending.recv(1), b"")

    def assert_event(self, stream, name):
        self.assertEqual(stream.readline(), f"event: {name}\r\n".encode())
        self.assertTrue(stream.readline().startswith(b"data: {"))
        self.assertEqual(stream.readline(), b"\r\n")

    def test_request_boundaries_and_management_timeout(self):
        server = self.start_server("")
        self.assertEqual(self.request("GET", "/api/status", {"Host": "example.test"})[0], 403)
        self.assertEqual(self.request("POST", "/api/control/stop", {"Origin": "http://example.test"})[0], 403)
        self.assertEqual(self.request("POST", "/api/control/resume", {"Origin": f"http://{HOST}:{PORT}"})[0], 200)

        for request in (
            b"GET /api/status HTTP/1.1\r\n\r\n",
            b"GET /api/status HTTP/1.1\r\nHost: 127.0.0.1:8081\r\nHost: 127.0.0.1:8081\r\n\r\n",
            b"GET /api/status HTTP/1.1\r\nHost: 127.0.0.1:8081\r\nX-Test: bad\x00header\r\n\r\n",
            b"POST /api/control/stop HTTP/1.1\r\nHost: 127.0.0.1:8081\r\nContent-Length: 1\r\n\r\n",
            b"POST /api/control/stop HTTP/1.1\r\nHost: 127.0.0.1:8081\r\nTransfer-Encoding: chunked\r\n\r\n",
        ):
            with self.subTest(request=request):
                self.assertEqual(self.wire(request)[0], 400)
        self.assertEqual(self.wire(b"GET / HTTP/1.1\r\nX-Long: " + b"a" * (4095 - len(b"GET / HTTP/1.1\r\nX-Long: ")))[0], 431)

        with socket.create_connection((HOST, PORT), timeout=8) as stalled:
            stalled.sendall(b"GET /api/status")
            self.assertEqual(self.request("GET", "/api/status")[0], 200)
            self.assertEqual(stalled.recv(1), b"")
        self.assertEqual(self.request("GET", "/api/status")[0], 200)
        server.send_signal(signal.SIGINT)
        self.assertEqual(server.wait(timeout=5), 0)

    def test_streams_leave_one_http_slot(self):
        self.start_server("")
        for _ in range(7):
            connection = http.client.HTTPConnection(HOST, PORT, timeout=2)
            self.addCleanup(connection.close)
            connection.request("GET", "/api/events")
            stream = connection.getresponse()
            self.addCleanup(stream.close)
            self.assertEqual(stream.status, 200)
            self.assert_event(stream, "metrics")

        self.assertEqual(self.request("GET", "/api/events")[0], 503)
        self.assertEqual(self.request("GET", "/api/status")[0], 200)

    def test_invalid_token_configuration(self):
        for token in ("x" * 128, "invalid token"):
            with self.subTest(token_length=len(token)):
                result = subprocess.run(
                    [self.binary], env={**os.environ, "FORGE_MANAGEMENT_TOKEN": token},
                    capture_output=True, timeout=3, check=False,
                )
                self.assertEqual(result.returncode, 1)
                self.assertIn(b"FORGE_MANAGEMENT_TOKEN", result.stderr)


if __name__ == "__main__":
    ManagementHttpTest.binary = sys.argv.pop(1)
    unittest.main()
