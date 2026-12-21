# SPDX-License-Identifier: GPL-2.0-or-later
"""Serve the NetBlood browser launcher or multiplayer directory."""

import argparse
import base64
import binascii
import errno
from functools import partial
import hashlib
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from io import BytesIO
from ipaddress import IPv4Address
import json
import os
from pathlib import Path
import re
import select
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
from urllib.parse import parse_qs, urlencode, urlsplit, urlunsplit
import uuid
import webbrowser


HOST = "127.0.0.1"
DEFAULT_PORT = 8765
WEB_ROOT = Path(__file__).resolve().parent
# Windows embeddable Python omits the script directory from its import path.
sys.path.insert(0, str(WEB_ROOT))
import gamespy

BUILD_ROOTS = (WEB_ROOT / "build", WEB_ROOT / "build" / "software")
ASSET_TYPES = {
    ".css": "text/css",
    ".data": "application/octet-stream",
    ".html": "text/html",
    ".ico": "image/x-icon",
    ".js": "text/javascript",
    ".mjs": "text/javascript",
    ".png": "image/png",
    ".svg": "image/svg+xml",
    ".wasm": "application/wasm",
    ".webp": "image/webp",
}


class WebSocket:
    """Server-side RFC 6455 framing for the browser multiplayer protocol.

    The relay sets the socket timeout and calls receive from one reader.
    Control frames, partial frames, and timeouts return an empty byte string.
    Sending and closing may also be done by another thread.
    """

    MAX_PAYLOAD = 4103
    _GUID = b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
    _CLOSE_CODES = frozenset((1000, 1001, 1002, 1003, 1007, 1008, 1009,
                              1010, 1011, 1012, 1013, 1014))

    @staticmethod
    def accept_key(headers) -> str:
        fields = {}
        for name, value in headers.items():
            fields.setdefault(name.lower(), []).append(value.strip(" \t"))

        def has_token(name, token):
            return any(part.strip(" \t").lower() == token
                       for value in fields.get(name, ())
                       for part in value.split(","))

        if not (has_token("connection", "upgrade") and has_token("upgrade", "websocket")):
            raise ValueError("Expected WebSocket upgrade")
        if fields.get("sec-websocket-version") != ["13"]:
            raise ValueError("Expected WebSocket version 13")

        keys = fields.get("sec-websocket-key", ())
        if len(keys) != 1:
            raise ValueError("Expected one WebSocket key")
        try:
            key = keys[0].encode("ascii")
            decoded = base64.b64decode(key, validate=True)
        except (UnicodeEncodeError, binascii.Error) as error:
            raise ValueError("Invalid WebSocket key") from error
        if len(decoded) != 16 or base64.b64encode(decoded) != key:
            raise ValueError("Invalid WebSocket key")

        digest = hashlib.sha1(key + WebSocket._GUID).digest()
        return base64.b64encode(digest).decode("ascii")

    def __init__(self, connection):
        self.connection = connection
        self.last_pong = time.monotonic()
        self._closed = threading.Event()
        self._write_lock = threading.Lock()
        self._input = bytearray()
        self._fragments = None

    @property
    def closed(self) -> bool:
        return self._closed.is_set()

    @staticmethod
    def _frame(payload, opcode):
        length = len(payload)
        if length < 126:
            return bytes((0x80 | opcode, length)) + payload
        return struct.pack("!BBH", 0x80 | opcode, 126, length) + payload

    @staticmethod
    def _valid_close_code(code):
        return code in WebSocket._CLOSE_CODES or 3000 <= code <= 4999

    def _close_locked(self, payload=None):
        if self.closed:
            return
        self._closed.set()
        try:
            if payload is not None:
                self.connection.sendall(self._frame(payload, 8))
        except OSError:
            pass
        finally:
            try:
                self.connection.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            self.connection.close()

    def _close(self, payload=None):
        with self._write_lock:
            self._close_locked(payload)

    def send(self, payload, opcode=2) -> bool:
        if opcode not in (1, 2, 9, 10):
            raise ValueError("Invalid outgoing WebSocket opcode")
        if not isinstance(payload, (bytes, bytearray, memoryview)):
            raise TypeError("WebSocket payload must be bytes-like")
        payload = bytes(payload)
        limit = 125 if opcode >= 8 else self.MAX_PAYLOAD
        if len(payload) > limit:
            raise ValueError("Outgoing WebSocket frame too large")

        frame = self._frame(payload, opcode)
        with self._write_lock:
            if self.closed:
                return False
            try:
                self.connection.sendall(frame)
                return True
            except OSError:
                # A partially written frame cannot be retried safely.
                self._close_locked()
                return False

    def ping(self) -> bool:
        return self.send(b"", opcode=9)

    def close(self, code=1000, reason=""):
        if not isinstance(code, int) or not self._valid_close_code(code):
            raise ValueError("Invalid WebSocket close code")
        reason = reason.encode("utf-8")
        if len(reason) > 123:
            raise ValueError("WebSocket close reason too long")
        self._close(struct.pack("!H", code) + reason)

    def _read_to(self, size):
        if self.closed:
            return False
        remaining = size - len(self._input)
        if remaining <= 0:
            return True
        try:
            data = self.connection.recv(remaining)
        except (BlockingIOError, socket.timeout):
            return False
        except OSError:
            self._close()
            return False
        if not data:
            self._close()
            return False
        self._input.extend(data)
        return len(self._input) >= size

    def _handle_control(self, opcode, payload):
        if opcode == 9:
            return b"" if self.send(payload, opcode=10) else None
        if opcode == 10:
            self.last_pong = time.monotonic()
            return b""

        if len(payload) == 1:
            self.close(1002, "Invalid close frame")
            return None
        if payload:
            code = int.from_bytes(payload[:2], "big")
            if not self._valid_close_code(code):
                self.close(1002, "Invalid close code")
                return None
            try:
                payload[2:].decode("utf-8")
            except UnicodeDecodeError:
                self.close(1007, "Invalid close reason")
                return None
        self._close(payload)
        return None

    def receive(self):
        if not self._read_to(2):
            return None if self.closed else b""

        flags, length_byte = self._input[:2]
        final = bool(flags & 0x80)
        opcode = flags & 0x0F
        length_marker = length_byte & 0x7F
        control = opcode >= 8
        if (flags & 0x70 or not (length_byte & 0x80) or opcode not in (0, 1, 2, 8, 9, 10)
                or (control and (not final or length_marker > 125))):
            self.close(1002, "Invalid frame header")
            return None

        if not control and (opcode == 0) != (self._fragments is not None):
            self.close(1002, "Invalid continuation")
            return None

        extended = 0 if length_marker < 126 else 2 if length_marker == 126 else 8
        mask_offset = 2 + extended
        payload_offset = mask_offset + 4
        if not self._read_to(payload_offset):
            return None if self.closed else b""

        length = length_marker
        if extended:
            length = int.from_bytes(self._input[2:mask_offset], "big")
            minimum = 126 if extended == 2 else 65536
            if length < minimum or length >= 1 << 63:
                self.close(1002, "Invalid frame length")
                return None

        prior_size = len(self._fragments) if opcode == 0 else 0
        if length + prior_size > self.MAX_PAYLOAD:
            self.close(1009, "WebSocket message too large")
            return None
        if opcode == 1:
            self.close(1003, "Expected binary data")
            return None

        if not self._read_to(payload_offset + length):
            return None if self.closed else b""
        mask = self._input[mask_offset:payload_offset]
        payload = bytes(byte ^ mask[index & 3]
                        for index, byte in enumerate(self._input[payload_offset:]))
        self._input.clear()

        if control:
            return self._handle_control(opcode, payload)
        if opcode == 2:
            if final:
                return payload
            self._fragments = bytearray(payload)
            return b""

        self._fragments.extend(payload)
        if not final:
            return b""
        message = bytes(self._fragments)
        self._fragments = None
        return message


