#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise GameSpy list framing and direct game queries using only loopback."""

from concurrent.futures import ThreadPoolExecutor
import re
import socket
import subprocess
import sys
import time


def check_browser(binary, game_id, cipher, validation, hostname, expected_name):
    identity = b"\\gamename\\" + game_id.encode("ascii")
    with (
        socket.socket() as master,
        socket.socket() as silent,
        socket.socket(type=socket.SOCK_DGRAM) as game,
        socket.socket(type=socket.SOCK_DGRAM) as other_sender,
    ):
        for service in (master, silent, game, other_sender):
            service.bind(("127.0.0.1", 0))
            service.settimeout(8)
        master.listen(1)
        silent.listen(1)
        endpoint = "127.0.0.1:" + str(game.getsockname()[1])
        masters = ",".join("127.0.0.1:" + str(service.getsockname()[1]) for service in (silent, master))

        def list_master():
            with master.accept()[0] as client:
                client.settimeout(3)
                client.sendall(b"\\basic\\\\sec")
                time.sleep(0.03)
                client.sendall(b"ure\\ABCDEF")
                request = bytearray()
                while len(request) < 1024 and not request.endswith(b"\\final\\"):
                    chunk = client.recv(128)
                    if not chunk:
                        break
                    request.extend(chunk)
                expected = identity + b"\\enctype\\0\\validate\\" + validation + b"\\list\\" + identity + b"\\final\\"
                if request != expected:
                    raise AssertionError(f"Unexpected list request {request!r}")

                entry = b"\\ip\\" + endpoint.encode("ascii")
                client.sendall(b"\\ip\\256.0.0.127:20005" + entry + entry + b"\\fi")
                time.sleep(0.03)
                client.sendall(b"nal\\")

        def silent_master():
            with silent.accept()[0] as client:
                client.settimeout(8)
                if client.recv(1):
                    raise AssertionError("Browser sent a request before the challenge")

        def game_server():
            query, address = game.recvfrom(1024)
            match = re.fullmatch(rb"\\status\\\\echo\\([a-f0-9]{32})\\", query)
            if not match:
                raise AssertionError(f"Unexpected status query {query!r}")
            nonce = match.group(1)
            prefix = identity + b"\\gametype\\Co-op\\mapname\\"
            suffix = b"\\numplayers\\2\\maxplayers\\16\\password\\True\\echo\\"
            end = b"\\queryid\\1.1\\final\\"
            other_sender.sendto(prefix + b"WRONG-SOURCE" + suffix + nonce + end, address)
            game.sendto(prefix + b"WRONG-NONCE" + suffix + b"0" * 32 + end, address)
            game.sendto(b"\\gamename\\other_game\\gametype\\Co-op\\mapname\\WRONG-GAME" + suffix + nonce + end, address)
            time.sleep(0.03)
            game.sendto(prefix + b"E1M1" + hostname + suffix + nonce + end, address)

        with ThreadPoolExecutor(3) as executor:
            tasks = [executor.submit(action) for action in (list_master, silent_master, game_server)]
            result = subprocess.run([binary, game_id, cipher, masters, endpoint, expected_name], timeout=10)
            for task in tasks:
                task.result()
            result.check_returncode()
    print(f"Master browser loopback test passed for {game_id} with hostname field {hostname!r}")


if __name__ == "__main__":
    check_browser(sys.argv[1], "blood_stage", "K7Zq2w", b"PVMirzNn",
                  b"\\hostname\\Copper Foundry Arena", "Copper Foundry Arena")
    check_browser(sys.argv[1], "rnstage", "P7xQ2D", b"xOx3vtU2", b"", "")
    check_browser(sys.argv[1], "rnstage", "P7xQ2D", b"xOx3vtU2", b"\\hostname\\^1Colored", "")
