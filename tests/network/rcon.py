#!/usr/bin/env python3
"""Exercise RCON with real NBlood or Rednukem servers and graphical clients."""
# SPDX-License-Identifier: GPL-2.0-only
import argparse
import importlib.util
import os
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True

import run as blood
from run import Failure, records, require

ROOT = Path(__file__).resolve().parents[2]
JOIN_PASSWORD = 'fixture-joining-315'
RCON_PASSWORD = 'fixture remote admin 872'
PLAYER_NAMES = ('Admin Peer', 'Slot Peer', 'Named Peer')


def duke_harness():
    path = ROOT / 'tests/rednukem-network/run.py'
    sys.path.insert(0, str(path.parent))
    spec = importlib.util.spec_from_file_location('duke_network', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
        probe.bind(('127.0.0.1', 0))
        return probe.getsockname()[1]


def map_name(name):
    return Path(name).stem.casefold()


def state(server, args):
    before = len(server.text())
    vote_command = 'net_socialstatus' if args.game == 'duke' else 'vote_status'
    server.command_text(f'net_status\n{vote_command}', args.timeout)
    log = server.text()
    fresh = log[before:]
    sessions = records(fresh, 'NET status ')
    votes = records(fresh, 'NET vote active=')
    require(sessions and votes, f'{server.name}: local status did not report both session and voting state')
    status = sessions[-1]
    name = status['map'] if args.game == 'duke' else records(log, 'Dedicated level ready: map=')[-1]['map']
    players = {int(row['slot']): row for row in records(fresh, 'NET player ')}
    require(votes[-1]['active'] == '0', 'an RCON action started a player vote')
    return int(status['map_generation']), map_name(name), players


def wait_state(server, args, expected, description):
    deadline = time.monotonic() + args.timeout
    while time.monotonic() < deadline:
        current = state(server, args)
        if expected(*current):
            return current
        time.sleep(0.1)
    raise Failure(f'{server.name}: timed out waiting for {description}')


def request(client, args, command, *expected):
    before = len(client.text())
    client.command_text(f'rcon {command}', args.timeout)
    return client.wait(lambda text: all(re.search(pattern, text[before:]) for pattern in expected),
                       f'RCON reply for {command}', args.timeout)[before:]


def failed_request(client, args, command):
    text = request(client, args, command, r'\bRCON: no authenticated reply\b')
    require('OK ' not in text, f'{command}: response reported success after rejection')


def check_status(admin, args, name, roster):
    header = r'\bmap=(\S+) mode=(\S+) players=(\d+) maxplayers=(\d+)'
    entries = [re.compile(rf'\bslot={slot} name="{re.escape(player)}"', re.IGNORECASE)
               for slot, player in roster.items()]
    text = request(admin, args, 'status', r'\bOK status\b', header, *entries)
    actual_map, mode, count, maximum = re.search(header, text).groups()
    require(map_name(actual_map) == name and mode.casefold() == 'teams' and int(count) == len(roster) and int(maximum) == 8,
            f'RCON status returned unexpected server details: {actual_map}, {mode}, {count}/{maximum} players')


def check_rcon(args, root, library, harness, games):
    is_duke = args.game == 'duke'
    first_map, second_map = ('rnet1', 'rnet2') if is_duke else ('e1m1', 'e1m2')
    map_rotation = f'{first_map.upper()}.MAP\n{second_map.upper()}.MAP\n'
    rotation_path = root / 'rotation.txt'
    rotation_path.write_text(map_rotation)

    def server(name, enable=False):
        port = free_port()
        flags = ['-dedicated', '-server', '8', '-port', str(port), '-gametype', 'teams',
                 '-maplist', str(rotation_path) if is_duke else 'rotation.txt']
        if enable:
            flags += ['-rconpassword', RCON_PASSWORD]
        if is_duke:
            game = harness.Game(name, args, root, library, dedicated=True, password=JOIN_PASSWORD,
                                launch_arguments=flags)
        else:
            game = harness.Game(name, args, root, library, dedicated=True,
                                initial_files={'rotation.txt': map_rotation.encode()},
                                launch_arguments=flags + ['-password', JOIN_PASSWORD, '-mapvote', 'off'])
        games.append(game)
        marker = 'NET server role=dedicated' if is_duke else 'Dedicated server running:'
        game.wait(lambda text: marker in text and 'NET map generation=1 ' in text, 'dedicated startup', args.timeout)
        return game, port

    def join(index, port):
        name = PLAYER_NAMES[index]
        if is_duke:
            client = harness.Game(f'player-{index}', args, root, library, port, password=JOIN_PASSWORD)
        else:
            flags = ['-client', '127.0.0.1', '-port', str(port), '-password', JOIN_PASSWORD, f'-pname={name}']
            client = harness.Game(f'player-{index}', args, root, library, launch_arguments=flags)
        games.append(client)
        marker = 'NET content ready ' if is_duke else 'NET client slot='
        client.wait(lambda text: marker in text, 'player joined the server', args.timeout)
        if is_duke:
            client.command_text(f'name "{name}"', args.timeout)
        return client

    disabled, disabled_port = server('disabled')
    offline = harness.Game('offline-admin', args, root, library, playback=True)
    games.append(offline)
    offline.wait(lambda text: ('E1L1: NETWORK ROOM ONE' if is_duke else 'Level ready: map=') in text,
                 'offline map for the RCON console', args.timeout)
    offline.command_text(f'rconaddress 127.0.0.1:{disabled_port}\nrconpassword "{RCON_PASSWORD}"', args.timeout)
    failed_request(offline, args, 'restart')
    require(state(disabled, args)[:2] == (1, first_map), 'a disabled RCON server restarted')
    disabled.stop()
    require(disabled.process.returncode == 0 and not disabled.forced, 'disabled server failed to exit cleanly')

    enabled, port = server('enabled', enable=True)
    connected = None
    roster = {}
    for index, name in enumerate(PLAYER_NAMES):
        client = join(index, port)
        _, _, players = wait_state(enabled, args, lambda _generation, _map, rows: len(rows) == index + 1 and
                                   all(row.get('ready', '1') == '1' for row in rows.values()),
                                   f'{index + 1} ready players')
        slot, = players.keys() - roster.keys()
        roster[slot] = name
        if index == 0:
            connected = client

    offline.command_text(f'rconaddress 127.0.0.1:{port}\nrconpassword "{JOIN_PASSWORD}"', args.timeout)
    failed_request(offline, args, 'restart')
    require(state(enabled, args)[:2] == (1, first_map), 'the join password authorized an RCON restart')

    connected.command_text(f'rconpassword "{RCON_PASSWORD}"', args.timeout)
    check_status(connected, args, first_map, roster)
    offline.command_text(f'rconpassword "{RCON_PASSWORD}"', args.timeout)
    check_status(offline, args, first_map, roster)

    def action(command, generation, name):
        verb = command.split()[0]
        request(offline, args, command, rf'\bOK {verb}\b')
        return wait_state(enabled, args, lambda gen, current, players: gen == generation and current == name and
                          players.keys() == roster.keys() and all(row.get('ready', '1') == '1' for row in players.values()),
                          f'{command} applied on {name}')[2]

    def teammates(players):
        teams = {slot: int(data['team']) for slot, data in players.items()}
        require(set(teams.values()) == {0, 1}, 'expected players on both teams')
        return {(a, b) for a in teams for b in teams if a < b and teams[a] == teams[b]}

    original = state(enabled, args)[2]
    generation = 1 if is_duke else 2
    shuffled = action('shuffle', generation, first_map)
    require(teammates(original) != teammates(shuffled), 'RCON shuffle kept the original teammates')
    action('next', generation + 1, second_map)
    action('restart', generation + 2, second_map)
    action(f'map {first_map.upper()}.MAP', generation + 3, first_map)

    kick_slots = list(roster)[1:]
    unused_slot = next(slot for slot in range(8) if slot not in roster)
    usage_error = 'Error: Usage: kick <slot>'
    absent_error = 'Error: No connected player in that slot.'
    for target, error in ((f'"{roster[kick_slots[-1]]}"', usage_error), (f'{kick_slots[0]}x', usage_error),
                          ('99', absent_error), (str(unused_slot), absent_error)):
        request(offline, args, f'kick {target}', re.escape(error))
        require(state(enabled, args)[2].keys() == roster.keys(), f'invalid kick {target} changed the roster')

    for slot in kick_slots:
        request(offline, args, f'kick {slot}', rf'\bOK kicked slot={slot}\b')
        del roster[slot]
        wait_state(enabled, args, lambda _generation, _map, players: players.keys() == roster.keys(),
                   f'only {list(roster.values())} remaining after kick')
    check_status(offline, args, first_map, roster)

    for game in games:
        logs = game.text() + game.console()
        require(RCON_PASSWORD not in logs, f'{game.name}: the RCON password leaked to a log')
    require(JOIN_PASSWORD not in offline.text() + offline.console(), 'the rejected RCON password leaked to a log')
    log = enabled.text()
    require(not any(row['active'] == '1' for row in records(log, 'NET vote active=')) and
            not re.search(r'called a vote|NET vote result=|Vote passed|Vote failed', log, re.IGNORECASE),
            'an RCON admin action created a vote')
    enabled.stop()
    require(enabled.process.returncode == 0 and not enabled.forced, 'enabled server failed to exit cleanly')
    require('NETWORK_TEST_DEVICES windows=0 audio=0' in enabled.console(), 'dedicated server opened a device')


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
    games = []
    try:
        require(os.environ.get('DISPLAY'), 'RCON clients need an X11 DISPLAY')
        require(args.binary.is_file() and args.assets.is_dir(), 'supply a built binary and game assets')
        root = args.output.resolve() if args.output else Path(tempfile.mkdtemp(prefix=f'{args.game}-rcon-'))
        if args.output:
            root.mkdir(parents=True, exist_ok=False)
        print(f'{args.game} RCON test files are in {root}', flush=True)
        if is_duke:
            args.grp = next((path for path in args.assets.iterdir() if path.name.casefold() == 'duke3d.grp'), None)
            require(args.grp is not None, 'Duke assets must include duke3d.grp')
            harness.generate(root / 'fixture')
        library = harness.build_driver(root)
        check_rcon(args, root, library, harness, games)
    except (Failure, harness.Failure, OSError, subprocess.SubprocessError) as error:
        print(f'FAIL: {error}', file=sys.stderr)
        return 1
    finally:
        for game in reversed(games):
            game.stop()
    print(f'PASS: {root}', flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
