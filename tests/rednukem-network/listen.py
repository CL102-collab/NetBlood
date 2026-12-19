#!/usr/bin/env python3
"""Menu and CLI listen hosts, input recovery, reconnects, slot15 gameplay and packet demos."""
# SPDX-License-Identifier: GPL-2.0-only
import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

from run import Game, Failure, ROOT, build_driver, generate, inspect_demo, poll_status, records, require

KEY_Y, KEY_ENTER, KEY_ESCAPE, KEY_BACKSPACE = 28, 40, 41, 42
KEY_HOME, KEY_END, KEY_RIGHT, KEY_LEFT, KEY_DOWN, KEY_UP = 74, 77, 79, 80, 81, 82
KEY_W = 26
MENU_SETTLE_TIME = 0.50


def tap(game, *keys):
    for key in keys:
        game.key(key, True)
        try:
            game.input_barrier()
            # The title loop can poll SDL several times before handling menu keys.
            time.sleep(0.12)
        finally:
            game.key(key, False)
        game.input_barrier()
        if key in (KEY_ENTER, KEY_ESCAPE):
            # Menu transitions last 30 engine ticks at 120 Hz.
            time.sleep(MENU_SETTLE_TIME)


def end_game_from_menu(game):
    # End Game is the second-last item in the in-game menu.
    tap(game, KEY_ESCAPE, KEY_END, KEY_UP, KEY_ENTER, KEY_Y)


