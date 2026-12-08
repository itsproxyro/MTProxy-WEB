import base64
import hashlib
import hmac
from http.client import HTTPConnection
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import re
import secrets
import socket
import socketserver
import struct
import subprocess
import tempfile
import threading
import time
import unittest


SOURCE = Path(__file__).resolve().parents[1]
BINARY = SOURCE / "build" / "tproxy-server"
HOST = "proxy.example.com"
SECRET = bytes(range(16))
HELLO = bytes.fromhex("100000000000000101")


def frame(kind, stream=0, data=b""):
    return bytes([kind]) + stream.to_bytes(3, "big") + struct.pack("!I", len(data)) + data


def decode_batch(data):
    result = []
    while data:
        kind, stream, size = data[0], int.from_bytes(data[1:4], "big"), int.from_bytes(data[4:8], "big")
        result.append((kind, stream, data[8:8+size]))
        data = data[8+size:]
    return result


class Echo(socketserver.BaseRequestHandler):
    def handle(self):
        while data := self.request.recv(65536):
            self.request.sendall(data)


class TCPServer(socketserver.ThreadingTCPServer):
    daemon_threads = True


class Origin(BaseHTTPRequestHandler):
    message = b"z" * (3 * 1024 * 1024 + 128)

    def log_message(self, *_args):
        pass

    def answer(self, data, head=False):
        self.send_response(200)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if not head:
            self.wfile.write(data)

    def do_GET(self):
        self.answer(self.message)

    def do_HEAD(self):
        self.answer(self.message, head=True)

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        self.answer(self.path.encode() + b"\n" + body)


class Relay:
    def __init__(self, path, mode, backend, prefix="", origin=None):
        self.path = path
        self.mode = mode
        self.base = f"/{prefix}/" if prefix else "/"
        with socket.socket() as first, socket.socket() as second:
            first.bind(("127.0.0.1", 0))
            second.bind(("127.0.0.1", 0))
            self.port = first.getsockname()[1]
            self.admin = second.getsockname()[1]
        self.key = secrets.token_bytes(32)
        (path / "token.key").write_bytes(self.key)
        site = path / "site"
        site.mkdir()
        (site / "index.html").write_text("The public website")
        (path / "profiles.json").write_text(json.dumps({"profiles": [{
            "name": "default", "secret": SECRET.hex(), "backend": f"127.0.0.1:{backend}", "carrier_mode": mode,
        }]}))
        site_config = {"public_upstream": f"http://127.0.0.1:{origin}"} if origin else {"public_dir": str(site)}
        (path / "relay.json").write_text(json.dumps({
            "public_hostname": HOST, "base_path": prefix, "listen": f"127.0.0.1:{self.port}",
            "admin_listen": f"127.0.0.1:{self.admin}", "token_key_file": str(path / "token.key"),
            "profiles_file": str(path / "profiles.json"), **site_config,
        }))
        label = "tdesktop-web-proxy-bridge-v2" if prefix else "tdesktop-web-proxy-bridge-v1"
        context = f"{label}\n{HOST}" + (f"\n{prefix}" if prefix else "")
        self.capability = base64.urlsafe_b64encode(hmac.digest(SECRET, context.encode(), hashlib.sha256)).rstrip(b"=").decode()

    def __enter__(self):
        self.log = (self.path / "relay.log").open("w+")
        self.process = subprocess.Popen([str(BINARY), "-config", str(self.path / "relay.json")], stderr=self.log)
        try:
            for _ in range(120):
                if self.process.poll() is not None:
                    break
                try:
                    if self.request("GET", "/readyz", port=self.admin)[0] == 200:
                        return self
                except OSError:
                    time.sleep(.025)
            self.log.seek(0)
            raise AssertionError("C relay did not start: " + self.log.read())
        except BaseException:
            self.__exit__(None, None, None)
            raise

    def __exit__(self, *_args):
        self.process.terminate()
        try:
            self.process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
        finally:
            self.log.close()

    def request(self, method, path, token=None, data=None, headers=None, port=None):
        values = {"Host": HOST, **(headers or {})}
        if token:
            values["Authorization"] = "Bearer " + token
        if data:
            values["Content-Type"] = "application/octet-stream"
        connection = HTTPConnection("127.0.0.1", port or self.port, timeout=4)
        try:
            connection.request(method, path, data, values)
            response = connection.getresponse()
            return response.status, {key.lower(): value for key, value in response.getheaders()}, response.read()
        finally:
            connection.close()

    def create(self):
        status, _, page = self.request("GET", self.base + "?bridge=" + self.capability)
        if status != 200:
            raise AssertionError(f"Bridge status {status}, body {page!r}")
        bootstrap = re.search(rb'bootstrap="([A-Za-z0-9_-]{43})"', page)[1].decode()
        first = self.request("POST", self.base + "api/v1/session", bootstrap, HELLO)
        assert first[0] == 200 and first[1]["x-carrier-mode"] == self.mode and first[2] == frame(17)
        retry = self.request("POST", self.base + "api/v1/session", bootstrap, HELLO)
        assert retry[1]["x-session-token"] == first[1]["x-session-token"]
        return first[1]["x-session-token"]

    def up(self, token, body, sequence=1, lane=None):
        headers = {"X-Up-Seq": str(sequence)}
        if lane is not None:
            headers["X-Lane-ID"] = str(lane)
        return self.request("POST", self.base + "api/v1/up", token, body, headers)

    def down(self, token, cursor=0, lane=None):
        headers = {"X-Down-Cursor": str(cursor)}
        if lane is not None:
            headers["X-Lane-ID"] = str(lane)
        return self.request("POST", self.base + "api/v1/down", token, headers=headers)


