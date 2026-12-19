#!/usr/bin/env python3
"""Exercise bot fill, movement, and slot reuse with ordinary game clients."""

import argparse
import importlib.util
import json
import os
from pathlib import Path
import socket
import sys
import time

import run as blood
from run import Failure, records, require


ROOT = Path(__file__).resolve().parents[2]


def load_duke_runner():
    sys.path.insert(0, str(ROOT / 'tests/rednukem-network'))
    spec = importlib.util.spec_from_file_location('duke_network_runner', ROOT / 'tests/rednukem-network/run.py')
    runner = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(runner)
    return runner


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
        probe.bind(('127.0.0.1', 0))
        return probe.getsockname()[1]


def roster(game):
    offset = len(game.text())
    game.command_text('net_status')
    text = game.text()[offset:]
    status = records(text, 'NET status ')
    require(status, f'{game.name}: missing network status')
    names = {row['slot']: row['name'] for row in records(text, 'NET scoreboard ')}
    players = {}
    for row in records(text, 'NET player '):
        if row.get('ready') == '0':
            continue
        name = row.get('name', names.get(row['slot'], '')).strip('"')
        players[row['slot']] = {'name': name,
                                'bot': row.get('bot') == '1' or name.upper().startswith('[BOT]'),
                                'position': [int(row[axis]) for axis in ('x', 'y', 'z')]}
    return {'session': status[-1], 'players': players}


def wait_roster(game, condition, description, timeout):
    deadline = time.monotonic() + timeout
    while True:
        state = roster(game)
        if condition(state):
            return state
        if time.monotonic() >= deadline:
            raise Failure(f'{game.name}: timed out waiting for {description}: {state}')
        time.sleep(0.1)


def counts(state, humans, bots):
    players = state['players'].values()
    return len(players) == humans + bots and sum(player['bot'] for player in players) == bots


def moved_horizontally(before, after):
    dx = after[0] - before[0]
    dy = after[1] - before[1]
    return dx * dx + dy * dy >= 256 * 256


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('game', choices=('nblood', 'rednukem'))
    parser.add_argument('--binary', type=Path)
    parser.add_argument('--assets', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--timeout', type=float, default=30)
    args = parser.parse_args()
    args.binary = (args.binary or ROOT / args.game).resolve()
    args.assets = args.assets.resolve()
    args.engine_data = ROOT
    args.renderer = 0
    root = args.output.resolve()
    root.mkdir(parents=True, exist_ok=False)
    require(os.environ.get('DISPLAY') or os.environ.get('SDL_VIDEODRIVER'), 'clients need an SDL video driver')

    duke = args.game == 'rednukem'
    runner = load_duke_runner() if duke else blood
    if duke:
        args.grp = next((path for path in args.assets.iterdir() if path.name.lower() == 'duke3d.grp'), None)
        require(args.grp is not None, 'supply a Duke Nukem 3D GRP')
        runner.generate(root / 'fixture')
    library = runner.build_driver(root)
    games = []
    result = {'passed': False, 'phases': {}}

    def launch_server(name, port, minimum=None):
        mode = 'deathmatch' if duke else 'bloodbath'
        command = ['-dedicated', '-server', '2', '-port', str(port), '-gametype', mode]
        if duke:
            command += ['-v1', '-l1', '-s1']
        if minimum is not None:
            command += ['-minplayers', str(minimum)]
        server = runner.Game(name, args, root, library, port, dedicated=True, launch_arguments=command)
        games.append(server)
        startup = 'NET server role=dedicated' if duke else 'Dedicated server running:'
        server.wait(lambda text: startup in text, 'dedicated startup', args.timeout)
        return server

    def join(name, port):
        game = runner.Game(name, args, root, library, port)
        games.append(game)
        if duke:
            game.wait(lambda text: 'NET content ready ' in text, 'content ready', args.timeout)
            runner.poll_status(game, lambda row: row['state'] == 'playing', 'authoritative snapshot', args.timeout)
        else:
            game.wait(lambda text: 'NET client slot=' in text, 'authoritative snapshot', args.timeout)
        return game

    def expect(game, humans, bots, label):
        result['phases'][label] = wait_roster(game, lambda state: counts(state, humans, bots), label, args.timeout)
        return result['phases'][label]

    try:
        default = launch_server('default', free_port())
        result['phases']['default-zero'] = wait_roster(default,
            lambda state: counts(state, 0, 0) and int(state['session']['tick']) >= 30,
            'no bots after startup', args.timeout)
        default.stop()

        port = free_port()
        server = launch_server('fill', port, 16)
        result['phases']['minimum-empty-at-startup'] = wait_roster(server,
            lambda state: counts(state, 0, 0) and int(state['session']['tick']) >= 30,
            'no bots before a human joins', args.timeout)

        first = join('first-client', port)
        initial = expect(server, 1, 1, 'first-human-triggers-fill-to-capacity')
        expect(first, 1, 1, 'client-sees-bot')
        bot_slot, bot = next((slot, player) for slot, player in initial['players'].items() if player['bot'])
        result['phases']['movement'] = wait_roster(server, lambda state: counts(state, 1, 1) and
            bot_slot in state['players'] and state['players'][bot_slot]['bot'] and
            moved_horizontally(bot['position'], state['players'][bot_slot]['position']),
            'bot moves horizontally', args.timeout)

        second = join('second-client', port)
        expect(server, 2, 0, 'all-human-roster')
        second.stop()
        expect(server, 1, 1, 'bot-refills-on-disconnect')
        expect(first, 1, 1, 'client-sees-refill')

        generation = int(roster(server)['session']['map_generation'])
        server.command_text('map RNET2.MAP' if duke else 'map E1M2')
        result['phases']['map-change'] = wait_roster(first, lambda state: counts(state, 1, 1) and
            int(state['session']['map_generation']) > generation and
            state['session'].get('state', 'playing') == 'playing', 'bot survives map change', args.timeout)
        first.stop()
        expect(server, 0, 0, 'last-human-leaves-and-bots-are-removed')
        rejoined = join('rejoined-client', port)
        expect(server, 1, 1, 'bots-return-on-rejoin')
        rejoined.stop()
        server.stop()
        require(all(game.process.returncode == 0 and not game.forced for game in games), 'unclean process exit')
        result['passed'] = True
    except (Failure, OSError, KeyError) as error:
        result['failure'] = str(error)
        print(error, file=sys.stderr)
    finally:
        for game in reversed(games):
            game.stop()
        result['games'] = {game.name: game.result() for game in games}
        (root / 'result.json').write_text(json.dumps(result, indent=2) + '\n')

    print(('PASS' if result['passed'] else 'FAIL') + f': {root / "result.json"}', flush=True)
    return 0 if result['passed'] else 1


if __name__ == '__main__':
    sys.exit(main())