_RELAY_GAME_NAMES = {"blood": "Blood", "duke": "Duke Nukem 3D"}
_RELAY_MAX_ROOMS = 32
_RELAY_MAX_CONNECTIONS = 128
_RELAY_MAX_PEERS = 128
_RELAY_MAX_PACKETS_PER_SECOND = 8192
_RELAY_PEER_TIMEOUT = 120
_RELAY_MAX_DATAGRAM = 4096
_RELAY_FRAME_HEADER = struct.Struct("!B4sH")
_RELAY_SOCKET_TIMEOUT = 0.2
_RELAY_PING_INTERVAL = 30
_STUN_COOKIE = 0x2112A442
_STUN_COOKIE_BYTES = _STUN_COOKIE.to_bytes(4, "big")
_STUN_HEADER = struct.Struct("!HHI12s")
_STUN_REFRESH = 10
_STUN_EXPIRY = 30
_STUN_DEFAULT_SERVERS = tuple((name, 19302) for name in (
    "stun.l.google.com", "stun1.l.google.com", "stun2.l.google.com",
))


def _relay_join_url(origin, game, room=None, target=None):
    query = {"mode": "join", "game": game}
    if room:
        query["room"] = room
    if target:
        query["address"], query["port"] = target
    # The HTTP handler has already validated the origin.
    return f"ws{origin[4:]}/net/udp?{urlencode(query)}"


def _relay_frame(kind, address, payload=b""):
    host, port = address
    return _RELAY_FRAME_HEADER.pack(kind, socket.inet_aton(host), port) + payload


class _RelayRoom:
    def __init__(self, listing, target, public_endpoint):
        self.listing = listing
        self.target = target
        self.public_endpoint = public_endpoint or {}
        self.ended = threading.Event()

    def endpoints(self):
        endpoints = {self.target, (self.listing["address"], self.listing["port"])}
        if self.public_endpoint:
            endpoints.add((self.public_endpoint["address"], self.public_endpoint["port"]))
        return endpoints


def _is_public_ipv4(ip):
    return ip.is_global and not ip.is_multicast


def _stun_mapped_endpoint(payload, transaction):
    if len(payload) < _STUN_HEADER.size:
        return None
    kind, length, cookie, received = _STUN_HEADER.unpack_from(payload)
    if (kind != 0x0101 or length % 4 or length != len(payload) - _STUN_HEADER.size
            or cookie != _STUN_COOKIE or received != transaction):
        return None

    offset = _STUN_HEADER.size
    mapped = None
    while offset < len(payload):
        attribute, size = struct.unpack_from("!HH", payload, offset)
        offset += 4
        end = offset + ((size + 3) & ~3)
        if end > len(payload):
            return None
        if attribute == 0x0020 and size == 8 and payload[offset + 1] == 1:
            port, address = struct.unpack_from("!HI", payload, offset + 2)
            ip = IPv4Address(address ^ _STUN_COOKIE)
            port ^= _STUN_COOKIE >> 16
            if _is_public_ipv4(ip) and port:
                mapped = (str(ip), port)
        offset = end
    return mapped


