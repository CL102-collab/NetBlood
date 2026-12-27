#!/usr/bin/env python3
"""Verify that Duke bots complete a stock co-op level or episode on skill 3."""
# SPDX-License-Identifier: GPL-2.0-only
import argparse
import os
from pathlib import Path
import re
import runpy
import struct
import subprocess
import tempfile
import zlib


def map_checksums(group):
    # Check every loaded map against the supplied GRP, including secret levels.
    with group.open('rb') as stream:
        signature, count = struct.unpack('<12sI', stream.read(16))
        if signature != b'KenSilverman' or count > (group.stat().st_size - 16) // 16:
            raise ValueError(f'Invalid GRP directory in {group}')
        maps = {}
        for raw, size in struct.iter_unpack('<12sI', stream.read(count * 16)):
            name = raw.rstrip(b'\0').upper()
            if name.endswith(b'.MAP'):
                maps[name.decode()] = f'{zlib.crc32(stream.read(size)):08x}'
            else:
                stream.seek(size, 1)
        return maps


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--assets', type=Path, required=True)
    parser.add_argument('--map', default='E1L1')
    parser.add_argument('--episode', action='store_true', help='Follow level exits until the episode ends')
    roster = parser.add_mutually_exclusive_group()
    roster.add_argument('--players', type=int, choices=(2, 3, 4), default=4)
    roster.add_argument('--solo', action='store_true', help='One bot and a second player with zero input')
    parser.add_argument('--seed', type=int, default=101)
    parser.add_argument('--ticks', type=int, default=36000, help='Gameplay tick limit per map (default %(default)s)')
    parser.add_argument('--trace', type=int, default=150, help='Ticks between position samples, 0 to disable')
    parser.add_argument('--output', type=Path, help='New directory for logs')
    parser.add_argument('--timeout', type=int, default=600, help='Wall-clock limit in seconds')
    args = parser.parse_args()
    bots = 1 if args.solo else args.players
    args.game = 'rednukem'
    args.assets = args.assets.resolve()
    bench = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'network' / 'bot-benchmark.py'))
    options, groups = bench['engine_assets'](args)
    checksums = map_checksums(groups[0])
    first = bench['map_filename'](args.map)
    if first not in checksums or not re.fullmatch(r'E\d+L\d+\.MAP', first):
        parser.error('Choose an episode level in the supplied DUKE3D.GRP')
    if args.output:
        root = args.output.resolve()
        root.mkdir(parents=True)
    else:
        root = Path(tempfile.mkdtemp(prefix='rednukem-coop-'))
    print(f'Co-op logs in {root}', flush=True)
    command = [str(args.binary.resolve()), *options, '-botbenchmarkcoop', str(bots),
               '-botbenchmark', str(args.seed), '0', str(args.ticks), '-botbenchmarkmap', first]
    if args.episode:
        command.append('-botbenchmarkepisode')
    env = dict(os.environ, SDL_VIDEODRIVER='benchmark-no-video', SDL_AUDIODRIVER='benchmark-no-audio',
               XDG_CONFIG_HOME=str(root), XDG_DATA_HOME=str(root), NETBOT_COOP_TRACE=str(args.trace))
    with (root / 'console.log').open('wb') as log, (root / 'stderr.log').open('wb') as errors:
        subprocess.run(command, cwd=root, env=env, stdin=subprocess.DEVNULL, stdout=log, stderr=errors,
                       timeout=args.timeout, check=True)

    starts, results = [], []
    for line in (root / 'console.log').read_text(errors='replace').splitlines():
        if line.startswith('BOT_COOP_START '):
            starts.append(bench['tagged_fields'](line, 'BOT_COOP_START'))
        elif line.startswith('BOT_COOP_RESULT '):
            print(line, flush=True)
            results.append(bench['tagged_fields'](line, 'BOT_COOP_RESULT'))
    if not starts or len(starts) != len(results) or starts[0]['map'].upper() != first:
        raise AssertionError(f'Incomplete co-op run starting at {first}')
    for start, result in zip(starts, results):
        name = start['map'].upper()
        if (result['map'].upper() != name or checksums.get(name) != start['map_crc']
                or int(start['seed']) != args.seed or int(start['players']) != max(2, bots)
                or int(start['bots']) != bots or int(start['lives']) != 3
                or int(start['skill']) != 3 or not 1 <= int(result['ticks']) <= args.ticks):
            raise AssertionError(f'Invalid run for {name} with settings {start}')
        if result['outcome'] != 'win':
            raise SystemExit(f"{name} ended in {result['outcome']} after {result['ticks']} ticks")
    if args.episode and results[-1]['eog'] != '1':
        raise AssertionError('The engine did not signal the end of the episode')


if __name__ == '__main__':
    main()
