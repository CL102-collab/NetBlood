#!/usr/bin/env python3
"""Exercise automatic dedicated-server demos with real clients and SDL playback."""
# SPDX-License-Identifier: GPL-2.0-only
import argparse
import importlib.util
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True

import run as blood
from run import Failure, records, require

ROOT = Path(__file__).resolve().parents[2]
COOP_VIEW = 14  # SDL_SCANCODE_K


def duke_harness():
    path = ROOT / 'tests/rednukem-network/run.py'
    sys.path.insert(0, str(path.parent))
    spec = importlib.util.spec_from_file_location('duke_network', path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def sample(game, timeout):
    before = len(game.text())
    game.command_text('net_status', timeout)
    output = game.text()[before:]
    rows = records(output, 'NET status ')
    require(rows, f'{game.name}: net_status produced no status')
    players = {int(row['slot']) for row in records(output, 'NET player ')}
    views = records(output, 'NET view ')
    view = views[-1]['target'] if views else rows[-1].get('view')
    return rows[-1], players, view


def wait_players(game, count, timeout, *, after_tick=0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        status, players, view = sample(game, timeout)
        if int(status['players']) == count and int(status['tick']) >= after_tick:
            return int(status['tick']), players, view
        time.sleep(0.1)
    raise Failure(f'{game.name}: timed out waiting for {count} players at or after tick {after_tick}')


def finalized(path):
    if path.stat().st_size < 24:
        return False
    with path.open('rb') as demo:
        demo.seek(-24, os.SEEK_END)
        return demo.read(4) == b'END1'


def press_coop_view(game, timeout):
    game.key(COOP_VIEW, True)
    try:
        game.input_barrier(timeout)
        time.sleep(0.15)
    finally:
        game.key(COOP_VIEW, False)
    game.input_barrier(timeout)


def start_server(name, args, root, library, harness, games, extra_args=()):
    is_duke = args.game == 'duke'
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
        probe.bind(('127.0.0.1', 0))
        port = probe.getsockname()[1]

    server_args = ['-dedicated', '-server', '8', '-port', str(port), '-recordserverdemos']
    server_args += (['-gametype', 'deathmatch', '-v1', '-l1', '-s1'] if is_duke else
                    ['-gametype', 'bloodbath'])
    server = harness.Game(name, args, root, library, dedicated=True, launch_arguments=server_args + list(extra_args))
    games.append(server)
    server.wait(lambda text: ('NET server role=dedicated' if is_duke else 'Dedicated server running:') in text,
                'dedicated startup', args.timeout)
    return server, port


def join_client(name, port, args, root, library, harness, games):
    client = harness.Game(name, args, root, library, port)
    games.append(client)
    marker = 'NET content ready ' if args.game == 'duke' else 'NET client slot='
    client.wait(lambda text: marker in text, 'client loaded the server map', args.timeout)
    return client


def disconnect(client):
    client.stop()
    require(client.process.returncode == 0 and not client.forced, f'{client.name}: failed to exit cleanly')


def check_recording(args, root, library, harness, games):
    timeout = args.timeout
    server, port = start_server('server', args, root, library, harness, games)
    extension = '.rnpd' if args.game == 'duke' else '.nbpk'

    def demos():
        return set(server.path.glob(f'auto-*{extension}'))

    def join(name, count):
        client = join_client(name, port, args, root, library, harness, games)
        return client, wait_players(server, count, timeout)

    wait_players(server, 0, timeout, after_tick=30)
    require(not demos(), 'an empty server started recording')
    first, (tick, _, _) = join('first', 1)
    wait_players(server, 1, timeout, after_tick=tick + 30)
    require(not demos(), 'one player started recording')

    second, _ = join('second', 2)
    server.wait(lambda _: len(demos()) == 1, 'one automatic demo', timeout)
    demo, = demos()
    third, (tick, roster, _) = join('third', 3)
    require(len(roster) == 3, f'expected three active player slots, got {roster}')
    wait_players(server, 3, timeout, after_tick=tick + 240)
    require(demos() == {demo} and not finalized(demo), 'a third player split or stopped the recording')

    # Drop the original perspective while two other players can still play.
    disconnect(first)
    continued_after, _, _ = wait_players(server, 2, timeout)
    wait_players(server, 2, timeout, after_tick=continued_after + 30)
    require(demos() == {demo} and not finalized(demo), 'the recording did not continue with two players')

    server.command_text('changelevel 1 2', timeout)
    server.wait(lambda text: 'NET map generation=2 ' in text, 'the second server map', timeout)
    tick, _, _ = wait_players(server, 2, timeout)
    wait_players(server, 2, timeout, after_tick=tick + 60)
    require(demos() == {demo} and not finalized(demo), 'a map change split or stopped the recording')

    disconnect(third)
    tick, _, _ = wait_players(server, 1, timeout)
    server.wait(lambda _: finalized(demo), 'demo footer below the player threshold', timeout)
    wait_players(server, 1, timeout, after_tick=tick + 30)
    require(demos() == {demo}, 'another automatic demo appeared with one player')

    _, (tick, _, _) = join('rejoin', 2)
    server.wait(lambda _: len(demos()) == 2, 'a new demo after returning to two players', timeout)
    next_demo, = demos() - {demo}
    wait_players(server, 2, timeout, after_tick=tick + 30)
    server.stop()
    require(server.process.returncode == 0 and not server.forced, 'dedicated server failed to exit cleanly')
    require('NETWORK_TEST_DEVICES windows=0 audio=0' in server.console(),
            'dedicated server opened a graphics or audio device')
    require(finalized(next_demo), 'dedicated shutdown did not finalize the second demo')
    second.stop()
    return demo, roster, continued_after


def check_recording_with_bots(args, root, library, harness, games):
    timeout = args.timeout
    server, port = start_server('bot-server', args, root, library, harness, games,
                                extra_args=['-minplayers', '2'])
    extension = '.rnpd' if args.game == 'duke' else '.nbpk'

    def demos():
        return set(server.path.glob(f'auto-*{extension}'))

    wait_players(server, 0, timeout, after_tick=30)
    require(not demos(), 'an empty server with bot fill started recording')

    first = join_client('bot-match-first', port, args, root, library, harness, games)
    tick, _, _ = wait_players(server, 2, timeout)
    server.wait(lambda _: len(demos()) == 1, 'a demo with one human and one bot', timeout)
    demo, = demos()
    wait_players(server, 2, timeout, after_tick=tick + 30)

    second = join_client('bot-match-second', port, args, root, library, harness, games)
    wait_players(server, 2, timeout)
    disconnect(first)
    tick, _, _ = wait_players(server, 2, timeout)
    wait_players(server, 2, timeout, after_tick=tick + 30)
    require(demos() == {demo} and not finalized(demo), 'a bot replacing a human split or stopped the recording')

    server.command_text('changelevel 1 2', timeout)
    server.wait(lambda text: 'NET map generation=2 ' in text, 'the second server map with bot fill', timeout)
    tick, _, _ = wait_players(server, 2, timeout)
    wait_players(server, 2, timeout, after_tick=tick + 60)
    require(demos() == {demo} and not finalized(demo), 'a map change split or stopped the recording with bot fill')

    disconnect(second)
    wait_players(server, 0, timeout)
    server.wait(lambda _: finalized(demo), 'demo footer after the last human left', timeout)
    recording = harness.inspect_demo(demo)
    snapshot_type = 7 if args.game == 'duke' else 5
    generations = {packet['generation'] for packet in recording['packets'] if packet['type'] == snapshot_type}
    require(generations == {1, 2}, f'expected snapshots on both maps with bot fill, got {generations}')

    rejoined = join_client('bot-match-rejoin', port, args, root, library, harness, games)
    wait_players(server, 2, timeout)
    server.wait(lambda _: len(demos()) == 2, 'a new demo after returning to a bot match', timeout)
    disconnect(rejoined)
    disconnect(server)


def check_playback(args, root, library, harness, games, demo, roster, continued_after):
    is_duke = args.game == 'duke'
    recording = harness.inspect_demo(demo)
    snapshots = [packet for packet in recording['packets'] if packet['type'] == (7 if is_duke else 5)]
    first, last = snapshots[0], snapshots[-1]
    require(any(packet['tick'] > continued_after and packet['generation'] == first['generation']
                for packet in snapshots), 'no new snapshots were recorded after the first player left')
    require(last['generation'] > first['generation'], 'the recording missed snapshots on the second map')
    replay = harness.Game('replay', args, root, library, playback=True)
    games.append(replay)
    replay.wait(lambda text: ('E1L1: NETWORK ROOM ONE' if is_duke else 'Level ready: map=') in text,
                'offline map for replay', args.timeout)
    replay.command_text(f'bind K "gamefunc_See_Coop_View"\nnet_playback "{demo}"', args.timeout)
    replay.wait(lambda text: ('NET content ready ' if is_duke else 'NET client slot=') in text,
                'first recorded snapshot', args.timeout)
    _, players, view = wait_players(replay, 3, args.timeout)
    require(players == roster, f'playback roster differs from the server: {players} versus {roster}')
    require(view is not None, 'playback status did not report a view target')
    initial = int(view)
    visited = {initial}
    for _ in roster:
        press_coop_view(replay, args.timeout)
        _, current, view = sample(replay, args.timeout)
        require(current == roster, 'the recorded roster changed before Co-op View could cycle')
        require(view is not None, 'playback status did not report a view target')
        visited.add(int(view))
    require(visited == roster and int(view) == initial,
            f'Co-op View visited {visited} and ended at {view}; expected {roster} and {initial}')

    if is_duke:
        replay.wait(lambda text: 'NET playback finished ' in text, 'playback end', args.timeout)
        sample(replay, args.timeout)
        installed_hash = records(replay.text(), 'NET snapshot ')[-1]['hash']
    else:
        replay.wait(lambda text: 'NET demo playback completed' in text, 'playback end', args.timeout)
        installed_hash = sample(replay, args.timeout)[0]['snapshot_hash']
    require(installed_hash == last['hash'], 'playback end differs from the final recorded snapshot')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('game', choices=('blood', 'duke'))
    parser.add_argument('--binary', type=Path)
    parser.add_argument('--assets', type=Path, required=True)
    parser.add_argument('--engine-data', type=Path, default=ROOT)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--timeout', type=float, default=30)
    args = parser.parse_args()
    is_duke = args.game == 'duke'
    args.binary = (args.binary or ROOT / ('rednukem' if is_duke else 'nblood')).resolve()
    args.assets = args.assets.resolve()
    args.engine_data = args.engine_data.resolve()
    args.renderer = 0
    harness = duke_harness() if is_duke else blood
    games = []
    try:
        require(args.binary.is_file() and args.assets.is_dir(), 'supply a built binary and game assets')
        root = args.output.resolve() if args.output else Path(tempfile.mkdtemp(prefix=f'{args.game}-server-demo-'))
        if args.output:
            root.mkdir(parents=True, exist_ok=False)
        print(f'{args.game} server demo test files are in {root}', flush=True)
        if is_duke:
            args.grp = next((path for path in args.assets.iterdir() if path.name.casefold() == 'duke3d.grp'), None)
            require(args.grp is not None, 'Duke assets must include duke3d.grp')
            harness.generate(root / 'fixture')
        library = harness.build_driver(root)
        demo, roster, continued_after = check_recording(args, root, library, harness, games)
        check_playback(args, root, library, harness, games, demo, roster, continued_after)
        check_recording_with_bots(args, root, library, harness, games)
    except (Failure, harness.Failure, OSError, subprocess.SubprocessError) as error:
        print(f'FAIL: {error}', file=sys.stderr)
        return 1
    finally:
        for game in reversed(games):
            game.stop()
    print(f'PASS: {demo}', flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
