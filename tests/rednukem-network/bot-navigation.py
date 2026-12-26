#!/usr/bin/env python3
"""Exercise Duke bot navigation with a Rednukem benchmark binary and Atomic Edition assets."""
# SPDX-License-Identifier: GPL-2.0-only
import argparse
import os
from pathlib import Path
import re
import runpy
import struct
import tempfile

from fixtures import SECTOR, SPRITE, WALL


def rectangle(left, right, top=0, bottom=2048):
    return [(left, top), (right, top), (right, bottom), (left, bottom)]


def arena_map(rooms, sprites, ceiling_door=None):
    # Each room specifies floor and ceiling heights, floor tile and wall loops.
    _, x, y, _, _ = sprites[0]
    data = bytearray(struct.pack('<iiiihhH', 7, x, y, -(rooms[0][0] + 40) << 8, 0, 0, len(rooms)))
    walls, edges = [], {}
    for i, (height, ceiling, tile, *loops) in enumerate(rooms):
        tag, speed = (20, 1024) if i == ceiling_door else (0, -1)
        data += SECTOR.pack(len(walls), sum(map(len, loops)), -ceiling << 8, -height << 8,
                            0, 0, 80, 0, 8, 0, 0, 0, tile, 0, 8, 0, 0, 0, 0, 0, tag, 0, speed)
        for points in loops:
            start = len(walls)
            for j, a in enumerate(points):
                end = (j + 1) % len(points)
                b = points[end]
                edges[a, b] = (len(walls), i)
                walls.append((a, b, start + end))
    data += struct.pack('<H', len(walls))
    for a, b, end in walls:
        # Connect coincident edges in opposite directions.
        link, neighbor = edges.get((b, a), (-1, -1))
        data += WALL.pack(*a, end, link, neighbor, 0, 1, 0, 8, 0, 16, 16, 0, 0, 0, 0, -1)
    data += struct.pack('<H', len(sprites))
    for sector, x, y, tile, flags in sprites:
        data += SPRITE.pack(x, y, -rooms[sector][0] << 8, flags, tile, 0, 0, 32, 0, 32, 32, 0, 0,
                            sector, 0, 0, -1, 0, 0, 0, 0, 0, -1)
    return data


def crossing_map(ledge_height, bank_height):
    # Keep the second bot out of sight. A shotgun on the far bank is the only goal.
    rooms = [(ledge_height, 192, 89, rectangle(0, 2048)),
             (0, 192, 200, rectangle(2048, 4096)),
             (bank_height, 192, 89, rectangle(4096, 8192)),
             (0, 192, 89, rectangle(-10240, -8192))]
    return arena_map(rooms, [(0, 1024, 1024, 1405, 0), (3, -9216, 1024, 1405, 0), (2, 5632, 1024, 28, 0)])


def corner_map():
    # A direct line to the opening runs into the wall just short of its end.
    bend = [(0, 0), (3328, 0), (3328, 4096), (768, 4096),
            (768, 3328), (768, 2304), (768, 2048), (0, 2048)]
    rooms = [(0, 160, 89, bend), (0, 160, 89, rectangle(-5632, 768, 2304, 3328)),
             (0, 160, 89, rectangle(-10240, -8192))]
    return arena_map(rooms, [(0, 512, 1856, 1405, 0), (2, -9216, 1024, 1405, 0), (1, -4608, 2816, 28, 0)])


def door_map():
    # With no pickups or visible opponents, patrol past an empty box and
    # open a ceiling door between two shallow vestibules.
    box = rectangle(2176, 2688, 256, 768)
    start = [(0, 0), (3072, 0), (3072, 1280), (3072, 2304), (3072, 3584), (0, 3584)]
    rooms = [(0, 160, 89, start, box[::-1]), (36, 160, 89, box),
             (0, 84, 89, rectangle(3072, 3328, 1280, 2304)),
             (0, 0, 89, rectangle(3328, 3584, 1280, 2304)),
             (0, 84, 89, rectangle(3584, 3840, 1280, 2304)),
             (0, 160, 89, rectangle(3840, 12032, 1280, 2304)),
             (0, 160, 89, rectangle(-10240, -8192))]
    return arena_map(rooms, [(0, 1536, 1792, 1405, 0), (6, -9216, 1024, 1405, 0)], ceiling_door=3)


