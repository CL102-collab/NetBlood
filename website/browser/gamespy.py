# SPDX-License-Identifier: GPL-2.0-or-later
"""GameSpy v0 discovery and room advertising for the local browser launcher."""

import base64
from ipaddress import IPv4Address
import json
from queue import Empty, Queue
import re
import secrets
import select
import socket
import threading
import time


# Match the native server browser's default master servers.
DEFAULT_MASTERS = (
    "master.333networks.com", "master.errorist.eu", "master.gonespy.com",
    "master-au.unrealarchive.org", "master.noccer.de", "master.newbiesplayground.net",
    "master.eatsleeput.com", "master.frag-net.com", "master.nofisto.com", "shadowmavericks.com",
)
MAX_MASTERS = 16
MAX_ENTRIES = 256
MASTER_TIMEOUT = 5
LIST_LIMIT = 32768
CACHE_TIME = 15
PROBE_TIMEOUT = 1.75
MAX_DISCOVERY_RESULT_AGE = MASTER_TIMEOUT + PROBE_TIMEOUT + CACHE_TIME
HEARTBEAT_INTERVAL = 5 * 60
STATUS_LIFETIME = 15
CHALLENGE_PREFIX = b"\\basic\\\\secure\\"
FINAL = b"\\final\\"


def load_config(config, defaults):
    if config is False:
        return (), {}, False
    if not isinstance(config, dict) or not isinstance(config.get("games", {}), dict):
        raise ValueError("Set gameSpy to false or an object with a games object")
    advertise = config.get("advertise", True)
    if type(advertise) is not bool:
        raise ValueError("Set gameSpy.advertise to true or false")
    registrations = {}
    for game, entry in {**defaults, **config.get("games", {})}.items():
        if game not in ("blood", "duke") or not isinstance(entry, dict):
            raise ValueError("GameSpy registration must be an object for blood or duke")
        name, cipher = entry.get("name"), entry.get("cipher")
        if (not isinstance(name, str) or not re.fullmatch(r"[A-Za-z0-9_]{1,20}", name)
                or not isinstance(cipher, str) or not re.fullmatch(r"[A-Za-z0-9]{6}", cipher)):
            raise ValueError(f"Set a registered GameSpy game name and six-character cipher for {game}")
        registrations[game] = (name.encode("ascii"), cipher.encode("ascii"))

    masters = config.get("masters", list(DEFAULT_MASTERS))
    if not isinstance(masters, list) or len(masters) > MAX_MASTERS:
        raise ValueError(f"Set gameSpy.masters to an array of up to {MAX_MASTERS} endpoints")
    endpoints = {}
    for value in masters:
        pattern = r"([A-Za-z0-9.-]{1,253})(?::([0-9]{1,5})(?::([0-9]{1,5}))?)?"
        match = re.fullmatch(pattern, value) if isinstance(value, str) else None
        if not match:
            raise ValueError("Use GameSpy master endpoints in host[:listPort[:heartbeatPort]] format")
        list_port, heartbeat_port = int(match[2] or 28900), int(match[3] or 27900)
        if not 1 <= list_port <= 65535 or not 1 <= heartbeat_port <= 65535:
            raise ValueError("GameSpy master ports must be between 1 and 65535")
        endpoints[(match[1].lower(), list_port, heartbeat_port)] = None
    return tuple(endpoints), registrations, advertise


def _validate(challenge, cipher):
    # GameSpy v0 enctype 0, matching netmaster::detail::validate in netmaster.cpp.
    permutation = list(range(256))
    second = 0
    for index in range(256):
        second = (second + permutation[index] + cipher[index % len(cipher)]) % 256
        permutation[index], permutation[second] = permutation[second], permutation[index]

    response = bytearray()
    first = second = 0
    for byte in challenge:
        first = (first + byte + 1) % 256
        second = (second + permutation[first]) % 256
        permutation[first], permutation[second] = permutation[second], permutation[first]
        index = (permutation[first] + permutation[second]) % 256
        response.append(byte ^ permutation[index])
    return base64.b64encode(response)


