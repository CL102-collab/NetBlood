#!/usr/bin/env python3
"""Exercise Duke bot hazard routing with a Rednukem benchmark binary and Atomic Edition assets."""
# SPDX-License-Identifier: GPL-2.0-only
import argparse
import os
from pathlib import Path
import re
import runpy
import struct
import tempfile

from fixtures import SECTOR, SPRITE, WALL


def crossing_map(ledge_height, bank_height):
    # Three adjoining rectangles (ledge, slime, bank) and an isolated opponent.
    rooms = [(0, 2048, ledge_height), (2048, 4096, 0), (4096, 8192, bank_height), (-10240, -8192, 0)]
    data = bytearray(struct.pack('<iiiihhH', 7, 1024, 1024, -(ledge_height + 40) << 8, 0, 0, len(rooms)))
    for i, (_, _, height) in enumerate(rooms):
        data += SECTOR.pack(i * 4, 4, -192 << 8, -height << 8, 0, 0, 80, 0, 8, 0, 0, 0,
                            200 if i == 1 else 89, 0, 8, 0, 0, 0, 0, 0, 0, 0, -1)
    data += struct.pack('<H', len(rooms) * 4)
    links = {1: 7, 7: 1, 5: 11, 11: 5}
    for i, (left, right, _) in enumerate(rooms):
        corners = [(left, 0), (right, 0), (right, 2048), (left, 2048)]
        for j, (x, y) in enumerate(corners):
            link = links.get(i * 4 + j, -1)
            data += WALL.pack(x, y, i * 4 + (j + 1) % 4, link, link // 4, 0,
                              1, 0, 8, 0, 16, 16, 0, 0, 0, 0, -1)
    # Keep the second bot out of sight. A shotgun on the far bank is the only goal.
    data += struct.pack('<H', 3)
    for sector, x, tile in [(0, 1024, 1405), (3, -9216, 1405), (2, 5632, 28)]:
        data += SPRITE.pack(x, 1024, -rooms[sector][2] << 8, 0, tile, 0, 0, 32, 0, 32, 32, 0, 0,
                            sector, 0, 0, -1, 0, 0, 0, 0, 0, -1)
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--assets', type=Path, required=True)
    args = parser.parse_args()
    args.game, args.ticks, args.timeout = 'rednukem', 150, 30
    args.assets = args.assets.resolve()
    arena = 'CROSS.MAP'
    args.arenas = args.map_files = {arena}
    bench = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'network' / 'bot-benchmark.py'))
    options, _ = bench['engine_assets'](args)
    os.environ['NETBOT_BENCHMARK_TRACE'] = '1'
    # Cross level shores and moderate drops, reject traps and excessive drops.
    for ledge, bank, expected in [(8, 8, 2), (70, 8, 2), (48, 48, 0), (70, 70, 0), (112, 8, 0)]:
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            (root / 'maps').mkdir()
            (root / 'maps' / arena).write_bytes(crossing_map(ledge, bank))
            # Seed 101 puts slot 0 (the candidate) on the ledge.
            result = bench['run_match'](args, args.binary.resolve(), options, root, arena, 101, 1)
            log = (root / result['log']).read_text(errors='replace')
            samples = [dict(re.findall(r'(\w+)=(\S+)', line)) for line in log.splitlines()
                       if 'BOT_BENCHMARK_TRACE' in line and 'role=candidate' in line]
            if not samples or samples[0]['sector'] != '0' or samples[-1]['tick'] != str(args.ticks):
                raise AssertionError(f'Unexpected candidate trace {samples[:1]} ... {samples[-1:]}')
            end = samples[-1]
            if int(end['sector']) != expected or int(end['health']) <= 0 or int(end['self_frags']):
                raise AssertionError(f'Expected sector {expected} for heights {ledge}, {bank}, got {end}')
            if expected == 2 and end['weapon'] != '2':
                raise AssertionError(f'Bot missed the shotgun on the far bank, got {end}')
    print('Duke bot crossed to reachable banks and avoided traps and excessive drops.')


if __name__ == '__main__':
    main()
