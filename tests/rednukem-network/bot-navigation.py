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


def arena_map(rooms, sprites, ceiling_door=None, blocked_from=None):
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
                walls.append((a, b, start + end, i == blocked_from))
    data += struct.pack('<H', len(walls))
    for a, b, end, blocked in walls:
        # Connect coincident edges in opposite directions.
        link, neighbor = edges.get((b, a), (-1, -1))
        data += WALL.pack(*a, end, link, neighbor, int(blocked), 1, 0, 8, 0, 16, 16, 0, 0, 0, 0, -1)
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


def duct_map(pickup=None, *, dead_end=False, split=False):
    # The 36-unit box sits 256 units back from a duct another 76 units higher.
    box = rectangle(3328, 3840, 1792, 2304)
    start = [(0, 0), (4096, 0), (4096, 1792), (4096, 2304), (4096, 4096), (0, 4096)]
    rooms = [(0, 160, 89, start, box[::-1]), (36, 160, 89, box)]
    spans = [(4096, 9216), (9216, 16384)] if split else [(4096, 16384)]
    rooms.extend((112, 144, 89, rectangle(left, right, 1792, 2304)) for left, right in spans)
    last_duct = len(rooms) - 1
    if not dead_end:
        finish = [(16384, 0), (20480, 0), (20480, 4096), (16384, 4096), (16384, 2304), (16384, 1792)]
        rooms.append((0, 160, 89, finish))
    rooms.append((0, 160, 89, rectangle(-10240, -8192)))
    sprites = [(0, 1024, 2048, 1405, 0), (len(rooms) - 1, -9216, 1024, 1405, 0), (2, 4096, 2048, 595, 17)]
    if not dead_end:
        sprites.append((last_duct, 16384, 2048, 595, 17))
    if pickup is not None:
        sprites.append((2, 5632, 2048, pickup, 0))
    return arena_map(rooms, sprites)


def escape_map(threat):
    # Pistol ammo is behind the bot, past the enemy. Two intact grates
    # stand between the bot and an empty room in the opposite direction.
    start = [(-4096, 0), (3072, 0), (3072, 1536), (3072, 2304), (3072, 3584), (-4096, 3584)]
    end = [(6144, 0), (9216, 0), (9216, 3584), (6144, 3584), (6144, 2304), (6144, 1536)]
    rooms = [(0, 160, 89, start), (0, 32, 89, rectangle(3072, 6144, 1536, 2304)),
             (0, 160, 89, end), (0, 160, 89, rectangle(-10240, -8192))]
    enemy = (0, -2048, 1920, 1405, 0) if threat else (3, -9216, 1024, 1405, 0)
    return arena_map(rooms, [(0, 1024, 1920, 1405, 0), enemy, (0, -3072, 1920, 40, 0),
                             (1, 3072, 1920, 595, 17), (1, 6144, 1920, 595, 17)])


def lanes_map(*, shelter=False, mirror=False, ammo=False):
    # A short exposed corridor faces the opponent. A low side passage
    # either leads to their flank or ends behind cover.
    start = [(0, 0), (3072, 0), (3072, 768), (3072, 1536), (3072, 3584), (0, 3584)]
    end = [(6144, 0), (9216, 0), (9216, 3584), (6144, 3584), (6144, 1536), (6144, 768)]
    rooms = [(0, 160, 89, start), (0, 32, 89, rectangle(3072, 5632 if shelter else 6144, 0, 768)),
             (0, 160, 89, end), (0, 160, 89, rectangle(3072, 6144, 1536, 3584))]
    sprites = [(0, 2048, 1920, 1405, 0), (2, 7040, 2048, 1405, 0)]
    if not shelter:
        sprites.extend([(0, 2048, 1920, 28, 0), (2, 7040, 2048, 28, 0)])
    if ammo:
        sprites.append((1, 5300, 384, 41, 0))
    if mirror:
        rooms = [(floor, ceiling, tile, [(x, 3584 - y) for x, y in reversed(loop)])
                 for floor, ceiling, tile, loop in rooms]
        sprites = [(s, x, 3584 - y, tile, flags) for s, x, y, tile, flags in sprites]
    # Keep the opponent in the far room while allowing sight and gunfire.
    return arena_map(rooms, sprites, blocked_from=2)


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
    check('EMPTY.MAP', duct_map(), 3, 450)
    check('SPLIT.MAP', duct_map(split=True), 4, 450)
    # With no enemy to hide from, the empty dead end should be left alone.
    # Check the intact grate in case the bot returned between samples.
    end = check('BLIND.MAP', duct_map(dead_end=True), 0, 450)
    if end['pistol'] != '48':
        raise AssertionError(f'Bot shot the grate of an empty dead end, got {end}')
    end = check('SUPPLY.MAP', duct_map(41, dead_end=True), 0, 150)
    if int(end['bullets']) <= 0:
        raise AssertionError(f'Bot missed the ammo in a dead end, got {end}')
    print('Duke bot traversed an empty duct and distinguished a supply cache from an empty dead end.')
    quiet = check('QUIET.MAP', escape_map(False), 0, 55)
    escape = check('ESCAPE.MAP', escape_map(True), 2, 95)
    if int(quiet['pistol']) <= 48 or int(escape['pistol']) >= 48:
        raise AssertionError(f'Expected the bot to skip ammo and shoot through the grates under threat, got {quiet}, {escape}')
    cover = lanes_map(shelter=True)
    holding = check('HIDE.MAP', cover, 1, 42)
    waiting = check('HIDE.MAP', cover, 1, 55)
    if (holding['x'], holding['y']) != (waiting['x'], waiting['y']):
        raise AssertionError(f'Bot did not pause behind cover, got {holding}, {waiting}')
    check('HIDE.MAP', cover, 0, 85)
    # The bot should still watch the entrance if a pickup lies deeper inside.
    waiting = check('CACHE.MAP', lanes_map(shelter=True, ammo=True), 1, 55)
    if int(waiting['bullets']) or int(waiting['x']) >= 4800:
        raise AssertionError(f'Bot abandoned cover for ammo, got {waiting}')
    # Mirror the flank to distinguish a route choice from incidental strafing.
    for mirror in (False, True):
        arena = f'FLANK{int(mirror)}.MAP'
        lanes = lanes_map(mirror=mirror)
        check(arena, lanes, 1, 45)
        check(arena, lanes, 2, 70)
    print('Duke bot used empty vents to escape, take temporary cover and flank an enemy.')
    # Verify a gain over the starting inventory even after shooting both grates.
    for tile, field, initial in [(41, 'bullets', 0), (28, 'shotgun', 0), (53, 'medkit', 0),
                                 (54, 'armor', 0), (100, 'health', 100), (40, 'pistol', 48),
                                 (48, 'pistol', 48), (45, 'grow', 0)]:
        end = check(f'DUCT{tile}.MAP', duct_map(tile), 3, 450)
        if int(end[field]) <= initial:
            raise AssertionError(f'Bot missed duct pickup {tile}, got {end}')
    end = check('DUCT47.MAP', duct_map(47), 3, 450)
    if end['bombs'] != '5':
        raise AssertionError(f'Bot missed the pipebomb box, got {end}')
    print('Duke bot cleared both grates and exited for each pickup.')


if __name__ == '__main__':
    main()