def _remaining(deadline):
    remaining = deadline - time.monotonic()
    if remaining <= 0:
        raise TimeoutError("GameSpy master timed out")
    return remaining


def _read(sock, deadline, limit, terminator=None):
    data = bytearray()
    while len(data) < limit:
        sock.settimeout(_remaining(deadline))
        chunk = sock.recv(min(2048, limit - len(data)))
        if not chunk:
            raise ValueError("Incomplete GameSpy master response")
        data.extend(chunk)
        if terminator:
            end = data.find(terminator)
            if end != -1:
                return bytes(data[:end])
    if terminator:
        raise ValueError("GameSpy master list is too large")
    return bytes(data)


def _list_endpoints(payload, allow_loopback):
    fields = payload.split(b"\\")
    if fields[0] or len(fields) % 2 != 1 or any(field != b"ip" for field in fields[1::2]):
        raise ValueError("Invalid GameSpy master list")
    endpoints = {}
    for field in fields[2::2]:
        ip, separator, port = field.partition(b":")
        if not separator or not 1 <= len(port) <= 5 or not port.isdigit() or not 1 <= int(port) <= 65535:
            continue
        try:
            address = IPv4Address(ip.decode("ascii"))
        except ValueError:
            continue
        if ((address.is_global and not address.is_multicast and not address.is_reserved)
                or (allow_loopback and address.is_loopback)):
            endpoints[(str(address), int(port))] = None
            if len(endpoints) == MAX_ENTRIES:
                break
    return tuple(endpoints)


def _query_master(master, registration, deadline):
    game, cipher = registration
    for _, _, _, _, target in socket.getaddrinfo(*master, socket.AF_INET, socket.SOCK_STREAM):
        try:
            attempt = min(deadline, time.monotonic() + 2.5)
            with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
                sock.settimeout(_remaining(attempt))
                sock.connect(target)
                greeting = _read(sock, attempt, len(CHALLENGE_PREFIX) + 6)
                if not greeting.startswith(CHALLENGE_PREFIX):
                    continue
                validation = _validate(greeting[len(CHALLENGE_PREFIX):], cipher)
                sock.settimeout(_remaining(attempt))
                sock.sendall(b"\\gamename\\" + game + b"\\enctype\\0\\validate\\" + validation
                             + b"\\list\\\\gamename\\" + game + FINAL)
                payload = _read(sock, attempt, LIST_LIMIT, FINAL)
                return _list_endpoints(payload, IPv4Address(target[0]).is_loopback)
        except (OSError, ValueError):
            continue
    return ()


def _status(reply, game, token):
    fields = reply.split(b"\\")
    if fields[0] or fields[-2:] != [b"final", b""] or len(fields) % 2 != 1:
        return None
    values = dict(zip(fields[1::2], fields[2::2]))
    if values.get(b"gamename") != game or values.get(b"echo") != token:
        return None
    players = values.get(b"numplayers", b"")
    capacity = values.get(b"maxplayers", b"")
    password = values.get(b"password", b"").lower()
    if (not 1 <= len(players) <= 3 or not players.isdigit()
            or not 1 <= len(capacity) <= 3 or not capacity.isdigit()
            or not int(players) <= int(capacity) <= 255 or int(capacity) == 0
            or password not in (b"true", b"false", b"1", b"0")):
        return None

    status = {"players": int(players), "maxPlayers": int(capacity), "passworded": password in (b"true", b"1")}
    for key, field, limit in (("name", b"hostname", 20), ("map", b"mapname", 64), ("mode", b"gametype", 32)):
        value = values.get(field, b"")
        if 0 < len(value) <= limit and all(32 <= byte <= 126 and byte != ord("^") for byte in value):
            status[key] = value.decode("ascii").strip()
    return status