def check_menu_host(args, root, library, port, games):
    def wait_for_title(game):
        game.wait(lambda text: 'Executing autoexec.cfg' in text, 'title startup', args.timeout)
        game.input_barrier()
        # Allow video initialization and the title fade to complete before navigating.
        time.sleep(2)

    host = Game('menu-host', args, root, library, launch_arguments=[], password='', autoexec_extra='cl_autoaim 3\n')
    games.append(host)
    wait_for_title(host)

    def edit_port(game):
        tap(game, KEY_ENTER)
        for _ in range(5):
            tap(game, KEY_BACKSPACE)
        game.enter_text(str(port))
        tap(game, KEY_ENTER)

    # Multiplayer -> Host a Game. Set the player limits and an available UDP port.
    tap(host, KEY_HOME, KEY_DOWN, KEY_ENTER, KEY_HOME, KEY_ENTER)
    tap(host, KEY_HOME, KEY_LEFT, KEY_DOWN, KEY_RIGHT, KEY_RIGHT, KEY_DOWN)
    edit_port(host)

    # Teams, the episode's second map, friendly fire on, and respawning weapons.
    tap(host, KEY_DOWN, KEY_RIGHT, KEY_RIGHT)
    tap(host, KEY_DOWN, KEY_DOWN, KEY_RIGHT)
    tap(host, KEY_DOWN, KEY_RIGHT, KEY_DOWN, KEY_RIGHT)

    # More Rules -> Auto Aim. Cycle from the default Off through to Unset.
    tap(host, KEY_END, KEY_UP, KEY_ENTER, KEY_END, KEY_UP)
    tap(host, KEY_RIGHT, KEY_RIGHT, KEY_RIGHT)
    tap(host, KEY_UP, KEY_RIGHT)  # Enable Instant Hitscan Weapons.
    # Spawn Rules -> Spawn Protection. Check that the slider stops at 30.
    tap(host, KEY_UP, KEY_ENTER, KEY_END, *([KEY_RIGHT] * 31), KEY_ESCAPE)
    # Round Rules -> Level Exit. Enable it and return to the host setup.
    tap(host, KEY_END, KEY_ENTER, KEY_END, KEY_RIGHT, KEY_ESCAPE, KEY_ESCAPE)

    # A busy UDP port should leave the host offline and preserve the menu settings for retry.
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as busy_port:
        busy_port.bind(('0.0.0.0', port))
        tap(host, KEY_END, KEY_ENTER)
        require('NET server role=listen' not in host.text(), 'host started despite an occupied UDP port')
    tap(host, KEY_ESCAPE, KEY_END, KEY_ENTER)

    log = host.wait(lambda text: 'NET server role=listen' in text, 'menu listen startup', args.timeout)
    server = records(log, 'NET server ')[-1]
    require(server['port'] == str(port) and server['capacity'] == '15',
            f'host menu did not apply port and capacity: {server}')
    state = poll_status(host, lambda row: row['role'] == 'server' and row['players'] == '2' and
                        row['state'] == 'playing' and int(row['tick']) >= 30,
                        'host plays selected map', args.timeout)
    players = records(host.text(), 'NET player ')[-2:]
    require(any(player['name'] == '[BOT]' for player in players), 'host menu did not spawn a bot')
    require(Path(state['map']).name.upper() == 'RNET2.MAP', f'host menu selected the wrong map: {state}')
    settings = records(host.text(), 'NET rules ')[-1]
    require(settings['gametype'] == 'teams' and settings['friendly_fire'] == '1' and
            settings['weapon_mode'] == '2' and settings['autoaim'] == 'unset' and
            settings['instant_hitscan'] == '1' and settings['spawn_protection'] == '30' and
            settings['level_exit'] == '1',
            f'host menu did not apply game rules: {settings}')

    client = Game('menu-host-client', args, root, library, launch_arguments=[], password='',
                  autoexec_extra='cl_autoaim 2\n')
    games.append(client)
    wait_for_title(client)
    # Multiplayer -> Join a Game -> Port -> Connect.
    tap(client, KEY_HOME, KEY_DOWN, KEY_ENTER, KEY_HOME, KEY_DOWN, KEY_ENTER, KEY_HOME, KEY_DOWN)
    edit_port(client)
    tap(client, KEY_END, KEY_ENTER)
    joined = poll_status(client, lambda row: row['role'] == 'client' and row['state'] == 'playing',
                         'peer joins menu-hosted game', args.timeout)
    require(state['map'] == joined['map'], 'host and client loaded different maps')
    poll_status(host, lambda row: row['players'] == '2' and all(
        player['name'] != '[BOT]' for player in records(host.text(), 'NET player ')[-2:]),
        'peer replaces the menu host bot', args.timeout)
    require(records(client.text(), 'NET rules ')[-1]['instant_hitscan'] == '1',
            'client did not inherit Instant Hitscan Weapons from the listen host')

    def expect_autoaim(rule, host_mode, client_mode):
        expected = {'0': host_mode, '1': client_mode}
        for game in (host, client):
            def observed(row):
                text = game.text()
                latest_rules = text.rsplit('NET rules ', 1)[-1]
                modes = {player['player']: player['mode'] for player in records(latest_rules, 'NET autoaim ')}
                return (row['state'] == 'playing' and records(text, 'NET rules ')[-1]['autoaim'] == rule
                        and modes == expected)
            poll_status(game, observed, f'{rule} Auto Aim with player modes {expected}', args.timeout)
        return expected

    initial_aim = expect_autoaim('unset', '3', '2')
    host.command_text('cl_autoaim 1')
    client.command_text('cl_autoaim 0')
    changed_aim = expect_autoaim('unset', '1', '0')
    host.command_text('server_rule autoaim hitscan')
    fixed_aim = expect_autoaim('2', '2', '2')
    for game in (host, client):
        game.command_text('cl_autoaim 3')
        require('cl_autoaim: controlled by server.' in game.text(), f'{game.name}: fixed Auto Aim was editable')
    host.command_text('server_rule autoaim unset')
    restored_aim = expect_autoaim('unset', '1', '0')

    end_game_from_menu(host)
    poll_status(host, lambda row: row['role'] == 'offline', 'host ends game from menu', args.timeout)
    poll_status(client, lambda row: row['role'] == 'offline', 'peer disconnects after host ends game', args.timeout)
    client.stop()
    host.stop()
    return {'server': server, 'settings': settings, 'host': state, 'client': joined,
            'autoaim': {'initial': initial_aim, 'changed': changed_aim, 'fixed': fixed_aim, 'restored': restored_aim}}


def position(game, slot):
    game.status()
    return latest_player(game, slot)


def latest_player(game, slot):
    return [row for row in records(game.text(), 'NET player ') if row['slot'] == str(slot)][-1]


def move(game, slot):
    before = position(game, slot)
    game.key(KEY_W, True)
    time.sleep(1)
    game.key(KEY_W, False)
    game.input_barrier()
    time.sleep(0.5)
    after = position(game, slot)
    require(any(before[key] != after[key] for key in ('x', 'y', 'z')), game.name + ': player did not move')
    return {'before': before, 'after': after}