class _RoomStun:
    """Discover and refresh the IPv4 mapping on a room's gameplay socket."""

    def __init__(self):
        self.endpoint = None
        self._target = None
        self._transaction = None
        self._attempts = 0
        self._next_probe = 0
        self._expires = 0

    def probe(self, udp, targets, now):
        if now >= self._expires:
            self.endpoint = None
        if not targets or now < self._next_probe:
            return

        # Keep using the last successful server and rotate on a timeout.
        index = targets.index(self._target) if self._target in targets else -1
        if self._transaction is not None or index == -1:
            index = (index + 1) % len(targets)
        self._target = targets[index]
        self._transaction = os.urandom(12)
        self._attempts = (self._attempts + 1) % len(targets)
        self._next_probe = now + (1 if self._attempts else _STUN_REFRESH)
        try:
            udp.sendto(_STUN_HEADER.pack(0x0001, 0, _STUN_COOKIE, self._transaction), self._target)
        except OSError:
            # Discovery failure leaves the local game socket available.
            pass

    def receive(self, source, payload, targets):
        if (payload[4:8] != _STUN_COOKIE_BYTES or payload[0] & 0xc0
                or (source != self._target and source not in targets)):
            return False
        if source == self._target and self._transaction is not None:
            mapped = _stun_mapped_endpoint(payload, self._transaction)
            if mapped:
                now = time.monotonic()
                self.endpoint = mapped
                self._transaction = None
                self._attempts = 0
                self._next_probe = now + _STUN_REFRESH
                self._expires = now + _STUN_EXPIRY
        return True


