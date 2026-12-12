#!/usr/bin/env python3
"""Check real SDL music output before and after a Blood server closes."""
# SPDX-License-Identifier: GPL-2.0-or-later
import argparse
import io
import json
import math
from pathlib import Path
import shutil
import socket
import struct
import sys
import tempfile
import time
import wave

from run import Failure, Game, build_driver, require


LEVEL_FREQUENCY = 700


def music_fixture():
    wav = io.BytesIO()
    with wave.open(wav, 'wb') as audio:
        audio.setparams((1, 2, 8000, 8000, 'NONE', 'not compressed'))
        audio.writeframes(b''.join(struct.pack('<h', int(9000 * math.sin(i * 2 * math.pi * LEVEL_FREQUENCY / 8000)))
                                   for i in range(8000)))
    return {'disconnect-music.ini': b'[Episode1]\nTitle=Music Test\nMap1=E1M1\n\n'
                                    b'[E1M1]\nTitle=Music Test\nSong=disconnect-level.wav\n',
            'disconnect-level.wav': wav.getvalue()}


def level_music_amplitude(game, timeout):
    pcm = game.path / 'audio.pcm'
    game.wait(lambda _: pcm.exists(), 'SDL audio capture', timeout)
    time.sleep(0.15)
    start = pcm.stat().st_size // 4 * 4
    frames = 4800  # 100 ms of 48 kHz stereo output.
    game.wait(lambda _: pcm.stat().st_size >= start + frames * 4, 'fresh SDL PCM', timeout)
    with pcm.open('rb') as capture:
        capture.seek(start)
        left = struct.unpack(f'={frames * 2}h', capture.read(frames * 4))[::2]
    omega = 2 * math.pi * LEVEL_FREQUENCY / 48000
    sine = sum(value * math.sin(omega * i) for i, value in enumerate(left))
    cosine = sum(value * math.cos(omega * i) for i, value in enumerate(left))
    return round(2 * math.hypot(sine, cosine) / frames, 1)


def main():
    repo = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, default=repo / 'nblood')
    parser.add_argument('--assets', type=Path, required=True)
    parser.add_argument('--engine-data', type=Path, default=repo)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--timeout', type=float, default=30)
    parser.add_argument('--renderer', type=int, choices=(0, 3, 4, 5), default=0)
    args = parser.parse_args()
    args.assets = args.assets.resolve()
    args.engine_data = args.engine_data.resolve()
    root = args.output.resolve() if args.output else Path(tempfile.mkdtemp(prefix='blood-disconnect-music-'))
    if args.output:
        root.mkdir(parents=True, exist_ok=False)
    source = args.binary.resolve()
    args.binary = root / 'nblood-tested'
    shutil.copy2(source, args.binary)
    library = build_driver(root)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
        probe.bind(('127.0.0.1', 0))
        port = probe.getsockname()[1]

    games = []
    result = {'passed': False, 'failures': []}
    files = music_fixture()
    options = ['-ini', 'disconnect-music.ini', '-port', str(port)]
    try:
        server = Game('server', args, root, library, dedicated=True, initial_files=files,
                      launch_arguments=['-dedicated', '-server', '8', '-gametype', 'coop', '-map=E1M1', *options])
        games.append(server)
        server.wait(lambda text: 'Dedicated server running:' in text, 'dedicated server startup', args.timeout)
        client = Game('client', args, root, library, capture_audio=True, initial_files=files,
                      launch_arguments=['-client', '127.0.0.1', *options])
        games.append(client)
        client.wait(lambda text: 'NET client slot=' in text, 'first authoritative snapshot', args.timeout)
        before = result['level_amplitude_before'] = level_music_amplitude(client, args.timeout)
        require(before > 1000, f'level music was not playing before disconnect (amplitude {before})')

        server.stop()
        require(server.process.returncode == 0 and not server.forced, 'server did not shut down cleanly')
        client.wait(lambda text: 'NET disconnected from server' in text, 'remote disconnect', args.timeout)
        after = result['level_amplitude_after'] = level_music_amplitude(client, args.timeout)
        require(after < 75, f'level music continued after server disconnect (amplitude {after})')

        # Quit from the main menu. Gameplay console binds are inactive here.
        for key in (78, 40, 28):  # SDL Page Down, Enter, Y.
            client.key(key, True)
            client.input_barrier()
            time.sleep(0.1)
            client.key(key, False)
            client.input_barrier()
        client.wait(lambda _: client.process.poll() == 0, 'client quit through the menu', args.timeout)
        result['passed'] = True
    except (Failure, OSError) as error:
        result['failures'].append(str(error))
    finally:
        for game in reversed(games):
            game.stop()
        for game in games:
            if game.process.returncode != 0 or game.forced:
                result['passed'] = False
                result['failures'].append(f'{game.name}: unclean shutdown')
        result['games'] = {game.name: game.result() for game in games}
        (root / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(('PASS' if result['passed'] else 'FAIL') + f': {root / "result.json"}', flush=True)
    for failure in result['failures']:
        print(failure, file=sys.stderr)
    return 0 if result['passed'] else 1


if __name__ == '__main__':
    sys.exit(main())