class WebSocket:
    def __init__(self, relay, protocol):
        self.socket = socket.create_connection(("127.0.0.1", relay.port), timeout=4)
        self.reader = self.socket.makefile("rb")
        key = base64.b64encode(secrets.token_bytes(16)).decode()
        request = (
            f"GET {relay.base}api/v1/ws HTTP/1.1\r\nHost: {HOST}\r\n"
            f"Connection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\n"
            f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Protocol: {protocol}\r\n\r\n"
        )
        self.socket.sendall(request.encode())
        status = self.reader.readline()
        headers = {}
        while (line := self.reader.readline()) not in (b"\r\n", b""):
            key, value = line.decode().split(":", 1)
            headers[key.lower()] = value.strip()
        if b"101" not in status or headers.get("sec-websocket-protocol") != protocol:
            self.close()
            raise AssertionError((status, headers))

    def close(self):
        self.reader.close()
        self.socket.close()

    def send(self, data, op=2):
        mask = secrets.token_bytes(4)
        length = len(data)
        header = bytes([0x80 | op, 0x80 | (length if length < 126 else 126)])
        if length >= 126:
            header += struct.pack("!H", length)
        self.socket.sendall(header + mask + bytes(value ^ mask[i % 4] for i, value in enumerate(data)))

    def read(self):
        first, length = self.reader.read(2)
        if length == 126:
            length = struct.unpack("!H", self.reader.read(2))[0]
        if length == 127:
            length = struct.unpack("!Q", self.reader.read(8))[0]
        return first & 15, self.reader.read(length)