class Multiplayer:
    def __init__(self, config):
        self._native = config.get("native", {})
        self._external = config.get("external", [])
        self._hosting = config.get("hosting")
        self._discovery = gamespy.Discovery(config["game_spy"])
        self._changed = threading.Condition()
        self._stopping = threading.Event()
        self._advertiser = gamespy.Advertiser(config["game_spy"], self._stopping)
        self._connections = set()
        self._rooms = {}
        self._retired_endpoints = {}
        self._reserved_ports = set()
        self._host_count = 0
        self._stun_targets = ()
        self._stun_resolver = None

    def _resolve_stun_targets(self):
        while not self._stopping.is_set():
            targets = []
            for name, port in self._hosting["stun_servers"]:
                try:
                    targets.extend(result[4] for result in socket.getaddrinfo(
                        name, port, socket.AF_INET, socket.SOCK_DGRAM))
                except OSError:
                    continue
            if targets:
                self._stun_targets = tuple(dict.fromkeys(targets))
            self._stopping.wait(60 if targets else _STUN_REFRESH)

    def _start_stun_resolver(self):
        with self._changed:
            if self._stun_resolver is None:
                resolver = threading.Thread(target=self._resolve_stun_targets, daemon=True)
                try:
                    resolver.start()
                except RuntimeError:
                    return
                self._stun_resolver = resolver

    def _retire_endpoints(self, game, endpoints):
        # A discovery already in flight can cache a reply received before the room closed.
        now = time.monotonic()
        self._retired_endpoints = {key: expiry for key, expiry in self._retired_endpoints.items() if expiry > now}
        expiry = now + gamespy.MAX_DISCOVERY_RESULT_AGE
        self._retired_endpoints.update(((game, endpoint), expiry) for endpoint in endpoints)

    def list_discovered_servers(self, origin, game):
        discovered = self._discovery.entries(game)
        with self._changed:
            now = time.monotonic()
            hosted = {endpoint for (game_id, endpoint), expiry in self._retired_endpoints.items()
                      if game_id == game and expiry > now}
            for room in self._rooms.values():
                if room.listing["game"] == game:
                    hosted.update(room.endpoints())

        servers = []
        for entry in discovered:
            target = (entry["address"], entry["port"])
            if target not in hosted:
                servers.append({**entry, "game": game, "hosting": "native",
                                "joinURL": _relay_join_url(origin, game, target=target)})
        return servers

    def list_servers(self, origin, game):
        servers = [entry for entry in self._external if entry["game"] == game]
        native = self._native.get(game)
        if native:
            servers.append({
                "game": game,
                "name": native["name"],
                "address": native["address"],
                "port": native["target"][1],
                "joinURL": _relay_join_url(origin, game),
                "hosting": "native",
                **native.get("status", {}),
            })
        with self._changed:
            servers.extend({**room.listing, **room.public_endpoint} for room in self._rooms.values()
                           if room.listing["game"] == game)
        return servers

    def has_room(self, game, room):
        with self._changed:
            active = self._rooms.get(room)
            return active is not None and active.listing["game"] == game

    def close(self):
        self._stopping.set()
        with self._changed:
            self._changed.wait_for(lambda: not self._connections, timeout=1)
            connections = tuple(self._connections)
        # Each session normally sends its close frame within a select timeout.
        # Interrupt any connection that has still not finished.
        for connection in connections:
            try:
                connection.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def _bind_host(self, udp):
        for port in self._hosting["ports"]:
            if port:
                with self._changed:
                    if port in self._reserved_ports:
                        continue
                    self._reserved_ports.add(port)
            try:
                udp.bind((self._hosting["bind_address"], port))
            except OSError as error:
                with self._changed:
                    self._reserved_ports.discard(port)
                if error.errno != errno.EADDRINUSE and getattr(error, "winerror", None) != 10048:
                    raise
                continue
            return port
        return None

    def run_session(self, ws, origin, game, mode, room=None, target=None, name=None):
        host = mode == "host"
        guest_room = None
        with self._changed:
            if game not in _RELAY_GAME_NAMES or mode not in ("join", "host"):
                close_status = (1008, "Unknown game or mode")
            elif self._stopping.is_set() or len(self._connections) >= _RELAY_MAX_CONNECTIONS:
                close_status = (1013, "Service is busy")
            elif host and not self._hosting:
                close_status = (1008, "Browser hosting is disabled")
            elif host and self._host_count >= _RELAY_MAX_ROOMS:
                close_status = (1013, "No UDP ports available")
            else:
                close_status = None
                if host:
                    self._host_count += 1
                elif room:
                    guest_room = self._rooms.get(room)
                    if guest_room is None or guest_room.listing["game"] != game:
                        close_status = (1008, "Match is no longer available")
                    else:
                        target = guest_room.target
                elif target is not None:
                    # A public invite for a room on this bridge can use its local socket.
                    public_endpoint = {"address": target[0], "port": target[1]}
                    guest_room = next((active for active in self._rooms.values()
                                       if active.listing["game"] == game and active.public_endpoint == public_endpoint), None)
                    if guest_room:
                        target = guest_room.target
                else:
                    target = self._native.get(game, {}).get("target")
                    if target is None:
                        close_status = (1008, "No native server configured")
                if close_status is None:
                    self._connections.add(ws.connection)

        if close_status is not None:
            ws.close(*close_status)
            return

        udp = None
        reserved_port = None
        room_id = None
        metadata = None
        advertisement = None
        close_status = (1000, "")
        try:
            ws.connection.settimeout(_RELAY_SOCKET_TIMEOUT)
            udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            if host:
                reserved_port = self._bind_host(udp)
                if reserved_port is None:
                    ws.close(1013, "No UDP ports available")
                    return

                bind_address, bound_port = udp.getsockname()
                address = self._hosting["advertise_address"]
                room_id = str(uuid.uuid4())
                join_url = _relay_join_url(origin, game, room_id)
                if (not name or len(name) > 80
                        or not all(" " <= character <= "~" for character in name) or not name.strip()):
                    name = f"Browser {_RELAY_GAME_NAMES[game]}"
                advertised = {"address": address, "port": bound_port}
                advertisement = self._advertiser.room(game, name)
                metadata = {
                    "room": room_id, "joinURL": join_url, **advertised,
                    "localEndpoint": {"address": self._hosting["local_address"], "port": bound_port},
                    "publicEndpoint": advertised if _is_public_ipv4(IPv4Address(address)) else None,
                }
                if advertisement:
                    metadata["gameSpy"] = True
                listing = {
                    "game": game, "name": name.strip(), "address": address, "port": bound_port,
                    "joinURL": join_url, "hosting": "browser",
                }
                local = "127.0.0.1" if bind_address == "0.0.0.0" else bind_address
                with self._changed:
                    self._rooms[room_id] = _RelayRoom(listing, (local, bound_port), metadata["publicEndpoint"])
                if self._hosting["stun_servers"]:
                    self._start_stun_resolver()
                self._send_room_metadata(ws, metadata)
                ready_address = address, bound_port
            else:
                udp.connect(target)
                ready_address = target

            udp.setblocking(False)
            if ws.send(_relay_frame(2, ready_address)):
                close_status = self._relay(ws, udp, guest_room, metadata, advertisement)
        except (OSError, ValueError):
            close_status = (1011, "UDP socket error")
        finally:
            # Mark guests finished before freeing the room's port for reuse.
            with self._changed:
                finished = self._rooms.pop(room_id, None)
                if finished:
                    self._retire_endpoints(game, finished.endpoints())
                    finished.ended.set()
            if udp is not None:
                udp.close()
            ws.close(*close_status)
            with self._changed:
                self._reserved_ports.discard(reserved_port)
                self._host_count -= int(host)
                self._connections.discard(ws.connection)
                self._changed.notify_all()

    @staticmethod
    def _send_room_metadata(ws, metadata):
        return ws.send(json.dumps(metadata, separators=(",", ":")).encode("utf-8"), opcode=1)

    def _relay(self, ws, udp, guest_room, metadata, advertisement):
        host = metadata is not None
        stun = _RoomStun() if host and self._hosting["stun_servers"] else None
        fallback_endpoint = metadata["publicEndpoint"] if stun else None
        observed_endpoint = None
        active_peers = {}
        allowed = self._hosting["allowed_udp"] if host else set()
        packet_second = 0
        packets = 0
        next_ping = time.monotonic() + _RELAY_PING_INTERVAL

        def allow_packet():
            nonlocal packet_second, packets
            now = int(time.monotonic())
            if now != packet_second:
                packet_second, packets = now, 0
            packets += 1
            return packets <= _RELAY_MAX_PACKETS_PER_SECOND

        while not ws.closed:
            if self._stopping.is_set():
                return 1001, "Server stopped"
            if guest_room and guest_room.ended.is_set():
                return 1001, "Host left the match"

            now = time.monotonic()
            if stun:
                stun.probe(udp, self._stun_targets, now)
                if stun.endpoint != observed_endpoint:
                    observed_endpoint = stun.endpoint
                    endpoint = fallback_endpoint
                    if observed_endpoint:
                        mapped_address, mapped_port = observed_endpoint
                        endpoint = {"address": mapped_address, "port": mapped_port}
                    if endpoint != metadata["publicEndpoint"]:
                        with self._changed:
                            room = self._rooms[metadata["room"]]
                            if room.public_endpoint:
                                previous = (room.public_endpoint["address"], room.public_endpoint["port"])
                                self._retire_endpoints(room.listing["game"], (previous,))
                            room.public_endpoint = endpoint or {}
                        metadata["publicEndpoint"] = endpoint
                        if not self._send_room_metadata(ws, metadata):
                            break
            if advertisement:
                advertisement.pump(udp, metadata["publicEndpoint"], now)
            if now >= next_ping:
                if now - ws.last_pong >= 2 * _RELAY_PING_INTERVAL:
                    return 1001, "Connection timed out"
                ws.ping()
                next_ping = now + _RELAY_PING_INTERVAL

            readable, _, _ = select.select([ws.connection, udp], [], [], _RELAY_SOCKET_TIMEOUT)
            if ws.connection in readable:
                frame = ws.receive()
                if frame is None:
                    break
                if frame and allow_packet():
                    if advertisement and frame[0] == 3:
                        status = advertisement.update_status(frame[1:], time.monotonic())
                        if status is not None:
                            with self._changed:
                                self._rooms[metadata["room"]].listing.update(status)
                        continue
                    if (len(frame) < _RELAY_FRAME_HEADER.size
                            or len(frame) > _RELAY_FRAME_HEADER.size + _RELAY_MAX_DATAGRAM or frame[0] != 1):
                        return 1003, "Expected a UDP datagram"
                    payload = frame[_RELAY_FRAME_HEADER.size:]
                    try:
                        if host:
                            _, ip, port = _RELAY_FRAME_HEADER.unpack_from(frame)
                            address = (socket.inet_ntoa(ip), port)
                            if address in allowed or active_peers.get(address, 0) > time.monotonic():
                                udp.sendto(payload, address)
                        elif guest_room:
                            # Serialize sending with room teardown so a stale guest
                            # cannot send into a different room reusing its port.
                            with self._changed:
                                if guest_room.ended.is_set():
                                    return 1001, "Host left the match"
                                udp.send(payload)
                        else:
                            udp.send(payload)
                    except BlockingIOError:
                        pass

            if udp in readable:
                try:
                    payload, source = udp.recvfrom(_RELAY_MAX_DATAGRAM + 1)
                except BlockingIOError:
                    continue
                except (ConnectionRefusedError, ConnectionResetError):
                    if not (stun or advertisement):
                        raise
                    continue
                if stun and stun.receive(source, payload, self._stun_targets):
                    continue
                if len(payload) > _RELAY_MAX_DATAGRAM or not allow_packet():
                    continue
                if advertisement and advertisement.respond(udp, payload, source, time.monotonic()):
                    continue
                if host:
                    now = time.monotonic()
                    if source not in active_peers and len(active_peers) >= _RELAY_MAX_PEERS:
                        active_peers = {address: expiry for address, expiry in active_peers.items()
                                        if expiry > now}
                        if len(active_peers) >= _RELAY_MAX_PEERS:
                            continue
                    active_peers[source] = now + _RELAY_PEER_TIMEOUT
                if not ws.send(_relay_frame(1, source, payload)):
                    break
        return 1000, ""


