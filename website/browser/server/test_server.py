# SPDX-License-Identifier: GPL-2.0-or-later
"""Loopback integration tests for the standalone Python launcher."""

import base64
from http.client import HTTPConnection, parse_headers
import json
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest
from urllib.parse import urlsplit


LOCALHOST = "127.0.0.1"
WEB_ROOT = Path(__file__).resolve().parents[1]
HEADER = struct.Struct("!B4sH")
STUN_HEADER = struct.Struct("!HHI12s")
STUN_COOKIE = 0x2112A442


def packet(kind, address, payload=b""):
    host, port = address
    return HEADER.pack(kind, socket.inet_aton(host), port) + payload


class BrowserConnection:
    """A test WebSocket client for the supported binary and control frames."""

    def __init__(self, url, origin):
        endpoint = urlsplit(url)
        self.socket = socket.create_connection((endpoint.hostname, endpoint.port), timeout=3)
        self.reader = self.socket.makefile("rb")
        try:
            key = base64.b64encode(os.urandom(16)).decode("ascii")
            self.socket.sendall((
                f"GET {endpoint.path}?{endpoint.query} HTTP/1.1\r\n"
                f"Host: {endpoint.netloc}\r\nOrigin: {origin}\r\n"
                "Connection: Upgrade\r\nUpgrade: websocket\r\n"
                f"Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: {key}\r\n\r\n"
            ).encode("ascii"))
            self.status = int(self.reader.readline().split()[1])
            self.headers = parse_headers(self.reader)
        except BaseException:
            self.close()
            raise

    def close(self):
        self.reader.close()
        self.socket.close()

    def send(self, payload, opcode=2):
        length = len(payload)
        if length < 126:
            header = bytes((0x80 | opcode, 0x80 | length))
        else:
            header = struct.pack("!BBH", 0x80 | opcode, 0x80 | 126, length)
        mask = os.urandom(4)
        masked = bytes(value ^ mask[index % 4] for index, value in enumerate(payload))
        self.socket.sendall(header + mask + masked)

    def receive(self):
        flags, size = self.reader.read(2)
        if size == 126:
            size, = struct.unpack("!H", self.reader.read(2))
        return flags & 0x0F, self.reader.read(size)


