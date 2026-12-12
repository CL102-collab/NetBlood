#!/usr/bin/env python3
"""Check that delayed snapshots do not steer locally generated Duke movement."""
# SPDX-License-Identifier: GPL-2.0-only
import argparse
import json
import math
import os
from pathlib import Path
import shutil
import socket
import struct
import sys
import tempfile
import time

from run import Failure, Game, ROOT, build_driver, generate, poll_status, require
from relay import Relay


INPUT_HEADER = struct.Struct('<4sIIIBB')
INPUT_COMMAND = struct.Struct('<IIhhiiB')
INPUT_MESSAGE = 6
FORWARD_AND_TURN_RIGHT = (1 << 0) | (1 << 5)
KEY_W = 26
KEY_T = 23


class MovementRelay(Relay):
    """Observe the client's redundant input commands without changing delivery."""
    def __init__(self, target):
        super().__init__(target)
        self.commands = {}

    def _receive(self, stream, direction):
        if direction != 'client_to_server':
            super()._receive(stream, direction)
            return

        commands = self.commands

        class Capture:
            def recvfrom(self, limit):
                data, source = stream.recvfrom(limit)
                offset = data.find(b'RNM1')
                while 0 <= offset <= len(data) - INPUT_HEADER.size:
                    _, _, _, _, kind, count = INPUT_HEADER.unpack_from(data, offset)
                    start = offset + INPUT_HEADER.size
                    end = start + count * INPUT_COMMAND.size
                    if kind == INPUT_MESSAGE and 1 <= count <= 8 and end <= len(data):
                        for seq, _, x, y, turn, _, buttons in INPUT_COMMAND.iter_unpack(data[start:end]):
                            commands[seq] = (x, y, turn, buttons)
                    offset = data.find(b'RNM1', start)
                return data, source

        super()._receive(Capture(), direction)


def check_heading(commands):
    # All fixture starts face angle 0. Forward movement should follow the yaw
    # from the previous local command even before the first turn can make a
    # 154 ms round trip. Four consecutive commands span just 100 ms at 30 Hz.
    moves = [(seq, x, y, turn) for seq, (x, y, turn, buttons) in sorted(commands.items())
             if (buttons & FORWARD_AND_TURN_RIGHT) == FORWARD_AND_TURN_RIGHT and turn > 0 and (x or y)][:4]
    require(len(moves) == 4, 'did not capture four forward-and-turn commands')
    require(moves[-1][0] - moves[0][0] == 3, 'missing initial movement commands')
    expected = 0
    samples = []
    for seq, x, y, turn in moves:
        heading = math.atan2(y, x) * 1024 / math.pi
        error = abs((heading - expected + 1024) % 2048 - 1024)
        samples.append({'sequence': seq, 'expected': expected, 'heading': heading, 'error': error})
        expected += turn / 65536
    return samples


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, default=ROOT / 'rednukem')
    parser.add_argument('--assets', type=Path, required=True)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--timeout', type=float, default=20)
    args = parser.parse_args()
    args.assets = args.assets.resolve()
    args.grp = next((path for path in args.assets.iterdir() if path.name.lower() == 'duke3d.grp'), None)
    require(args.grp is not None, 'supply a Duke Nukem 3D GRP')
    args.renderer = 0
    root = args.output.resolve() if args.output else Path(tempfile.mkdtemp(prefix='rednukem-movement-'))
    if args.output:
        root.mkdir(parents=True, exist_ok=False)
    source = args.binary.resolve()
    args.binary = root / 'rednukem-tested'
    shutil.copy2(source, args.binary)
    generate(root / 'fixture')
    library = build_driver(root)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as available:
        available.bind(('127.0.0.1', 0))
        port = available.getsockname()[1]

    games, relay = [], None
    result = {'passed': False, 'lag_ms': 77, 'jitter_ms': 11}
    try:
        server = Game('server', args, root, library, port, dedicated=True)
        games.append(server)
        server.wait(lambda text: 'NET server role=dedicated' in text, 'server startup', args.timeout)
        relay = MovementRelay(('127.0.0.1', port)).start()
        client = Game('client', args, root, library, relay.port,
                      autoexec_extra='bind T "gamefunc_Turn_Right"\nnet_fakelag 77\nnet_fakejitter 11\n')
        games.append(client)
        poll_status(client, lambda row: row['state'] == 'playing', 'client join', args.timeout)
        require(all(command in client.text() for command in ('net_fakelag 77', 'net_fakejitter 11')),
                'client-side network emulation did not load')
        os.write(client.events, f'{KEY_W} 1\n{KEY_T} 1\n'.encode())
        client.input_barrier()
        time.sleep(0.5)
        os.write(client.events, f'{KEY_W} 0\n{KEY_T} 0\n'.encode())
        client.input_barrier()
        client.stop()
        server.stop()
        for game in games:
            require(game.process.returncode == 0 and not game.forced, f'{game.name}: unclean shutdown')
        relay.close()
        commands = relay.commands
        relay = None
        result['heading'] = check_heading(commands)
        require(all(sample['error'] <= 2 for sample in result['heading']),
                'forward movement used stale yaw before the server could acknowledge the turn')
        result['passed'] = True
    except (Failure, OSError, KeyError) as error:
        result['failure'] = str(error)
        print(error, file=sys.stderr)
    finally:
        for game in reversed(games):
            game.stop()
        if relay:
            relay.close()
        result['games'] = {game.name: game.result() for game in games}
        (root / 'result.json').write_text(json.dumps(result, indent=2) + '\n')

    print(('PASS' if result['passed'] else 'FAIL') + f': {root / "result.json"}', flush=True)
    return 0 if result['passed'] else 1


if __name__ == '__main__':
    sys.exit(main())