def ipv4(value):
    if not isinstance(value, str):
        raise ValueError("Expected an IPv4 address")
    return str(IPv4Address(value))


def udp_port(value):
    if type(value) is not int or not 1 <= value <= 65535:
        raise ValueError("Ports must be integers between 1 and 65535")
    return value


def http_origin(value):
    url = urlsplit(value)
    if (url.scheme not in ("http", "https") or not url.hostname or url.username is not None
            or url.path not in ("", "/") or url.query or url.fragment
            or not value.isascii() or any(character.isspace() for character in value)):
        raise ValueError("Expected an HTTP(S) origin")
    name = url.hostname
    address = f"[{name}]" if ":" in name else name
    port = url.port
    if port is not None and port != (443 if url.scheme == "https" else 80):
        address = f"{address}:{udp_port(port)}"
    return f"{url.scheme}://{address}"


def websocket_url(value):
    url = urlsplit(value)
    if (url.scheme not in ("ws", "wss") or not url.hostname or url.username is not None
            or url.fragment or not value.isascii() or any(character.isspace() for character in value)):
        raise ValueError("Expected a WebSocket URL")
    if url.port is not None:
        udp_port(url.port)
    return urlunsplit(url)


def display_name(value, default):
    if (isinstance(value, str) and 1 <= len(value) <= 80 and value.strip()
            and all(" " <= character <= "~" for character in value)):
        return value.strip()
    return default