def _probe(endpoints, game):
    if not endpoints:
        return []
    pending = {endpoint: secrets.token_hex(16).encode("ascii") for endpoint in endpoints}
    found = {}
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.setblocking(False)
        started = time.monotonic()
        retry = started
        deadline = started + PROBE_TIMEOUT
        while pending and time.monotonic() < deadline:
            now = time.monotonic()
            if now >= retry:
                for endpoint, token in pending.items():
                    try:
                        sock.sendto(b"\\status\\\\echo\\" + token + b"\\", endpoint)
                    except OSError:
                        continue
                retry = started + 0.5 if retry == started else deadline
            if not select.select([sock], [], [], max(0, retry - time.monotonic()))[0]:
                continue
            try:
                reply, endpoint = sock.recvfrom(4097)
            except OSError:
                continue
            token = pending.get(endpoint)
            if token is not None and len(reply) <= 4096:
                status = _status(reply, game, token)
                if status is not None:
                    address, port = endpoint
                    status.update(address=address, port=port, name=status.get("name") or f"{address}:{port}")
                    found[endpoint] = status
                    del pending[endpoint]
    return [found[endpoint] for endpoint in endpoints if endpoint in found]


class Discovery:
    def __init__(self, config):
        masters, self._registrations, _ = config
        self._masters = tuple(dict.fromkeys((host, port) for host, port, _ in masters))
        self._locks = {game: threading.Lock() for game in self._registrations}
        self._cache = {}
        # A platform DNS lookup can outlast the socket deadline.
        self._workers = threading.BoundedSemaphore(MAX_MASTERS * 2)

    def _query(self, registration):
        deadline = time.monotonic() + MASTER_TIMEOUT
        results = Queue()

        def worker(master):
            try:
                results.put(_query_master(master, registration, deadline))
            except OSError:
                results.put(())
            finally:
                self._workers.release()

        started = 0
        for master in self._masters:
            if self._workers.acquire(blocking=False):
                try:
                    threading.Thread(target=worker, args=(master,), daemon=True).start()
                except RuntimeError:
                    self._workers.release()
                    continue
                started += 1
        endpoints = {}
        for _ in range(started):
            try:
                endpoints.update(dict.fromkeys(results.get(timeout=_remaining(deadline))))
            except (Empty, TimeoutError):
                break
        return _probe(tuple(endpoints)[:MAX_ENTRIES], registration[0])

    def entries(self, game):
        if not self._masters or game not in self._registrations:
            return []
        with self._locks[game]:
            entries, expires = self._cache.get(game, ([], 0))
            if time.monotonic() >= expires:
                try:
                    entries = self._query(self._registrations[game])
                except OSError:
                    entries = []
                self._cache[game] = (entries, time.monotonic() + CACHE_TIME)
            return entries


class Advertiser:
    def __init__(self, config, stopping):
        self._masters, self._registrations, self._enabled = config
        self._stopping = stopping
        self._resolver = None
        self._lock = threading.Lock()
        self.targets = ()

    def _resolve(self):
        while not self._stopping.is_set():
            targets = []
            for host, _, port in self._masters:
                if self._stopping.is_set():
                    return
                try:
                    address = socket.getaddrinfo(host, port, socket.AF_INET, socket.SOCK_DGRAM)[0][4]
                except OSError:
                    continue
                targets.append(address)
            if targets:
                self.targets = tuple(dict.fromkeys(targets))
            self._stopping.wait(30 * 60 if targets else 30)

    def room(self, game, default_name):
        registration = self._registrations.get(game)
        if not self._enabled or not self._masters or not registration:
            return None
        with self._lock:
            if self._resolver is None:
                worker = threading.Thread(target=self._resolve, daemon=True)
                try:
                    worker.start()
                except RuntimeError:
                    return None
                self._resolver = worker
        return RoomAdvertisement(self, registration, default_name)


def _wire_text(value, limit):
    return "".join(character if " " <= character <= "~" and character not in "\\^" else " "
                   for character in value[:limit]).strip()