def movement_after_stall(host, mover, slot, timeout):
    stall_seconds = 1.4
    max_movement_ticks = 18
    before_stall = int(host.status()['tick'])
    host.process.send_signal(signal.SIGSTOP)
    try:
        # Both guests keep sampling and sending while only the host is stalled.
        time.sleep(stall_seconds)
    finally:
        host.process.send_signal(signal.SIGCONT)

    state = poll_status(host, lambda row: int(row['tick']) >= before_stall + 10,
                        'listen host resumes ticking', timeout)
    before_tick = int(state['tick'])
    before = latest_player(host, slot)
    after_tick, after = before_tick, before
    moved = False
    mover.key(KEY_W, True)
    try:
        mover.input_barrier(timeout)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline and after_tick - before_tick < max_movement_ticks:
            after_tick = int(host.status()['tick'])
            after = latest_player(host, slot)
            # Landing can still change Z. Only the key can move the guest along the floor.
            moved = any(before[axis] != after[axis] for axis in ('x', 'y'))
            if moved:
                break
    finally:
        mover.key(KEY_W, False)
    mover.input_barrier(timeout)
    return {'stall_seconds': stall_seconds, 'moved': moved, 'before': before, 'after': after,
            'elapsed_ticks': after_tick - before_tick, 'max_movement_ticks': max_movement_ticks}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, default=ROOT / 'rednukem')
    parser.add_argument('--assets', type=Path, required=True)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--timeout', type=float, default=60)
    args = parser.parse_args()
    args.assets = args.assets.resolve()
    args.grp = next(path for path in args.assets.iterdir() if path.name.lower() == 'duke3d.grp')
    args.renderer = 3
    require(os.environ.get('DISPLAY'), 'listen host requires DISPLAY')
    root = args.output.resolve() if args.output else Path(tempfile.mkdtemp(prefix='rednukem-listen-'))
    if args.output:
        root.mkdir(parents=True, exist_ok=False)
    source = args.binary.resolve()
    args.binary = root / 'rednukem-tested'
    shutil.copy2(source, args.binary)
    generate(root / 'fixture')
    # Keep stock attract demos from loading campaign levels absent from the fixture CON.
    (root / 'fixture' / 'demo1.dmo').touch()
    library = build_driver(root)
    probe = root / 'slot-probe'
    command = shlex.split(os.environ.get('CXX', 'c++')) + ['-std=c++11', '-O1',
        '-I' + str(ROOT / 'source/build/include'), '-I' + str(ROOT / 'source/blood/src'),
        str(Path(__file__).with_name('slot-probe.cpp')), '-pthread', '-o', str(probe)]
    command += shlex.split(os.environ.get('LDFLAGS', ''))
    subprocess.run(command, check=True)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as available:
        available.bind(('127.0.0.1', 0)); port = available.getsockname()[1]
    games, holders, holder_log = [], None, None
    result = {'passed': False, 'failures': [], 'binary_sha256': hashlib.sha256(args.binary.read_bytes()).hexdigest()}
    try:
        result['menu_host'] = check_menu_host(args, root, library, port, games)
        host = Game('listen-host', args, root, library,
                    launch_arguments=['-server', '16', '-port', str(port), '-v1', '-l1', '-s1'])
        games.append(host)
        host.wait(lambda text: 'NET server role=listen' in text, 'listen startup', args.timeout)
        poll_status(host, lambda row: row['players'] == '1' and int(row['tick']) >= 30,
                    'host alone advances', args.timeout)
        result['host_movement'] = move(host, 0)
        host.command_text('net_record host.rnpd')
        client = Game('reconnecting-client', args, root, library, port)
        games.append(client)
        client.wait(lambda text: 'NET content ready ' in text, 'late client content', args.timeout)
        poll_status(client, lambda row: row['state'] == 'playing', 'late client snapshot', args.timeout)
        result['client_movement'] = move(client, 1)
        host.command_text('hud_showmapname 0\ncl_viewbob 0\ncl_weaponsway 0\nscreenshot')
        before_image = sorted((host.path / 'screenshots').glob('duke*.png'))[-1]
        result['host_movement_with_peer'] = move(host, 0)
        host.command_text('screenshot')
        after_image = sorted((host.path / 'screenshots').glob('duke*.png'))[-1]
        from PIL import Image, ImageChops, ImageStat
        before_pixels = Image.open(before_image).convert('RGB').crop((0, 100, 640, 300))
        after_pixels = Image.open(after_image).convert('RGB').crop((0, 100, 640, 300))
        mean_change = sum(ImageStat.Stat(ImageChops.difference(before_pixels, after_pixels)).mean) / 3
        result['host_camera_motion'] = {'mean_rgb_change': mean_change,
                                        'before': str(before_image), 'after': str(after_image)}
        require(mean_change > 0.01, 'listen host camera remained frozen while its authoritative player moved')

        second = Game('second-listen-client', args, root, library, port)
        games.append(second)
        joined = poll_status(second, lambda row: row['state'] == 'playing' and row['players'] == '3',
                             'both graphical guests in play', args.timeout)
        recovery = movement_after_stall(host, second, int(joined['local']), args.timeout)
        result['input_recovery_after_stall'] = recovery
        require(recovery['moved'] and recovery['elapsed_ticks'] <= recovery['max_movement_ticks'],
                'fresh guest movement did not reach the simulation promptly after a listen-server stall')
        second.stop()
        poll_status(host, lambda row: row['players'] == '2', 'second guest leaves', args.timeout)

        rounds = []
        for index in range(3):
            client.command_text('disconnect' if index == 0 else 'net_disconnect')
            require(client.status()['role'] == 'offline', 'client did not disconnect')
            poll_status(host, lambda row: row['players'] == '1', 'host alone after disconnect', args.timeout)
            host.command_text('map ' + ('RNET2.MAP' if index % 2 == 0 else 'RNET1.MAP'))
            expected = int(host.status()['map_generation'])
            client.command_text(f'connect 127.0.0.1:{port}')
            state = poll_status(client, lambda row: row['role'] == 'client' and row['state'] == 'playing' and
                                int(row['map_generation']) == expected, 'same-process reconnect', args.timeout)
            rounds.append(state)
        result['reconnects'] = rounds
        client.stop()
        poll_status(host, lambda row: row['players'] == '1', 'client gone before slot15 test', args.timeout)
        holder_log = (root / 'holders.log').open('w')
        holders = subprocess.Popen([str(probe), str(port), '14'], stdin=subprocess.PIPE,
                                   stdout=holder_log, stderr=subprocess.STDOUT)
        deadline = time.monotonic() + args.timeout
        while 'READY holders=14' not in (root / 'holders.log').read_text():
            require(holders.poll() is None and time.monotonic() < deadline, 'holding peers did not authenticate')
            time.sleep(0.1)
        top = Game('client-slot15', args, root, library, port)
        games.append(top)
        top.wait(lambda text: 'NET content ready ' in text, 'slot15 content', args.timeout)
        state = poll_status(top, lambda row: row['state'] == 'playing', 'slot15 snapshot', args.timeout)
        require(state['local'] == '15', 'upper-slot client was not assigned player15')
        require(host.status()['players'] == '16', 'sixteen connected players not reported')
        result['slot15_movement'] = move(top, 15)
        top.stop()
        holders.stdin.write(b'quit\n'); holders.stdin.flush(); holders.wait(timeout=5)
        require(holders.returncode == 0, 'holding peers failed')
        poll_status(host, lambda row: row['players'] == '1', 'host remains after all remote peers leave', args.timeout)
        host.command_text('net_stoprecord')
        demo = inspect_demo(host.path / 'host.rnpd')
        result['demo'] = demo
        host.command_text(f'net_disconnect\nnet_playback "{demo["path"]}"')
        last = demo['last_snapshot']
        host.wait(lambda text: 'NET playback finished ' in text, 'host packet recording playback',
                  args.timeout + last['elapsed_ticks'] / demo['tick_rate'])
        host.status()
        actual = records(host.text(), 'NET snapshot ')[-1]
        require(int(actual['tick']) == last['tick'] and int(actual['sequence']) == last['sequence'] and
                actual['hash'] == last['hash'], 'host demo playback differs from recorded final state')
        result['playback'] = actual
        completions = host.text().count('NET playback finished ')
        host.command_text(f'net_disconnect\nnet_playback "{demo["path"]}"')
        host.wait(lambda text: text.count('NET playback finished ') > completions,
                  'second playback completion', args.timeout + last['elapsed_ticks'] / demo['tick_rate'])
        host.status()
        repeated = records(host.text(), 'NET snapshot ')[-1]
        require(repeated == actual, 'repeated host demo playback differs from its first playback')
        result['repeated_playback'] = repeated
        host.stop()
        for game in games:
            require(game.process.returncode == 0 and not game.forced, game.name + ': unclean shutdown')
        result['passed'] = True
    except (Failure, OSError, KeyError, IndexError, subprocess.SubprocessError) as error:
        result['failures'].append(str(error))
    finally:
        if holders is not None and holders.poll() is None:
            holders.stdin.write(b'quit\n'); holders.stdin.flush()
            try: holders.wait(timeout=5)
            except subprocess.TimeoutExpired: holders.kill(); holders.wait()
        if holder_log is not None:
            holder_log.close()
        for game in reversed(games):
            game.stop()
        result['games'] = {game.name: game.result() for game in games}
        (root / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(('PASS' if result['passed'] else 'FAIL') + f': {root / "result.json"}', flush=True)
    for error in result['failures']:
        print(error, file=sys.stderr)
    return 0 if result['passed'] else 1


if __name__ == '__main__':
    sys.exit(main())