def server_status(entry):
    status = {}
    for field in ("map", "mode"):
        value = display_name(entry.get(field), "")
        if value:
            status[field] = value
    for field in ("players", "maxPlayers"):
        value = entry.get(field)
        if type(value) is int and 0 <= value <= 255:
            status[field] = value
    if isinstance(entry.get("passworded"), bool):
        status["passworded"] = entry["passworded"]
    return status


def default_room_address():
    # A UDP connect selects a local interface without sending a packet.
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            probe.connect(("192.0.2.1", 9))
            return probe.getsockname()[0]
    except OSError:
        return HOST


def stun_servers(value):
    if value == "auto":
        return _STUN_DEFAULT_SERVERS
    if value == "off":
        return ()
    pattern = r"([a-zA-Z0-9.-]{1,253})(?::([0-9]{1,5}))?"
    match = re.fullmatch(pattern, value) if isinstance(value, str) else None
    if not match:
        raise ValueError("Set hosting.stunServer to auto, off, or a hostname or IPv4 address with an optional port")
    name, port = match.groups()
    return ((name, udp_port(int(port)) if port else 3478),)


def load_config(path, port_override):
    config = json.loads(path.read_text(encoding="utf-8-sig")) if path else {}
    directory_only = config.get("directoryOnly", False)
    if type(directory_only) is not bool:
        raise ValueError("directoryOnly must be true or false")
    listen = ipv4(config.get("listenAddress", HOST))
    configured_port = udp_port(config.get("listenPort", DEFAULT_PORT))
    port = configured_port if port_override is None else udp_port(port_override)
    origin = http_origin(config["publicUrl"]) if config.get("publicUrl") else None
    loopback_suffix = "" if configured_port == 80 else f":{configured_port}"
    if origin in (f"http://{HOST}{loopback_suffix}", f"http://localhost{loopback_suffix}"):
        origin = None  # The old sample's loopback publicUrl was the local service itself.
    if not origin and not IPv4Address(listen).is_loopback:
        raise ValueError("Set publicUrl when exposing HTTP outside loopback")

    game_spy = ((), {}, False)
    discovery_config = config.get("gameSpy", {})
    if not directory_only and not origin and discovery_config is not False:
        defaults_path = WEB_ROOT / "server" / "gamespy-defaults.json"
        defaults = json.loads(defaults_path.read_text(encoding="utf-8")) if defaults_path.is_file() else {}
        game_spy = gamespy.load_config(discovery_config, defaults)

    def endpoint(entry):
        return ipv4(entry["address"]), udp_port(entry["port"])

    native = {}
    external = []
    for game, entry in ({} if directory_only else config.get("native", {})).items():
        if game not in _RELAY_GAME_NAMES:
            raise ValueError(f"Unknown game {game}")
        target = endpoint(entry)
        native[game] = {
            "target": target,
            "name": display_name(entry.get("name"), f"Native {_RELAY_GAME_NAMES[game]}"),
            "address": ipv4(entry.get("advertiseAddress", target[0])),
            "status": server_status(entry),
        }
    for entry in config.get("servers", []):
        game = entry["game"]
        if game not in _RELAY_GAME_NAMES:
            raise ValueError(f"Unknown game {game}")
        address, game_port = endpoint(entry)
        listing = {
            "game": game, "address": address, "port": game_port, "hosting": "native",
            "name": display_name(entry.get("name"), f"Native {_RELAY_GAME_NAMES[game]}"),
            **server_status(entry),
        }
        if "transport" in entry:
            if entry["transport"] != "direct":
                raise ValueError("Native server transport must be 'direct'")
            listing["transport"] = "direct"
        if "joinURL" in entry:
            listing["joinURL"] = websocket_url(entry["joinURL"])
        if "transport" not in listing and "joinURL" not in listing:
            raise ValueError("A native server listing needs transport 'direct' or a WebSocket joinURL")
        external.append(listing)

    hosting = False if directory_only else config.get("hosting", {})
    if hosting is not None and hosting is not False:
        bind = ipv4(hosting.get("bindAddress", "0.0.0.0"))
        local_address = default_room_address() if bind == "0.0.0.0" else bind
        advertise = hosting.get("advertiseAddress")
        default_stun = "off" if advertise is not None or IPv4Address(bind).is_loopback else "auto"
        if advertise is None:
            advertise = local_address
        advertise = ipv4(advertise)
        if advertise == "0.0.0.0":
            raise ValueError("Set hosting.advertiseAddress to a reachable IPv4 address")
        ports = [0]
        if "portRange" in hosting:
            start, end = map(udp_port, hosting["portRange"])
            if not 0 <= end - start < 256:
                raise ValueError("hosting.portRange must contain 1–256 ports")
            ports = list(range(start, end + 1))
        hosting = {
            "bind_address": bind, "local_address": local_address, "advertise_address": advertise, "ports": ports,
            "allowed_udp": {endpoint(entry) for entry in hosting.get("allowedUdp", [])},
            "stun_servers": stun_servers(hosting.get("stunServer", default_stun)),
        }

    return (listen, port), {
        "origin": origin, "allowed_origins": {http_origin(value) for value in config.get("allowedOrigins", [])},
        "native": native, "external": external, "hosting": hosting, "directory_only": directory_only,
        "game_spy": game_spy,
    }