class LauncherTests(unittest.TestCase):
    def start_launcher(self, config, builds=("build", "build/software")):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        web = Path(temporary.name)
        launcher = web / "serve-browser-game.py"
        shutil.copyfile(WEB_ROOT / launcher.name, launcher)
        directory_only = config.get("directoryOnly", False)
        if not directory_only:
            for asset in ("index.html", "launcher.js", "launcher.css", "server-list.json"):
                shutil.copyfile(WEB_ROOT / asset, web / asset)

            # Keep the server tests independent of Emscripten and compiled assets.
            for name in builds:
                build = web / name
                build.mkdir(parents=True, exist_ok=True)
                (build / "nblood.mjs").write_text("export default {};\n", encoding="utf-8")
                (build / "nblood.wasm").write_bytes(b"\x00asm\x01\x00\x00\x00")
        config_file = web / "test-server.json"
        config_file.write_text(json.dumps(config), encoding="utf-8")
        with socket.socket() as reservation:
            reservation.bind((LOCALHOST, 0))
            self.port = reservation.getsockname()[1]
        self.origin = f"http://{LOCALHOST}:{self.port}"

        log_path = web / "launcher.log"
        with log_path.open("w", encoding="utf-8") as log:
            process = subprocess.Popen(
                [sys.executable, str(launcher), "--port", str(self.port),
                 "--no-browser", "--config", str(config_file)],
                cwd=web, stdout=log, stderr=subprocess.STDOUT,
            )
        self.addCleanup(self.stop_launcher, process)

        deadline = time.monotonic() + 5
        while process.poll() is None and time.monotonic() < deadline:
            try:
                start_path = "/net/servers?game=blood" if directory_only else "/"
                status, _, _ = self.get(start_path)
                self.assertEqual(status, 200)
                return
            except ConnectionRefusedError:
                time.sleep(0.02)
        self.fail(f"Launcher did not start:\n{log_path.read_text(encoding='utf-8')}")

    @staticmethod
    def stop_launcher(process):
        if process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()

    def get(self, path, headers=None):
        connection = HTTPConnection(LOCALHOST, self.port, timeout=3)
        try:
            connection.request("GET", path, headers=headers or {})
            response = connection.getresponse()
            return response.status, response.headers, response.read()
        finally:
            connection.close()

    def directory(self, game):
        status, _, body = self.get(f"/net/servers?game={game}")
        self.assertEqual(status, 200)
        return json.loads(body)

    def client(self, query_or_url, origin=None, status=101):
        url = query_or_url
        if not url.startswith("ws://"):
            url = f"ws://{LOCALHOST}:{self.port}/net/udp?{url}"
        peer = BrowserConnection(url, origin or self.origin)
        self.addCleanup(peer.close)
        self.assertEqual(peer.status, status)
        return peer

    def udp_peer(self):
        udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.addCleanup(udp.close)
        udp.settimeout(3)
        udp.bind((LOCALHOST, 0))
        return udp

    def check_native_roundtrip(self, browser, native):
        address = native.getsockname()
        self.assertEqual(browser.receive(), (2, packet(2, address)))
        request = bytes(range(256))
        browser.send(packet(1, address, request))
        payload, sender = native.recvfrom(1024)
        self.assertEqual(payload, request)
        native.sendto(b"native response", sender)
        self.assertEqual(browser.receive(), (2, packet(1, address, b"native response")))

    def test_default_launcher_headers_origin_and_direct_native(self):
        self.start_launcher({})
        self.assertEqual(self.directory("blood"), {"servers": [], "directNative": True})
        for path, mime in (("/", "text/html"), ("/build/nblood.mjs", "text/javascript"),
                           ("/build/nblood.wasm", "application/wasm"), ("/server-list.json", "application/json"),
                           ("/build/software/nblood.mjs", "text/javascript"),
                           ("/build/software/nblood.wasm", "application/wasm")):
            with self.subTest(path=path):
                status, headers, _ = self.get(path)
                self.assertEqual(status, 200)
                self.assertEqual(headers.get_content_type(), mime)
                self.assertEqual(headers["Cross-Origin-Opener-Policy"], "same-origin")
                self.assertEqual(headers["Cross-Origin-Embedder-Policy"], "require-corp")

        for path in ("/", "/?v=2", "/launcher.js?v=2", "/launcher.css?v=2",
                     "/build/nblood.mjs?v=3", "/build/nblood.wasm?v=3",
                     "/build/software/nblood.mjs?v=3", "/build/software/nblood.wasm?v=3"):
            with self.subTest(path=path):
                status, headers, body = self.get(path)
                self.assertEqual(status, 200)
                self.assertEqual(headers["Cache-Control"], "no-store")
                status, _, cached_body = self.get(path, {"If-Modified-Since": headers["Last-Modified"]})
                self.assertEqual(status, 200)
                self.assertEqual(cached_body, body)

        foreign = "https://foreign.example"
        status, headers, _ = self.get("/net/servers?game=blood", {"Origin": foreign})
        self.assertEqual(status, 403)
        self.assertIsNone(headers.get("Access-Control-Allow-Origin"))
        self.client("mode=host&game=blood", origin=foreign, status=403)
        self.assertEqual(self.directory("blood")["servers"], [])

        native = self.udp_peer()
        browser = self.client(f"mode=join&game=blood&address={LOCALHOST}&port={native.getsockname()[1]}")
        self.check_native_roundtrip(browser, native)

    def test_launcher_starts_with_software_build(self):
        self.start_launcher({}, builds=("build/software",))
        self.assertEqual(self.get("/build/software/nblood.mjs")[0], 200)
        self.assertEqual(self.get("/build/nblood.mjs")[0], 404)

    def test_configured_native_server(self):
        native = self.udp_peer()
        _, port = native.getsockname()
        self.start_launcher({"native": {"blood": {"address": LOCALHOST, "port": port, "name": "Native test"}}})
        entry, = self.directory("blood")["servers"]
        url = f"ws://{LOCALHOST}:{self.port}/net/udp?mode=join&game=blood"
        self.assertEqual(entry, {"game": "blood", "name": "Native test", "address": LOCALHOST,
                                 "port": port, "joinURL": url, "hosting": "native"})
        self.check_native_roundtrip(self.client(entry["joinURL"]), native)

    def test_https_directory_only_lists_native_direct_servers_without_a_bridge(self):
        page_origin = "https://pages.example"
        direct = {"game": "blood", "name": "Direct Blood", "address": "192.0.2.10",
                  "port": 23513, "transport": "direct"}
        fallback = {"game": "duke", "name": "Direct Duke", "address": "192.0.2.11",
                    "port": 23514, "transport": "direct", "joinURL": "wss://games.example/net/udp"}
        self.start_launcher({
            "directoryOnly": True,
            "publicUrl": "https://directory.example",
            "allowedOrigins": [page_origin],
            "servers": [direct, fallback],
        })

        status, headers, body = self.get("/net/servers?game=blood", {"Origin": page_origin})
        self.assertEqual(status, 200)
        self.assertEqual(headers["Access-Control-Allow-Origin"], page_origin)
        self.assertEqual(json.loads(body), {"servers": [{**direct, "hosting": "native"}], "directNative": False})
        self.assertEqual(self.directory("duke")["servers"], [{**fallback, "hosting": "native"}])
        status, _, body = self.get("/net/servers?game=blood&format=tsv")
        self.assertEqual((status, body), (200, b"blood\tDirect Blood\t192.0.2.10\t23513\t\tnative\n"))
        self.assertEqual(self.get("/")[0], 404)
        self.client("mode=host&game=blood", origin=page_origin, status=404)
        self.client("mode=join&game=blood&address=192.0.2.10", origin=page_origin, status=404)

    def test_browser_room_native_and_web_guests(self):
        self.start_launcher({"hosting": {"bindAddress": LOCALHOST}})
        host = self.client("mode=host&game=duke&name=Co-op")
        opcode, payload = host.receive()
        self.assertEqual(opcode, 1)
        metadata = json.loads(payload)
        address = (metadata["address"], metadata["port"])
        self.assertEqual(address[0], LOCALHOST)
        self.assertEqual(host.receive(), (2, packet(2, address)))
        entry, = self.directory("duke")["servers"]
        self.assertEqual(entry["hosting"], "browser")
        self.assertEqual(entry["name"], "Co-op")
        self.assertEqual(entry["joinURL"], metadata["joinURL"])
        self.assertEqual(self.directory("blood")["servers"], [])

        native = self.udp_peer()
        native.sendto(b"native guest", address)
        self.assertEqual(host.receive(), (2, packet(1, native.getsockname(), b"native guest")))
        host.send(packet(1, native.getsockname(), b"host reply"))
        self.assertEqual(native.recvfrom(1024), (b"host reply", address))

        browser = self.client(metadata["joinURL"])
        self.assertEqual(browser.receive(), (2, packet(2, address)))
        browser.send(packet(1, address, b"browser guest"))
        opcode, payload = host.receive()
        kind, ip, port = HEADER.unpack_from(payload)
        self.assertEqual((opcode, kind, payload[HEADER.size:]), (2, 1, b"browser guest"))
        browser_address = (socket.inet_ntoa(ip), port)
        self.assertNotEqual(browser_address, native.getsockname())
        host.send(packet(1, browser_address, b"browser reply"))
        self.assertEqual(browser.receive(), (2, packet(1, address, b"browser reply")))

        host.send(struct.pack("!H", 1000), opcode=8)
        self.assertEqual(host.receive(), (8, struct.pack("!H", 1000)))
        self.assertEqual(browser.receive(), (8, struct.pack("!H", 1001) + b"Host left the match"))
        self.assertEqual(self.directory("duke")["servers"], [])
        self.client(metadata["joinURL"], status=404)

    def test_browser_room_discovers_public_endpoint_on_its_game_socket(self):
        for game in ("blood", "duke"):
            with self.subTest(game=game):
                stun = self.udp_peer()
                self.start_launcher({"hosting": {
                    "bindAddress": LOCALHOST,
                    "stunServer": f"{LOCALHOST}:{stun.getsockname()[1]}",
                }})
                host = self.client(f"mode=host&game={game}")
                opcode, payload = host.receive()
                self.assertEqual(opcode, 1)
                metadata = json.loads(payload)
                self.assertIsNone(metadata["publicEndpoint"])
                local_address = (metadata["address"], metadata["port"])
                self.assertEqual(local_address[0], LOCALHOST)
                self.assertEqual(metadata["localEndpoint"], {"address": LOCALHOST, "port": local_address[1]})
                self.assertEqual(host.receive(), (2, packet(2, local_address)))
                entry, = self.directory(game)["servers"]
                self.assertEqual((entry["address"], entry["port"]), local_address)

                request, sender = stun.recvfrom(1024)
                self.assertEqual(sender, local_address)
                message_type, length, cookie, transaction = STUN_HEADER.unpack_from(request)
                self.assertEqual((message_type, cookie), (0x0001, STUN_COOKIE))
                self.assertEqual(length, len(request) - STUN_HEADER.size)

                native = self.udp_peer()
                native.sendto(b"native guest", local_address)
                self.assertEqual(host.receive(), (2, packet(1, native.getsockname(), b"native guest")))
                host.send(packet(1, native.getsockname(), b"host reply"))
                self.assertEqual(native.recvfrom(1024), (b"host reply", local_address))

                public_ip = "93.184.216.34"
                public_port = local_address[1] % 65535 + 1
                mapped = struct.pack("!HHBBHI", 0x0020, 8, 0, 1, public_port ^ (cookie >> 16),
                                     int.from_bytes(socket.inet_aton(public_ip), "big") ^ cookie)
                stun.sendto(STUN_HEADER.pack(0x0101, len(mapped), cookie, transaction) + mapped, sender)
                opcode, payload = host.receive()
                self.assertEqual(opcode, 1)
                self.assertEqual(json.loads(payload), {
                    **metadata, "publicEndpoint": {"address": public_ip, "port": public_port},
                })

                published, = self.directory(game)["servers"]
                self.assertEqual(published, {**entry, "address": public_ip, "port": public_port})
                guest = self.client(published["joinURL"])
                self.assertEqual(guest.receive(), (2, packet(2, local_address)))
                guest.send(packet(1, local_address, b"bridge guest"))
                opcode, payload = host.receive()
                kind, _, _ = HEADER.unpack_from(payload)
                self.assertEqual((opcode, kind, payload[HEADER.size:]), (2, 1, b"bridge guest"))

                invited = self.client(f"mode=join&game={game}&address={public_ip}&port={public_port}")
                self.assertEqual(invited.receive(), (2, packet(2, local_address)))

                host.send(struct.pack("!H", 1000), opcode=8)
                self.assertEqual(host.receive(), (8, struct.pack("!H", 1000)))


if __name__ == "__main__":
    unittest.main()
