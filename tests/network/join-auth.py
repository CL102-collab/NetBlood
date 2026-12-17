#!/usr/bin/env python3
"""Check normal game joins and audit both directions for plaintext credentials."""
# SPDX-License-Identifier: GPL-2.0-only
import argparse
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True

import run as blood
from cinematics import free_port
from relay import Relay
from run import records, require

ROOT = Path(__file__).resolve().parents[2]
PASSWORD = 'join fixture correct 867401'
WRONG_PASSWORD = 'join fixture incorrect 395718'
WATCHED = (PASSWORD.encode(), WRONG_PASSWORD.encode())


def duke_harness():
    path = ROOT / 'tests/rednukem-network/run.py'
    sys.path.insert(0, str(path.parent))
    spec = importlib.util.spec_from_file_location('duke_network', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def check_joins(args, root, library, harness):
    is_duke = args.game == 'duke'
    games = []

    def start(name, port, password='', *, dedicated=False):
        if is_duke:
            game = harness.Game(name, args, root, library, port, dedicated=dedicated, password=password)
        else:
            flags = (['-dedicated', '-server', '8', '-gametype', 'bloodbath', '-map', 'E1M1'] if dedicated else
                     ['-client', '127.0.0.1'])
            flags += ['-port', str(port)]
            if password:
                flags += ['-password', password]
            game = harness.Game(name, args, root, library, dedicated=dedicated, launch_arguments=flags)
        games.append(game)
        return game

    def server(name, password=''):
        port = free_port()
        game = start(name, port, password, dedicated=True)
        marker = 'NET server role=dedicated' if is_duke else 'Dedicated server running:'
        game.wait(lambda text: marker in text and 'NET map generation=1 ' in text, 'dedicated startup', args.timeout)
        return game, port

    def players(game):
        offset = len(game.text())
        game.command_text('net_status', args.timeout)
        rows = records(game.text()[offset:], 'NET status ')
        require(rows, f'{game.name}: missing server status')
        return int(rows[-1]['players'])

    def connect(name, host, port, password='', *, rejection=None):
        audited_directions = set()
        leaked_directions = set()

        def watch(data, direction):
            # Check both directions without retaining credentials or datagrams.
            audited_directions.add(direction)
            if any(secret in data for secret in WATCHED):
                leaked_directions.add(direction)

        relay = Relay(('127.0.0.1', port), observe_datagram=watch).start()
        try:
            client = start(name, relay.port, password)
            marker = 'NET content ready ' if is_duke else 'NET client slot='
            if rejection is None:
                client.wait(lambda text: marker in text, 'successful join', args.timeout)
                host.wait(lambda text: 'NET joined slot=' in text, 'player admitted', args.timeout)
                require(players(host) == 1, f'{name}: server did not admit exactly one player')
            else:
                client.wait(lambda text: rejection in text, 'password rejection', args.timeout)
                require(marker not in client.text() and players(host) == 0,
                        f'{name}: password rejection reached gameplay')
            client.stop()
        finally:
            relay.close()
        require(audited_directions == {'client_to_server', 'server_to_client'},
                f'{name}: no bidirectional traffic to audit')
        require(not leaked_directions, f'{name}: plaintext credential appeared in {sorted(leaked_directions)}')
        print(f'{name}: join outcome and datagram audit passed', flush=True)

    try:
        protected, port = server('protected-server', PASSWORD)
        connect('missing-password', protected, port, rejection='Server password required')
        connect('wrong-password', protected, port, WRONG_PASSWORD, rejection='Incorrect server password')
        connect('correct-password', protected, port, PASSWORD)
        protected.stop()
        require(protected.process.returncode == 0 and not protected.forced, 'protected server did not exit cleanly')

        open_server, port = server('open-server')
        connect('open-server-with-configured-password', open_server, port, PASSWORD)
        open_server.stop()
        require(open_server.process.returncode == 0 and not open_server.forced, 'open server did not exit cleanly')
    finally:
        for game in reversed(games):
            game.stop()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('game', choices=('blood', 'duke'))
    parser.add_argument('--binary', type=Path)
    parser.add_argument('--assets', type=Path, required=True)
    parser.add_argument('--engine-data', type=Path, default=ROOT)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--timeout', type=float, default=45)
    args = parser.parse_args()
    is_duke = args.game == 'duke'
    args.binary = (args.binary or ROOT / ('rednukem' if is_duke else 'nblood')).resolve()
    args.assets = args.assets.resolve()
    args.engine_data = args.engine_data.resolve()
    args.renderer = 0
    harness = duke_harness() if is_duke else blood
    try:
        require(os.environ.get('DISPLAY'), 'join clients need an X11 DISPLAY')
        require(args.binary.is_file() and args.assets.is_dir(), 'supply a built binary and game assets')
        root = args.output.resolve() if args.output else Path(tempfile.mkdtemp(prefix=f'{args.game}-join-auth-'))
        if args.output:
            root.mkdir(parents=True, exist_ok=False)
        print(f'{args.game} join-auth test files are in {root}', flush=True)
        if is_duke:
            args.grp = next((path for path in args.assets.iterdir() if path.name.casefold() == 'duke3d.grp'), None)
            require(args.grp is not None, 'Duke assets must include duke3d.grp')
            harness.generate(root / 'fixture')
        library = harness.build_driver(root)
        check_joins(args, root, library, harness)
    except (RuntimeError, OSError, subprocess.SubprocessError) as error:
        print(f'FAIL: {error}', file=sys.stderr)
        return 1
    print(f'PASS: {root}', flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