def resolve_native_target(address, port):
    if not address or len(address) > 253 or not re.fullmatch(r"[a-zA-Z0-9.-]+", address):
        raise ValueError("Enter a native hostname or IPv4 address")
    game_port = udp_port(int(port))
    targets = socket.getaddrinfo(address, game_port, socket.AF_INET, socket.SOCK_DGRAM)
    target = targets[0][4]
    number = IPv4Address(target[0])
    if number.is_unspecified or number.is_multicast or number == IPv4Address("255.255.255.255"):
        raise ValueError("Enter a unicast native server address")
    return target


class GameRequestHandler(SimpleHTTPRequestHandler):
    extensions_map = {**SimpleHTTPRequestHandler.extensions_map, **ASSET_TYPES}
    protocol_version = "HTTP/1.1"
    serving_static_asset = False
    # After an upgrade the WebSocket reader works directly on the same socket.
    rbufsize = 0

    def end_headers(self):
        self.send_header("Cross-Origin-Opener-Policy", "same-origin")
        self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
        self.send_header("X-Content-Type-Options", "nosniff")
        if self.serving_static_asset:
            self.send_header("Cache-Control", "no-store")
        super().end_headers()

    def send_head(self):
        if self.path.partition("?")[0] == "/net/servers":
            return self.send_directory()
        if self.server.directory_only:
            self.send_error(404)
            return None

        try:
            target = Path(self.translate_path(self.path)).resolve()
            if target == WEB_ROOT:
                target = (WEB_ROOT / "index.html").resolve()
        except (OSError, RuntimeError, ValueError):
            self.send_error(404)
            return None

        # The web files live beside the multiplayer service's configuration.
        if (target.parent not in (WEB_ROOT, *BUILD_ROOTS)
                or target.name.startswith(".")
                or target.suffix not in ASSET_TYPES
                or not target.is_file()):
            self.send_error(404)
            return None

        self.serving_static_asset = True
        try:
            # Extracted releases can have identical file timestamps.
            del self.headers["If-Modified-Since"]
            return super().send_head()
        finally:
            self.serving_static_asset = False

    def local_origin(self):
        port = self.server.server_port
        suffix = "" if port == 80 else f":{port}"
        host = self.headers.get("Host", "").lower()
        if host in (f"{HOST}{suffix}", f"localhost{suffix}"):
            return f"http://{host}"
        return None

    def route_origin(self, require_origin):
        local = self.local_origin()
        advertised = self.server.public_origin or local
        if not advertised:
            self.send_error(400, "Set publicUrl for non-local access")
            return None
        supplied = self.headers.get("Origin")
        if ((supplied or require_origin) and supplied not in (advertised, local)
                and supplied not in self.server.allowed_origins):
            self.send_error(403, "Origin not allowed")
            return None
        if require_origin and not supplied:
            self.send_error(403, "Origin required")
            return None
        return advertised

    def can_join_native(self):
        local = self.local_origin()
        return (not self.server.directory_only and not self.server.public_origin and local is not None
                and self.headers.get("Origin", local) == local
                and IPv4Address(self.client_address[0]).is_loopback)

    def query_values(self):
        query = self.path.partition("?")[2]
        if len(query) > 4096:
            raise ValueError("Request query is too long")
        values = parse_qs(query, keep_blank_values=True)
        if any(len(value) != 1 for value in values.values()):
            raise ValueError("Repeated request parameter")
        return {key: value[0] for key, value in values.items()}

    def send_directory(self):
        origin = self.route_origin(require_origin=False)
        if not origin:
            return None
        try:
            query = self.query_values()
            game = query.get("game")
            if game not in _RELAY_GAME_NAMES:
                raise ValueError("Unknown game")
        except ValueError as error:
            self.send_error(400, str(error))
            return None
        local = self.can_join_native()
        multiplayer = self.server.multiplayer
        servers = (multiplayer.list_discovered_servers(origin, game) if local
                   else multiplayer.list_servers(origin, game))
        if query.get("format") == "tsv":
            fields = ("game", "name", "address", "port", "joinURL", "hosting")
            body = "".join("\t".join(str(entry.get(key, "")) for key in fields) + "\n" for entry in servers)
            content_type = "text/tab-separated-values"
        else:
            body = json.dumps({"servers": servers, "directNative": local},
                              separators=(",", ":"))
            content_type = "application/json"
        data = body.encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", content_type + "; charset=utf-8")
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Vary", "Origin")
        if self.headers.get("Origin"):
            self.send_header("Access-Control-Allow-Origin", self.headers["Origin"])
        self.end_headers()
        return BytesIO(data)

    def do_GET(self):
        if self.path.partition("?")[0] != "/net/udp":
            super().do_GET()
            return
        if self.server.directory_only:
            self.send_error(404)
            return

        origin = self.route_origin(require_origin=True)
        if not origin:
            return
        try:
            query = self.query_values()
            game, mode = query.get("game"), query.get("mode")
            if game not in _RELAY_GAME_NAMES or mode not in ("host", "join"):
                raise ValueError("Unknown game or mode")
            accept = WebSocket.accept_key(self.headers)
        except ValueError as error:
            self.send_error(400, str(error))
            return

        room = query.get("room")
        target = None
        if mode == "host":
            if not self.server.hosting:
                self.send_error(404, "Browser hosting is disabled")
                return
        elif room:
            if not self.server.multiplayer.has_room(game, room):
                self.send_error(404, "Match is no longer available")
                return
        elif "address" in query:
            if not self.can_join_native():
                self.send_error(403, "Direct native joins require the local launcher")
                return
            try:
                target = resolve_native_target(query["address"], query.get("port", "23513"))
            except (OSError, ValueError):
                self.send_error(400, "Could not resolve the native server address or port")
                return
        elif game not in self.server.native:
            self.send_error(404, "No native server configured")
            return

        self.close_connection = True
        self.send_response(101)
        self.send_header("Connection", "Upgrade")
        self.send_header("Upgrade", "websocket")
        self.send_header("Sec-WebSocket-Accept", accept)
        self.end_headers()
        self.server.multiplayer.run_session(WebSocket(self.connection), origin, game, mode,
                                            room=room, target=target, name=query.get("name"))