@unittest.skipUnless(BINARY.is_file(), "Build the C relay with bash webproxy/build.sh first")
class RelayTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        server = TCPServer(("127.0.0.1", 0), Echo)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        self.backend = server.server_address[1]

    def relay(self, mode, prefix="", origin=None):
        return Relay(Path(self.temporary.name), mode, self.backend, prefix, origin)

    def test_public_origin_streams_responses_and_keeps_authenticated_requests_local(self):
        origin = ThreadingHTTPServer(("127.0.0.1", 0), Origin)
        threading.Thread(target=origin.serve_forever, daemon=True).start()
        self.addCleanup(origin.server_close)
        self.addCleanup(origin.shutdown)
        with self.relay("https", origin=origin.server_address[1]) as relay:
            status, _, body = relay.request("GET", "/large")
            self.assertEqual((status, body), (200, Origin.message))
            status, headers, body = relay.request("HEAD", "/large")
            self.assertEqual((status, headers["content-length"], body), (200, str(len(Origin.message)), b""))
            status, _, body = relay.request("POST", "/account?a=7", data=b"payload")
            self.assertEqual((status, body), (200, b"/account?a=7\npayload"))
            self.assertEqual(relay.request("GET", "/large", relay.create())[0], 404)

    def test_https_sequence_cursor_and_capability(self):
        with self.relay("https") as relay:
            self.assertEqual(relay.capability, "MHLEY5PmW1GWqJkSrlmJpvJUiLhBH_QKy6yKg8a0JPk")
            self.assertEqual(relay.request("GET", "/?bridge=random")[2], b"The public website")
            self.assertEqual(relay.request("GET", "/elsewhere?note=" + relay.capability)[0], 404)
            token = relay.create()
            body = frame(1, 8) + frame(2, 8, b"hello")
            self.assertEqual(relay.up(token, body + b"incomplete")[0], 404)
            self.assertEqual(relay.up(token, body)[1]["x-up-ack"], "1")
            self.assertEqual(relay.up(token, body)[0], 204)
            self.assertEqual(relay.up(token, frame(1, 4))[0], 404)
            cursor, received = 0, []
            while not any(kind == 2 for kind, _, _ in received):
                code, headers, batch = relay.down(token, cursor)
                self.assertEqual(code, 200)
                self.assertEqual(relay.down(token, cursor)[2], batch)
                received.extend(decode_batch(batch))
                cursor = int(headers["x-down-cursor"])
            self.assertIn((2, 8, b"hello"), received)
            self.assertTrue(any(kind == 4 for kind, _, _ in received))
            self.assertEqual(relay.request("DELETE", "/api/v1/session", token)[0], 204)
            self.assertEqual(relay.up(token, body)[0], 404)

    def test_https_lanes_and_path_prefix(self):
        with self.relay("https-lanes", "prefix-one") as relay:
            token = relay.create()
            self.assertEqual(relay.request("GET", "/?bridge=" + relay.capability)[0], 404)
            self.assertEqual(relay.up(token, frame(1, 12), lane=11)[0], 404)
            for stream in (11, 12):
                self.assertEqual(relay.up(token, frame(1, stream) + frame(2, stream, bytes([stream])), lane=stream)[0], 204)
            for stream in (11, 12):
                seen, cursor = [], 0
                while not any(kind == 2 for kind, _, _ in seen):
                    status, headers, batch = relay.down(token, cursor, lane=stream)
                    self.assertEqual(status, 200)
                    seen.extend(decode_batch(batch))
                    cursor = int(headers["x-down-cursor"])
                self.assertIn((2, stream, bytes([stream])), seen)
                self.assertTrue(all(item[1] == stream for item in seen))

    def test_multiplexed_websocket(self):
        with self.relay("websocket") as relay:
            token = relay.create()
            client = WebSocket(relay, "tproxy-v1." + token)
            self.addCleanup(client.close)
            client.send(frame(1, 1) + frame(2, 1, b"socket") + frame(1, 2) + frame(2, 2, b"two"))
            received = []
            while len([item for item in received if item[0] == 2]) < 2:
                opcode, payload = client.read()
                self.assertEqual(opcode, 2)
                received.extend(decode_batch(payload))
            self.assertIn((2, 1, b"socket"), received)
            self.assertIn((2, 2, b"two"), received)

    def test_websocket_lanes(self):
        with self.relay("websocket-lanes") as relay:
            token = relay.create()
            clients = [WebSocket(relay, f"tproxy-lane-v1.{token}.{stream}") for stream in (1, 2)]
            for client in clients:
                self.addCleanup(client.close)
            for stream, client in enumerate(clients, 1):
                client.send(frame(1, stream) + frame(2, stream, bytes([stream])))
            for stream, client in enumerate(clients, 1):
                received = []
                while not any(item[0] == 2 for item in received):
                    opcode, payload = client.read()
                    self.assertEqual(opcode, 2)
                    received.extend(decode_batch(payload))
                self.assertIn((2, stream, bytes([stream])), received)
                self.assertTrue(all(item[1] == stream for item in received))
            clients[0].send(frame(2, 2, b"wrong lane"))
            self.assertEqual(clients[0].read()[0], 8)
            clients[1].send(frame(2, 2, b"still running"))
            received = []
            while not any(item[0] == 2 for item in received):
                opcode, payload = clients[1].read()
                self.assertEqual(opcode, 2)
                received.extend(decode_batch(payload))
            self.assertIn((2, 2, b"still running"), received)


if __name__ == "__main__":
    unittest.main()