class RoomAdvertisement:
    def __init__(self, advertiser, registration, default_name):
        self._advertiser = advertiser
        self._game, self._cipher = registration
        self._default_name = _wire_text(default_name, 20)
        self._status = None
        self._status_until = 0
        self._endpoint = None
        self._heartbeats = {}
        self._reply_window = 0
        self._reply_count = 0
        self._replies_by_ip = {}

    def update_status(self, payload, now):
        if len(payload) > 1024:
            return None
        try:
            status = json.loads(payload.decode("utf-8"))
        except ValueError:
            return None
        if not isinstance(status, dict):
            return None
        players, capacity, passworded = (status.get(key) for key in ("players", "maxPlayers", "passworded"))
        if (type(players) is not int or type(capacity) is not int or type(passworded) is not bool
                or not 0 <= players <= capacity <= 255 or capacity == 0):
            return None
        clean = {"players": players, "maxPlayers": capacity, "passworded": passworded}
        for field, limit in (("name", 20), ("map", 64), ("mode", 32)):
            value = status.get(field)
            if not isinstance(value, str):
                return None
            clean[field] = _wire_text(value, limit)
        clean["name"] = clean["name"] or self._default_name
        self._status = clean
        self._status_until = now + STATUS_LIFETIME
        return clean

    def pump(self, udp, public_endpoint, now):
        endpoint = (public_endpoint["address"], public_endpoint["port"]) if public_endpoint else None
        if now >= self._status_until:
            endpoint = None
        if endpoint != self._endpoint:
            self._endpoint = endpoint
            self._heartbeats.clear()
        if not endpoint:
            return
        targets = self._advertiser.targets
        self._heartbeats = {target: self._heartbeats.get(target, 0) for target in targets}
        for target in targets:
            if now >= self._heartbeats[target]:
                try:
                    udp.sendto(b"\\heartbeat\\%d\\gamename\\%s" % (endpoint[1], self._game), target)
                except OSError:
                    self._heartbeats[target] = now + 5
                else:
                    self._heartbeats[target] = now + HEARTBEAT_INTERVAL

    def respond(self, udp, payload, source, now):
        if not self._endpoint or now >= self._status_until or len(payload) > 80:
            return False
        if payload.endswith(b"\0"):
            payload = payload[:-1]
        challenge = re.fullmatch(rb"\\secure\\(.{6})\\?", payload, re.DOTALL)
        echo = re.fullmatch(rb"\\status\\\\echo\\([A-Fa-f0-9]{32})\\", payload)
        if not (challenge or echo or payload in (b"\\status\\", b"\\info\\", b"\\basic\\")):
            return False

        # Match the native server's reply limits, counting all source ports together.
        if now >= self._reply_window:
            self._reply_window = now + 1
            self._reply_count = 0
            self._replies_by_ip.clear()
        count = self._replies_by_ip.get(source[0], 0)
        if self._reply_count >= 128 or count >= 8:
            return True
        self._reply_count += 1
        self._replies_by_ip[source[0]] = count + 1

        if challenge:
            reply = b"\\validate\\" + _validate(challenge[1], self._cipher) + FINAL
        else:
            status = self._status
            reply = (b"\\gamename\\%s\\location\\0\\hostname\\%s\\hostport\\%d\\gametype\\%s"
                     b"\\mapname\\%s\\numplayers\\%d\\maxplayers\\%d\\password\\%s" % (
                         self._game, status["name"].encode("ascii"), self._endpoint[1],
                         status["mode"].encode("ascii"), status["map"].encode("ascii"),
                         status["players"], status["maxPlayers"], b"True" if status["passworded"] else b"False"))
            if echo:
                reply += b"\\echo\\" + echo[1]
            reply += b"\\queryid\\1.1" + FINAL
        try:
            udp.sendto(reply, source)
        except OSError:
            pass
        return True