class LocalGameServer(ThreadingHTTPServer):
    # Avoid sharing an already occupied port on Windows.
    allow_reuse_address = os.name != "nt"

    def __init__(self, address, config):
        self.public_origin = config["origin"]
        self.allowed_origins = config["allowed_origins"]
        self.native = config["native"]
        self.hosting = config["hosting"]
        self.directory_only = config["directory_only"]
        self.multiplayer = Multiplayer(config)
        super().__init__(address, partial(GameRequestHandler, directory=str(WEB_ROOT)))

    def server_close(self):
        self.multiplayer.close()
        super().server_close()


def chromium_executables():
    if os.name == "nt":
        installations = (
            ("chrome.exe", "Google/Chrome/Application/chrome.exe"),
            ("chromium.exe", "Chromium/Application/chrome.exe"),
            ("msedge.exe", "Microsoft/Edge/Application/msedge.exe"),
        )
        for name, suffix in installations:
            executable = shutil.which(name)
            if executable:
                yield executable
            for variable in ("LOCALAPPDATA", "ProgramW6432", "ProgramFiles", "ProgramFiles(x86)"):
                base = os.environ.get(variable)
                if base and (Path(base) / suffix).is_file():
                    yield str(Path(base) / suffix)
    else:
        for name in ("google-chrome", "google-chrome-stable", "chromium", "chromium-browser",
                     "microsoft-edge", "microsoft-edge-stable"):
            executable = shutil.which(name)
            if executable:
                yield executable


def open_browser(url):
    if sys.platform == "darwin":
        for app in ("Google Chrome", "Chromium", "Microsoft Edge"):
            result = subprocess.run(["/usr/bin/open", "-a", app, url],
                                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if result.returncode == 0:
                return True
    else:
        for executable in chromium_executables():
            try:
                subprocess.Popen(
                    [executable, url],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    start_new_session=os.name != "nt",
                    creationflags=subprocess.DETACHED_PROCESS if os.name == "nt" else 0,
                )
                return True
            except OSError:
                continue
    return webbrowser.open(url)


def launch_browser(url):
    try:
        if open_browser(url):
            return
    except (OSError, webbrowser.Error):
        pass
    print("Could not open the browser automatically. Open the URL above in Chrome or Edge.",
          file=sys.stderr, flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, help=f"local HTTP port (default: {DEFAULT_PORT})")
    parser.add_argument("--config", type=Path, help="multiplayer settings (default: server/server.json if present)")
    parser.add_argument("--no-browser", action="store_true", help="serve the game without opening a browser")
    args = parser.parse_args()

    config_path = args.config
    if config_path is None:
        default_config = WEB_ROOT / "server" / "server.json"
        if default_config.is_file():
            config_path = default_config
    try:
        address, config = load_config(config_path, args.port)
    except (OSError, AttributeError, KeyError, TypeError, ValueError) as error:
        parser.error(f"Could not load server settings: {error}")
    if not config["directory_only"] and (not (WEB_ROOT / "index.html").is_file() or not any(
        (build / f"{game}.mjs").is_file() and (build / f"{game}.wasm").is_file()
        for build in BUILD_ROOTS for game in ("nblood", "rednukem")
    )):
        parser.error(f"Browser build files are missing in {WEB_ROOT}. Run make PLATFORM=WEB web "
                     "and make PLATFORM=WEB NOOPENGL=1 web first.")
    try:
        server = LocalGameServer(address, config)
    except OSError as error:
        parser.exit(1, f"Could not start the server on {address[0]}:{address[1]}: {error}\n")

    with server:
        origin = config["origin"] or f"http://{address[0]}:{address[1]}"
        if config["directory_only"]:
            print(f"NetBlood directory is ready at {origin}/net/servers?game=blood", flush=True)
        else:
            # Bypass launcher pages cached by bundles that predate no-store.
            url = origin + "/?v=2"
            print(f"NetBlood is ready at {url}", flush=True)
        print("Press Ctrl+C to stop the server.", flush=True)
        try:
            if not args.no_browser and not config["directory_only"]:
                threading.Thread(target=launch_browser, args=(url,), daemon=True).start()
            server.serve_forever()
        except KeyboardInterrupt:
            print("\nServer stopped.", flush=True)


if __name__ == "__main__":
    main()
