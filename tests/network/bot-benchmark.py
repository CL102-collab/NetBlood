#!/usr/bin/env python3
"""Compare current and champion bot AI in paired headless matches."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
import fcntl
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import zlib


ROOT = Path(__file__).resolve().parents[2]
INITIAL_CHAMPION = '520cfd9941b3edce1d5632ce8e5e276cff8a4e6a'
SHARED_AIM = 'source/build/include/netbotaim.h'
MATCH_TICKS = 10 * 60 * 30
GAMES = {
    'nblood': 'source/blood/src/netbot.cpp',
    'rednukem': 'source/rr/src/rnet_bot.cpp',
}
ARENAS = {
    'nblood': {
        'BB3.MAP': ('Bodies', 'a964adff'),
        'BB1.MAP': ('The Stronghold', '42a3417f'),
        'BB2.MAP': ('Winter Wonderland', 'f524aca4'),
        'BB7.MAP': ('Midgard', 'feda2517'),
        'BB8.MAP': ('Fun With Heads', '2fe9526a'),
        'DM3.MAP': ('Area 15', 'ebeccafa'),
        'DM2.MAP': ('Power!', '05a4041b'),
        'DM1.MAP': ('Monolith Building 11', 'b88d91c5'),
        'BB5.MAP': ('Click!', '1bd7d03a'),
        'E1M1.MAP': ('Cradle to Grave', '76937196'),
    },
    'rednukem': {
        'E1L7.MAP': ('Faces of Death', '9608519b'),
        'E1L1.MAP': ('Hollywood Holocaust', '371b3e95'),
        'E1L2.MAP': ('Red Light District', 'ef093850'),
        'E3L4.MAP': ('L.A. Rumble', 'f509d69b'),
        'E1L6.MAP': ('Launch Facility', 'cf2ea5a0'),
        'E2L10.MAP': ('Spin Cycle', '71a339ab'),
        'E2L11.MAP': ('Lunatic Fringe', 'd07eb88b'),
        'E3L9.MAP': ('Stadium', '1a597ecb'),
        'E3L8.MAP': ('Hotel Hell', 'b9fec71a'),
        'E4L2.MAP': ('Duke-Burger', '568403cd'),
    },
}


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def snapshot_policy(game, revision=None):
    def read(path):
        if revision is None:
            return (ROOT / path).read_bytes()
        return subprocess.check_output(['git', 'show', f'{revision}:{path}'], cwd=ROOT)

    return {f'{game}_policy.inc': read(GAMES[game]), 'netbotaim.h': read(SHARED_AIM)}


def policy_info(files):
    hashes = {name: sha256(data) for name, data in sorted(files.items())}
    return {'sha256': sha256(json.dumps(hashes, sort_keys=True).encode()), 'files': hashes}


def materialize_policy(files, directory):
    directory.mkdir(parents=True, exist_ok=True)
    for name, data in files.items():
        path = directory / name
        if not path.exists() or path.read_bytes() != data:
            path.write_bytes(data)


def champion_policy(game, workspace):
    pointer = workspace / 'champion.json'
    if not pointer.exists():
        return snapshot_policy(game, INITIAL_CHAMPION), {'revision': INITIAL_CHAMPION}

    reference = json.loads(pointer.read_text())
    if not isinstance(reference, dict):
        raise ValueError(f'Invalid champion reference in {pointer}')
    fingerprint = reference.get('sha256', '')
    if (reference.get('game') != game or not isinstance(fingerprint, str) or
            not re.fullmatch(r'[0-9a-f]{64}', fingerprint)):
        raise ValueError(f'Invalid champion reference in {pointer}')
    directory = workspace / 'policies' / fingerprint
    files = {name: (directory / name).read_bytes() for name in (f'{game}_policy.inc', 'netbotaim.h')}
    if policy_info(files)['sha256'] != fingerprint:
        raise ValueError(f'Champion source no longer matches {pointer}')
    return files, reference


def write_json(path, value):
    with tempfile.NamedTemporaryFile(mode='w', dir=path.parent, delete=False) as output:
        json.dump(value, output, indent=2)
        output.write('\n')
    os.replace(output.name, path)


def save_champion(game, workspace, files, reference, report):
    info = policy_info(files)
    directory = workspace / 'policies' / info['sha256']
    materialize_policy(files, directory)
    write_json(workspace / 'champion.json', {
        **info, **reference, 'game': game,
        'source': str((directory / f'{game}_policy.inc').relative_to(workspace)),
        'aim_header': str((directory / 'netbotaim.h').relative_to(workspace)),
        'comparison': str(report.relative_to(workspace)),
    })


def engine_assets(args):
    common = ['-usecwd', '-nosetup', '-noautoload']
    if args.game == 'nblood':
        files = [path for path in args.assets.iterdir() if path.is_file() and
                 path.suffix.casefold() in {'.art', '.dat', '.ini', '.rff', '.map', '.def', '.grp', '.pk3'}]
        if not any(path.name.casefold() == 'blood.rff' for path in files):
            raise ValueError('Supply Blood 1.21 game assets with BLOOD.RFF')
        files.append(ROOT / 'nblood.pk3')
        return common + [f'-j={args.assets}', f'-j={ROOT}', '-cfg', 'benchmark.cfg'], files

    groups = [path for path in args.assets.iterdir() if path.is_file() and path.name.casefold() == 'duke3d.grp']
    if len(groups) != 1:
        raise ValueError('Supply one DUKE3D.GRP from Duke Nukem 3D 1.5 Atomic Edition')
    return common + ['-j', str(args.assets), '-gamegrp', groups[0].name, '-cfg', 'benchmark.cfg'], groups


def build(args, workspace, run_dir, baseline, candidate, report):
    baseline_dir = workspace / 'build-baseline'
    materialize_policy(baseline, baseline_dir)
    objects = workspace.parent / 'obj'
    binary = objects / f'{args.game}-benchmark'
    command = [
        'make', f'-j{args.jobs}', f'BOT_BENCHMARK_BASELINE={baseline_dir}', f'obj={objects}', 'LTO=0',
        'USE_VULKAN=0', 'USE_WEBNET=0', 'USE_OPENGL=0', str(binary),
    ]
    report['build_command'] = command
    with (run_dir / 'build.log').open('wb') as log:
        subprocess.run(command, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT, check=True)
    if snapshot_policy(args.game) != candidate:
        raise ValueError('Candidate source changed during the benchmark build')
    return binary


def outcome(baseline, candidate):
    if candidate > baseline:
        return 'win'
    if candidate < baseline:
        return 'loss'
    return 'draw'


def tagged_fields(log, marker):
    prefix = marker + ' '
    matches = [line.partition(prefix)[2] for line in log.splitlines() if prefix in line]
    if len(matches) != 1:
        raise ValueError(f'Expected exactly one {marker} line')
    return dict(re.findall(r'(\w+)=([^\s]+)', matches[0]))


def parse_result(log, game, seed, baseline_slot, ticks, arena=None):
    start = tagged_fields(log, 'BOT_BENCHMARK_START')
    fields = tagged_fields(log, 'BOT_BENCHMARK_RESULT')
    expected = {'game': game, 'map': arena or next(iter(ARENAS[game])), 'seed': str(seed),
                'baseline_slot': str(baseline_slot), 'ticks': str(ticks)}
    for row in (start, fields):
        for name, value in expected.items():
            if row.get(name, '').casefold() != value.casefold():
                raise ValueError(f'Unexpected benchmark {name}: {row.get(name)!r}, expected {value!r}')
    crc = start.get('map_crc', '').casefold()
    if not re.fullmatch(r'[0-9a-f]{8}', crc) or fields.get('map_crc', crc).casefold() != crc:
        raise ValueError('Benchmark start and result need a consistent map checksum')
    baseline, candidate = int(fields['baseline']), int(fields['candidate'])
    return {'baseline_score': baseline, 'candidate_score': candidate, 'outcome': outcome(baseline, candidate),
            'map_crc': crc, 'engine_result': fields}


def run_match(args, binary, asset_options, run_dir, arena, seed, baseline_slot):
    arena_dir = run_dir / arena.removesuffix('.MAP').lower() if len(args.arenas) > 1 else run_dir
    match_dir = arena_dir / f'seed-{seed}-baseline-{baseline_slot}'
    match_dir.mkdir(parents=True)
    log_path = match_dir / 'console.log'
    diagnostics_path = match_dir / 'stderr.log'
    command = [str(binary), *asset_options, '-botbenchmark', str(seed), str(baseline_slot), str(args.ticks)]
    if arena in args.map_files:
        maps = match_dir / 'maps'
        maps.mkdir()
        shutil.copyfile(run_dir / 'maps' / arena, maps / arena)
        command.extend(('-botbenchmarkusermap', arena))
    elif arena != next(iter(ARENAS[args.game])):
        command.extend(('-botbenchmarkmap', arena))
    environment = os.environ.copy()
    for name in ('DISPLAY', 'WAYLAND_DISPLAY', 'XAUTHORITY'):
        environment.pop(name, None)
    environment.update(SDL_VIDEODRIVER='benchmark-no-video', SDL_AUDIODRIVER='benchmark-no-audio',
                       XDG_CONFIG_HOME=str(match_dir), XDG_DATA_HOME=str(match_dir))
    start = time.monotonic()
    with log_path.open('wb') as log, diagnostics_path.open('wb') as diagnostics:
        subprocess.run(command, cwd=match_dir, env=environment, stdin=subprocess.DEVNULL,
                       stdout=log, stderr=diagnostics, timeout=args.timeout, check=True)
    result = parse_result(log_path.read_text(errors='replace'), args.game, seed, baseline_slot, args.ticks, arena)
    return {**result, 'seed': seed, 'baseline_slot': baseline_slot, 'command': command,
            'elapsed_seconds': round(time.monotonic() - start, 3), 'log': str(log_path.relative_to(run_dir)),
            'stderr': str(diagnostics_path.relative_to(run_dir))}


def count_outcomes(results):
    totals = dict.fromkeys(('win', 'loss', 'draw'), 0)
    for result in results:
        totals[result['outcome']] += 1
    return totals


def run_matches(args, binary, asset_options, run_dir, report):
    arena, seeds = report['map'], report['seeds']
    start = time.monotonic()
    with ThreadPoolExecutor(max_workers=min(args.jobs, 2 * len(seeds))) as workers:
        scheduled = {
            (seed, slot): workers.submit(run_match, args, binary, asset_options, run_dir, arena, seed, slot)
            for seed in seeds for slot in (0, 1)
        }
        try:
            for seed in seeds:
                paired = []
                for slot in (0, 1):
                    match = scheduled[seed, slot].result()
                    if arena in args.map_files and match['map_crc'] != report['reference_map_crc']:
                        raise ValueError(f'The engine did not load the supplied bytes for {arena}')
                    if match['map_crc'] != report.setdefault('map_crc', match['map_crc']):
                        raise ValueError('Different map checksums were reported within the comparison')
                    report['matches'].append(match)
                    paired.append(match)
                    print(f'{arena} seed {seed}, baseline slot {slot}: {match["baseline_score"]}–{match["candidate_score"]} '
                          f'({match["outcome"]} for candidate)', flush=True)
                old_score = sum(match['baseline_score'] for match in paired)
                new_score = sum(match['candidate_score'] for match in paired)
                report['pairs'].append({'seed': seed, 'baseline_score': old_score, 'candidate_score': new_score,
                                        'outcome': outcome(old_score, new_score)})
        finally:
            for future in scheduled.values():
                future.cancel()

    report['match_wall_seconds'] = round(time.monotonic() - start, 3)
    print(f'{arena}: completed {len(report["matches"])} matches in {report["match_wall_seconds"]:.2f} seconds.', flush=True)


def arena_report(arena, seeds):
    return {'map': arena, 'seeds': seeds, 'matches': [], 'pairs': []}


def archive_arenas(args, stages, run_dir, assets):
    for stage in stages:
        arena = stage['map']
        if arena in args.map_files:
            path = args.map_files[arena]
            data = path.read_bytes()
            archive = run_dir / 'maps' / arena
            archive.parent.mkdir(exist_ok=True)
            archive.write_bytes(data)
            assets[str(path)] = sha256(data)
            stage.update(map_title=arena, reference_map_crc=f'{zlib.crc32(data):08x}',
                         map_file=str(path), map_archive=str(archive.relative_to(run_dir)))
        else:
            stage['map_title'], stage['reference_map_crc'] = ARENAS[args.game][arena]


def summarize(report, matches, pairs):
    report['match_totals'] = count_outcomes(matches)
    report['pair_totals'] = count_outcomes(pairs)
    report['score_totals'] = {key: sum(match[f'{key}_score'] for match in matches)
                             for key in ('baseline', 'candidate')}


def compare(args, workspace, run_dir):
    suite = len(args.arenas) > 1
    report = {'schema': 2 if suite else 1, 'game': args.game, 'ticks': args.ticks, 'jobs': args.jobs,
              'eligible': False, 'promoted': False, 'promotion_requested': args.promote}
    if suite:
        report['arenas'] = {arena: arena_report(arena, seeds) for arena, seeds in args.arenas.items()}
        stages = report['arenas'].values()
    else:
        arena, seeds = next(iter(args.arenas.items()))
        report.update(arena_report(arena, seeds))
        stages = (report,)
    report_path = run_dir / 'result.json'
    try:
        baseline, reference = champion_policy(args.game, workspace)
        candidate = snapshot_policy(args.game)
        report['baseline'] = {**reference, **policy_info(baseline)}
        report['candidate'] = policy_info(candidate)
        report['checkout_revision'] = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True).strip()
        materialize_policy(baseline, run_dir / 'baseline')
        materialize_policy(candidate, run_dir / 'candidate')
        asset_options, assets = engine_assets(args)
        report['assets'] = {str(path): sha256(path.read_bytes()) for path in sorted(assets)}
        archive_arenas(args, stages, run_dir, report['assets'])
        binary = args.binary or build(args, workspace, run_dir, baseline, candidate, report)
        tested = run_dir / args.game
        shutil.copy2(binary, tested)
        report['binary'] = {'path': str(binary), 'sha256': sha256(tested.read_bytes()), 'built_by_runner': not args.binary}

        for stage in stages:
            run_matches(args, tested, asset_options, run_dir, stage)
            summarize(stage, stage['matches'], stage['pairs'])

        arena_gate = True
        if suite:
            summarize(report, [match for stage in stages for match in stage['matches']],
                      [pair for stage in stages for pair in stage['pairs']])
            report['arena_totals'] = count_outcomes(
                {'outcome': outcome(stage['score_totals']['baseline'], stage['score_totals']['candidate'])}
                for stage in stages)
            report['match_wall_seconds'] = round(sum(stage['match_wall_seconds'] for stage in stages), 3)
            arena_gate = report['arena_totals']['win'] > report['arena_totals']['loss']

        matches, pairs, scores = (report[key] for key in ('match_totals', 'pair_totals', 'score_totals'))
        seed_counts = {len(seeds) for seeds in args.arenas.values()}
        report['eligible'] = (args.ticks == MATCH_TICKS and min(seed_counts) >= 3 and len(seed_counts) == 1
                              and not args.binary and arena_gate and pairs['win'] > sum(pairs.values()) // 2
                              and scores['candidate'] > scores['baseline'] and matches['win'] > matches['loss'])
        # Publish the completed comparison before the champion can reference it.
        write_json(report_path, report)
        if args.promote and report['eligible']:
            save_champion(args.game, workspace, candidate,
                          {'checkout_revision': report['checkout_revision']}, report_path)
            report['promoted'] = True
        elif not args.binary and args.ticks == MATCH_TICKS and not (workspace / 'champion.json').exists():
            save_champion(args.game, workspace, baseline, reference, report_path)
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        report['error'] = str(error)
    finally:
        write_json(report_path, report)
    print(f'Report: {report_path}', flush=True)
    if 'error' in report:
        print(report['error'], file=sys.stderr)
        return 1
    if report['promoted']:
        print('Champion promoted.')
    elif report['eligible']:
        print('Candidate meets the promotion criteria. Champion retained.')
    else:
        print('Champion retained.')
    return 0


def map_filename(value):
    return value.upper().removesuffix('.MAP') + '.MAP'


def arena_seeds(args, parser):
    available = ARENAS[args.game]
    chosen = args.map or ([] if args.map_files else [next(iter(available))])
    selected = [map_filename(arena) for arena in chosen]
    if len(set(selected)) != len(selected) or any(arena not in available for arena in selected):
        parser.error(f'choose distinct {args.game} maps from {", ".join(available)}')
    if set(selected) & args.map_files.keys():
        parser.error('stock and custom maps in a suite must have distinct filenames')
    selected.extend(args.map_files)
    if args.seed_file:
        try:
            values = json.loads(args.seed_file.read_text())
            if not isinstance(values, dict):
                raise ValueError('map-to-seeds JSON object required')
            seeds_by_map = {map_filename(arena): seeds for arena, seeds in values.items()}
            if len(seeds_by_map) != len(values) or set(seeds_by_map) != set(selected):
                raise ValueError('seed file must cover each selected map exactly once')
        except (OSError, ValueError) as error:
            parser.error(f'invalid --seed-file: {error}')
    else:
        seeds_by_map = {arena: args.seeds for arena in selected}
    for arena, seeds in seeds_by_map.items():
        if (not isinstance(seeds, list) or not seeds
                or not all(type(seed) is int and 0 <= seed <= 0xffffffff for seed in seeds)
                or len(set(seeds)) != len(seeds)):
            parser.error(f'{arena} seeds must be distinct unsigned 32-bit integers')
    return {arena: seeds_by_map[arena] for arena in selected}


def custom_arenas(args, parser):
    files = {}
    for path in args.map_file:
        if args.game != 'rednukem':
            parser.error('--map-file is available for rednukem')
        name = path.name.upper()
        if not re.fullmatch(r'[A-Z0-9_-]+\.MAP', name) or not path.is_file():
            parser.error(f'--map-file needs an existing .map file with a name using letters, digits, _ or -: {path}')
        if name in files:
            parser.error(f'custom map filenames must be distinct: {name}')
        files[name] = path.resolve()
    return files


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('game', choices=GAMES)
    parser.add_argument('--map', action='append', help='Stock arena filename or ID, repeat to compare on a suite')
    parser.add_argument('--map-file', type=Path, action='append', default=[],
                        help='Custom Duke .map file, repeat or combine with --map for a suite')
    parser.add_argument('--assets', type=Path, required=True)
    parser.add_argument('--work-dir', type=Path, required=True)
    parser.add_argument('--binary', type=Path, help='Use an already-built comparison binary without promotion')
    seed_options = parser.add_mutually_exclusive_group()
    seed_options.add_argument('--seeds', type=int, nargs='+', default=[101, 211, 307, 401, 503],
                              help='Use these seeds on each selected map')
    seed_options.add_argument('--seed-file', type=Path, help='JSON object with a separate seed list per selected map')
    parser.add_argument('--ticks', type=int, default=MATCH_TICKS, help='Use fewer than 18000 only for smoke checks')
    parser.add_argument('--jobs', type=int, default=2, help='Parallel jobs for the build and matches (default: 2)')
    parser.add_argument('--timeout', type=float, default=300, help='Wall-clock seconds allowed per match')
    parser.add_argument('--promote', action='store_true', help='Save the current source if it meets the promotion criteria')
    args = parser.parse_args()
    args.map_files = custom_arenas(args, parser)
    args.arenas = arena_seeds(args, parser)
    if not 1 <= args.ticks <= MATCH_TICKS or args.jobs < 1 or not math.isfinite(args.timeout) or args.timeout <= 0:
        parser.error('ticks must be 1–18000 and jobs and timeout must be positive')
    seed_counts = {len(seeds) for seeds in args.arenas.values()}
    if args.promote and (args.binary or args.ticks != MATCH_TICKS or min(seed_counts) < 3 or len(seed_counts) != 1):
        parser.error('promotion requires a runner-built binary, 18000 ticks, and at least three paired seeds per map with equal counts')
    args.assets = args.assets.resolve()
    if args.binary:
        args.binary = args.binary.resolve()

    work_dir = args.work_dir.resolve()
    if work_dir == ROOT:
        parser.error('choose a work directory separate from the checkout root to isolate build objects')
    workspace = work_dir / args.game
    runs = workspace / 'runs'
    runs.mkdir(parents=True, exist_ok=True)
    with (workspace.parent / 'benchmark.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        prefix = datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%SZ-')
        run_dir = Path(tempfile.mkdtemp(prefix=prefix, dir=runs))
        print(f'Benchmark evidence: {run_dir}', flush=True)
        return compare(args, workspace, run_dir)


if __name__ == '__main__':
    sys.exit(main())