def duct_map():
    # The 36-unit box sits 256 units back from a duct another 76 units higher.
    box = rectangle(3328, 3840, 1792, 2304)
    start = [(0, 0), (4096, 0), (4096, 1792), (4096, 2304), (4096, 4096), (0, 4096)]
    finish = [(8192, 0), (12288, 0), (12288, 4096), (8192, 4096), (8192, 2304), (8192, 1792)]
    rooms = [(0, 160, 89, start, box[::-1]), (36, 160, 89, box),
             (112, 144, 89, rectangle(4096, 8192, 1792, 2304)),
             (0, 160, 89, finish), (0, 160, 89, rectangle(-10240, -8192))]
    # Two wall-aligned GRATE1 sprites, a pipebomb box inside and armor beyond the exit.
    return arena_map(rooms, [(0, 1024, 2048, 1405, 0), (4, -9216, 1024, 1405, 0),
                             (2, 4096, 2048, 595, 17), (2, 8192, 2048, 595, 17),
                             (2, 5632, 2048, 47, 0), (3, 10240, 2048, 54, 0)])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--assets', type=Path, required=True)
    args = parser.parse_args()
    args.game, args.timeout = 'rednukem', 30
    args.assets = args.assets.resolve()
    bench = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'network' / 'bot-benchmark.py'))
    options, _ = bench['engine_assets'](args)
    os.environ['NETBOT_BENCHMARK_TRACE'] = '1'

    def check(arena, data, expected, ticks):
        args.arenas = args.map_files = {arena}
        args.ticks = ticks
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            (root / 'maps').mkdir()
            (root / 'maps' / arena).write_bytes(data)
            # Seed 101 puts slot 0 (the candidate) in sector 0.
            result = bench['run_match'](args, args.binary.resolve(), options, root, arena, 101, 1)
            log = (root / result['log']).read_text(errors='replace')
            samples = [dict(re.findall(r'(\w+)=(\S+)', line)) for line in log.splitlines()
                       if 'BOT_BENCHMARK_TRACE' in line and 'role=candidate' in line]
            if not samples or samples[0]['sector'] != '0' or samples[-1]['tick'] != str(ticks):
                raise AssertionError(f'Unexpected candidate trace {samples[:1]} ... {samples[-1:]}')
            end = samples[-1]
            if int(end['sector']) != expected or int(end['health']) <= 0 or int(end['self_frags']):
                raise AssertionError(f'Expected sector {expected} on {arena}, got {end}')
            return end

    # Cross level shores and moderate drops, reject traps and excessive drops.
    for ledge, bank, expected in [(8, 8, 2), (70, 8, 2), (48, 48, 0), (70, 70, 0), (112, 8, 0)]:
        end = check(f'C{ledge}_{bank}.MAP', crossing_map(ledge, bank), expected, 150)
        if expected == 2 and end['weapon'] != '2':
            raise AssertionError(f'Bot missed the shotgun on the far bank, got {end}')
    print('Duke bot crossed to reachable banks and avoided traps and excessive drops.')
    end = check('CORNER.MAP', corner_map(), 1, 80)
    if end['weapon'] != '2':
        raise AssertionError(f'Bot missed the shotgun around the corner, got {end}')
    print('Duke bot rounded the corner and collected the shotgun.')
    check('DOOR.MAP', door_map(), 5, 60)
    print('Duke bot left the room through the ceiling door.')
    end = check('DUCT.MAP', duct_map(), 3, 450)
    if end['bombs'] != '5':
        raise AssertionError(f'Bot missed the pipebomb box, got {end}')
    print('Duke bot climbed into the duct, cleared both grates, collected five pipebombs and exited.')


if __name__ == '__main__':
    main()
