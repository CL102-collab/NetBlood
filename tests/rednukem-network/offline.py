#!/usr/bin/env python3
"""Check offline level changes and input demos with network commands installed."""
# SPDX-License-Identifier: GPL-2.0-only
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

from run import Game, Failure, ROOT, build_driver, generate, records, require


DEMO_DIFF_INTERVAL = 20
DEMO_TIC_COUNT_OFFSET = 28
KEY_FIRE = 13  # SDL_SCANCODE_J


def check_demo(args, root, library, games):
    recording = Game('demo-record', args, root, library, playback=True, network_options=False,
                     extra_arguments=['-r'], autoexec_extra=(
                         'bind J "gamefunc_Fire"\ndemorec_diffs 1\ndemorec_seeds 1\n'
                         f'demorec_difftics {DEMO_DIFF_INTERVAL}\n'))
    games.append(recording)
    recording.wait(lambda text: 'E1L1: NETWORK ROOM ONE' in text and 'RECORDING STARTED' in text,
                   'offline demo recording', args.timeout)
    recording.key(KEY_FIRE, True)
    time.sleep(3)
    recording.key(KEY_FIRE, False)
    recording.input_barrier()
    recording.stop()
    require(recording.process.returncode == 0 and not recording.forced, 'demo recorder did not exit cleanly')
    demo = recording.path / 'edemo001.edm'
    data = demo.read_bytes()
    require(len(data) > 1024 and data.endswith(b'EnD!'), 'demo recording was not finalized')
    # The demo counter starts at one, so the header stores one past the last tick.
    ticks = struct.unpack_from('<i', data, DEMO_TIC_COUNT_OFFSET)[0] - 1
    require(ticks > 3 * DEMO_DIFF_INTERVAL, 'recorded demo did not reach three checkpoints')

    replay = Game('demo-replay', args, root, library, network_options=False,
                  extra_arguments=['-j', str(demo.parent)], launch_arguments=['-d', f'{demo.name}:0'],
                  autoexec_extra='demoplay_diffs 1\n')
    games.append(replay)
    replay.process.wait(timeout=args.timeout)
    require(replay.process.returncode == 0, 'demo playback did not exit cleanly')
    log = replay.text()
    require(not re.search(r'demo .*is corrupt|errors opening demo', log, re.I), 'recorded demo is corrupt')
    require(re.findall(r'== demo \d+: (\d+) gametics', log) == [str(ticks)], 'demo playback lost recorded ticks')
    sync = records(log, 'DEMO sync ')
    require(len(sync) == 1 and sync[0] == {'seeds_checked': str(ticks), 'mismatches': '0', 'diffs': '1'},
            'demo playback diverged or skipped its state checkpoints')
    return sync[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, default=ROOT / 'rednukem')
    parser.add_argument('--assets', type=Path, required=True)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--timeout', type=float, default=30)
    args = parser.parse_args()
    args.assets = args.assets.resolve()
    args.grp = next(path for path in args.assets.iterdir() if path.name.lower() == 'duke3d.grp')
    args.renderer = 3
    require(os.environ.get('DISPLAY'), 'offline smoke requires DISPLAY')
    root = args.output.resolve() if args.output else Path(tempfile.mkdtemp(prefix='rednukem-offline-'))
    if args.output:
        root.mkdir(parents=True, exist_ok=False)
    source = args.binary.resolve()
    args.binary = root / 'rednukem-tested'
    shutil.copy2(source, args.binary)
    generate(root / 'fixture')
    with (root / 'fixture' / 'fixture.con').open('a') as script:
        # A late gamevar needs a bitmap that spans multiple bytes.
        for index in range(10):
            script.write(f'gamevar OFFLINEDEMO{index} 0 0\n')
        script.write('define EVENT_FIRE 15\nonevent EVENT_FIRE\naddvar OFFLINEDEMO9 1\nendevent\n')
    library = build_driver(root)
    result = {'passed': False, 'failures': [], 'binary_sha256': hashlib.sha256(args.binary.read_bytes()).hexdigest()}
    game = None
    demo_games = []
    try:
        game = Game('offline', args, root, library, playback=True, network_options=False)
        game.wait(lambda text: 'E1L1: NETWORK ROOM ONE' in text, 'offline first level', args.timeout)
        for command, marker in (('restartmap', 'E1L1: NETWORK ROOM ONE'),
                                ('changelevel 1 2', 'E1L2: NETWORK ROOM TWO'),
                                ('restartmap', 'E1L2: NETWORK ROOM TWO'),
                                ('changelevel 1 1', 'E1L1: NETWORK ROOM ONE')):
            before = game.text().count(marker)
            game.command_text(command)
            game.wait(lambda text: text.count(marker) > before, command + ': ' + marker, args.timeout)
        require('Only the server' not in game.text() and 'NET server role=' not in game.text(),
                'offline commands were routed into online authority')
        result['level_entries'] = {'first': game.text().count('E1L1: NETWORK ROOM ONE'),
                                   'second': game.text().count('E1L2: NETWORK ROOM TWO')}
        game.stop()
        require(game.process.returncode == 0 and not game.forced, 'offline process did not exit cleanly')
        result['demo_sync'] = check_demo(args, root, library, demo_games)
        result['passed'] = True
    except (Failure, OSError, subprocess.TimeoutExpired) as error:
        result['failures'].append(str(error))
    finally:
        if game is not None:
            game.stop()
            result['game'] = game.result()
        for demo_game in reversed(demo_games):
            demo_game.stop()
        result['demo_games'] = {demo_game.name: demo_game.result() for demo_game in demo_games}
        (root / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(('PASS' if result['passed'] else 'FAIL') + f': {root / "result.json"}', flush=True)
    for error in result['failures']:
        print(error, file=sys.stderr)
    return 0 if result['passed'] else 1


if __name__ == '__main__':
    sys.exit(main())
