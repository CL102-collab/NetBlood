#!/usr/bin/env python3
"""Exercise the Rednukem demo browser and playback controls through SDL input."""
# SPDX-License-Identifier: GPL-2.0-only
import argparse
import json
import math
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import wave

from PIL import Image, ImageChops

from run import Game, Failure, ROOT, build_driver, generate, inspect_demo, poll_status, records, require


KEY_ENTER = 40
KEY_ESCAPE = 41
KEY_SPACE = 44
KEY_COMMA = 54
KEY_PERIOD = 55
KEY_DOWN = 81
KEY_HOME = 74
KEY_END = 77
KEY_FORWARD = 26
KEY_LEFT = 80
KEY_F12 = 69
KEY_Q = 20
KEY_FIRE = 13  # SDL_SCANCODE_J

PLAY_PAUSE = (195, 161)
REWIND = (56, 161)
HIDE_UI = (274, 22)
CLOSE = (274, 45)
GAME_VIEW = (0.25, 1 / 3, 0.75, 0.5)
PLAYER_TITLE = (0.34, 0.02, 0.66, 0.125)
MAIN_LOGO = (0.34, 0.06, 0.66, 0.18)


def tap(game, *keys):
    for key in keys:
        game.key(key, True)
        try:
            game.input_barrier()
            # The event pump may run more often than menu rendering.
            time.sleep(0.2)
        finally:
            game.key(key, False)
        game.input_barrier()


def click(game, x, y, before_release=None):
    # Map 320×200 menu coordinates to the Game fixture's 640×480 window.
    x, y = 2 * x, 12 * y // 5
    for event in (f'-5 {x} {y}', f'-6 {x} {y} 1'):
        os.write(game.events, (event + '\n').encode())
        game.input_barrier()
        time.sleep(0.2)
    try:
        if before_release:
            before_release()
    finally:
        os.write(game.events, f'-6 {x} {y} 0\n'.encode())
    game.input_barrier()
    time.sleep(0.2)


def screenshot(game, name):
    screenshots = game.path / 'screenshots'
    before = set(screenshots.glob('*.png'))
    tap(game, KEY_F12)
    game.wait(lambda _text: bool(set(screenshots.glob('*.png')) - before), name + ' screenshot')
    original = next(iter(set(screenshots.glob('*.png')) - before))
    image_path = game.path / (name + '.png')
    shutil.copyfile(original, image_path)
    return image_path


def image_region(image_path, region):
    with Image.open(image_path) as image:
        width, height = image.size
        left, top, right, bottom = region
        return image.convert('RGB').crop((int(width * left), int(height * top),
                                          int(width * right), int(height * bottom)))


def same_region(before, after, region=GAME_VIEW):
    return ImageChops.difference(image_region(before, region), image_region(after, region)).getbbox() is None


def add_audio_fixture(directory):
    # An original positional tone lets the test measure firing on real SDL PCM.
    sample_rate = 8000
    frames = b''.join(struct.pack('<h', int(9000 * math.sin(i * 2 * math.pi * 440 / sample_rate)))
                      for i in range(3200))
    with wave.open(str(directory / 'demo-tone.wav'), 'wb') as sound:
        sound.setparams((1, 2, sample_rate, len(frames) // 2, 'NONE', 'not compressed'))
        sound.writeframes(frames)
    with (directory / 'fixture.con').open('a') as con:
        con.write('definesound 100 demo-tone.wav 0 0 128 0 0\ndefine EVENT_FIRE 15\n'
                  'onevent EVENT_FIRE\nsound 100\nendevent\n')


def pcm_position(game):
    return (game.path / 'audio.pcm').stat().st_size


def check_pcm(game, stage, *, start=0, audible, timeout=0):
    deadline = time.monotonic() + timeout
    while True:
        with (game.path / 'audio.pcm').open('rb') as capture:
            capture.seek(start)
            data = capture.read()
        # SDL still calls the mixer while paused. Require real samples and
        # ignore values close to silence, such as rounding noise.
        samples = len(data) // 2
        activity = sum(abs(sample) > 40 for (sample,) in struct.iter_unpack('=h', data))
        if not audible or activity > 1000 or time.monotonic() >= deadline:
            break
        time.sleep(0.1)
    require(samples > 1000, f'{stage}: SDL did not provide enough PCM samples')
    require(activity > 1000 if audible else activity == 0,
            f'{stage}: {activity}/{samples} sample values exceeded the silence threshold')
    return {'samples': samples, 'above_silence': activity}


def record(args, root, library, games):
    recorder = Game('input-recorder', args, root, library, playback=True, network_options=False,
                    extra_arguments=['-r'], capture_audio=True,
                    autoexec_extra='demorec_diffs 1\ndemorec_difftics 20\nbind J "gamefunc_Fire"\n')
    games.append(recorder)
    recorder.wait(lambda text: 'E1L1: NETWORK ROOM ONE' in text and 'RECORDING STARTED' in text,
                  'input recording', args.timeout)
    recorder.key(KEY_FIRE, True)
    for key, seconds in ((KEY_FORWARD, 0.9), (KEY_LEFT, 0.8), (KEY_FORWARD, 0.9), (KEY_LEFT, 0.8)):
        recorder.key(key, True)
        time.sleep(seconds)
        recorder.key(key, False)
        recorder.input_barrier()
    recorder.key(KEY_FIRE, False)
    time.sleep(0.8)
    recorder.stop()
    require(recorder.process.returncode == 0 and not recorder.forced, 'input recorder did not exit cleanly')
    check_pcm(recorder, 'fixture recording tone', audible=True)
    demo = recorder.path / 'edemo001.edm'
    require(demo.read_bytes().endswith(b'EnD!'), 'input demo was not finalized')
    return demo


def choose_demo(viewer, capture=False):
    tap(viewer, KEY_HOME, KEY_DOWN, KEY_DOWN, KEY_ENTER)
    if capture:
        screenshot(viewer, 'demo-player')
    tap(viewer, KEY_ENTER)
    if capture:
        screenshot(viewer, 'demo-browser')
    # FileSelect opens in the working directory. Select its first matching file with the mouse.
    click(viewer, 182, 49)
    if capture:
        screenshot(viewer, 'demo-selection')


def open_in_player(args, root, library, games, demo, name, check_idle_close=False, capture_audio=False):
    viewer = Game(name, args, root, library, network_options=False, launch_arguments=[],
                  capture_audio=capture_audio, autoexec_extra='hud_showmapname 0\ncl_viewbob 0\ncl_weaponsway 0\n')
    games.append(viewer)
    shutil.copyfile(demo, viewer.path / ('Menu sample' + demo.suffix))
    viewer.status()
    time.sleep(0.3)  # Capture the title after the console has closed.
    main_menu = screenshot(viewer, 'main-menu')
    if check_idle_close:
        tap(viewer, KEY_HOME, KEY_DOWN, KEY_DOWN, KEY_ENTER)
        screenshot(viewer, 'idle-player')
        click(viewer, *CLOSE)
        require(same_region(main_menu, screenshot(viewer, 'closed-idle-player'), MAIN_LOGO),
                'Close without a selected file did not return to the main menu')
    choose_demo(viewer, capture=True)
    return viewer


def check_hidden_ui(viewer):
    with_ui = screenshot(viewer, 'before-hide-ui')
    click(viewer, *HIDE_UI)
    hidden = screenshot(viewer, 'hidden-ui')
    require(not same_region(with_ui, hidden, PLAYER_TITLE), 'Hide UI left the player title on screen')
    require(same_region(with_ui, hidden), 'Hide UI changed the paused recording view')
    tap(viewer, KEY_Q)
    after_q = screenshot(viewer, 'hidden-ui-after-q')
    require(same_region(hidden, after_q) and same_region(hidden, after_q, PLAYER_TITLE),
            'Q interrupted playback while the player UI was hidden')
    tap(viewer, KEY_ESCAPE)
    restored = screenshot(viewer, 'restored-ui')
    require(same_region(with_ui, restored, PLAYER_TITLE), 'Escape did not restore the player UI')
    require(same_region(with_ui, restored), 'restoring the UI changed the paused recording view')
    return restored


def close_to_attract(viewer, attract, player_frame, timeout):
    shutil.copyfile(attract, viewer.path / 'edemo001.edm')
    durations = viewer.text().count(' duration: ')
    click(viewer, *CLOSE)
    viewer.wait(lambda text: text.count(' duration: ') > durations, 'attract demo after Close', timeout)
    require(not same_region(player_frame, screenshot(viewer, 'closed-to-attract'), PLAYER_TITLE),
            'Close left the player UI on screen')


def check_input_demo(args, root, library, games, demo):
    viewer = open_in_player(args, root, library, games, demo, 'input-viewer', check_idle_close=True, capture_audio=True)
    viewer.wait(lambda text: ' duration: ' in text, 'input demo opened from browser', args.timeout)
    # The first shot plays once the pistol is raised, about a second into the demo.
    audio = {'playing': check_pcm(viewer, 'interactive demo playback', audible=True, timeout=2)}

    click(viewer, *PLAY_PAUSE)
    paused_view = screenshot(viewer, 'paused')
    paused_pcm = pcm_position(viewer)
    time.sleep(0.35)
    require(same_region(paused_view, screenshot(viewer, 'paused-after-wait')), 'Play/Pause did not freeze playback')
    audio['paused'] = check_pcm(viewer, 'paused demo', start=paused_pcm, audible=False)

    seek_pcm = pcm_position(viewer)
    click(viewer, *REWIND)
    at_start = screenshot(viewer, 'paused-at-start')

    click(viewer, 130, 143)  # Seek to the turn about one third into the recording
    at_turn = screenshot(viewer, 'seek-to-turn')
    require(not same_region(at_start, at_turn), 'timeline seek did not change the recorded view')
    time.sleep(0.35)
    require(same_region(at_turn, screenshot(viewer, 'paused-after-seek')),
            'timeline seek resumed a paused demo')

    tap(viewer, KEY_PERIOD)
    require(not same_region(at_turn, screenshot(viewer, 'step-forward')), 'period did not advance one tick')
    tap(viewer, KEY_COMMA)
    require(same_region(at_turn, screenshot(viewer, 'step-backward')), 'comma did not restore the previous tick')

    tap(viewer, KEY_HOME)
    require(same_region(at_start, screenshot(viewer, 'seek-back-to-start')),
            'Home did not restore the opening view')
    audio['seeking'] = check_pcm(viewer, 'paused rewind and timeline seek', start=seek_pcm, audible=False)
    resume_pcm = pcm_position(viewer)
    click(viewer, *PLAY_PAUSE)
    time.sleep(0.65)
    require(not same_region(at_start, screenshot(viewer, 'resumed-playback')),
            'Play/Pause did not resume demo playback')
    audio['resumed'] = check_pcm(viewer, 'resumed demo', start=resume_pcm, audible=True, timeout=2)

    tap(viewer, KEY_SPACE)
    check_hidden_ui(viewer)
    tap(viewer, KEY_ESCAPE)
    require(same_region(viewer.path / 'main-menu.png', screenshot(viewer, 'escaped-to-main'), MAIN_LOGO),
            'Escape with the player UI visible did not return to the main menu')

    durations = viewer.text().count(' duration: ')
    choose_demo(viewer)
    viewer.wait(lambda text: text.count(' duration: ') > durations, 'input demo reopened after Escape', args.timeout)
    close_to_attract(viewer, demo, screenshot(viewer, 'reopened-player'), args.timeout)
    viewer.stop()
    require(viewer.process.returncode == 0 and not viewer.forced, 'input viewer did not exit cleanly')
    return audio


def record_packet_demo(args, root, library, games):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as available:
        available.bind(('127.0.0.1', 0))
        port = available.getsockname()[1]
    server = Game('packet-recorder', args, root, library, password='',
                  launch_arguments=['-server', '4', '-port', str(port), '-v1', '-l1', '-s1'])
    games.append(server)
    server.wait(lambda text: 'NET server role=listen' in text, 'packet demo listen server', args.timeout)
    poll_status(server, lambda row: row['state'] == 'playing', 'listen server ready', args.timeout)
    server.command_text('net_record recorded.rnpd')
    server.wait(lambda text: 'NET recording recorded.rnpd' in text, 'packet recording', args.timeout)
    time.sleep(2)
    server.command_text('changelevel 1 2')
    poll_status(server, lambda row: Path(row['map']).name.upper() == 'RNET2.MAP',
                'second recorded map', args.timeout)
    time.sleep(2)
    server.command_text('net_stoprecord')
    demo = server.path / 'recorded.rnpd'
    packet_info = inspect_demo(demo)
    server.stop()
    require(server.process.returncode == 0 and not server.forced, 'packet recorder did not exit cleanly')
    return demo, packet_info


def packet_transport(viewer, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        status = viewer.status()
        transport = records(viewer.text(), 'NET demo ')
        if status['role'] == 'playback' and transport and transport[-1].get('seeking') == '0':
            # The console closes over about 200ms and captures pointer/key input until then.
            time.sleep(0.3)
            return status, transport[-1]
        time.sleep(0.1)
    raise Failure('packet demo tool did not finish loading or seeking')


def check_packet_demo(args, root, library, games, demo, packet_info, attract):
    viewer = open_in_player(args, root, library, games, demo, 'packet-viewer')
    viewer.wait(lambda text: 'NET content ready' in text, 'packet demo opened from browser', args.timeout)

    def wait_for_second_map():
        marker = 'NET content ready map=/RNET2.MAP'
        require(marker not in viewer.text(), 'packet playback changed maps before the Pause press')
        viewer.wait(lambda text: marker in text, 'second map while Pause is held', args.timeout)

    click(viewer, *PLAY_PAUSE, before_release=wait_for_second_map)  # Release on the second map.
    screenshot(viewer, 'packet-paused')
    _, paused = packet_transport(viewer, args.timeout)
    require(paused['paused'] == '1', 'packet Pause button did not pause playback')
    tap(viewer, KEY_HOME)
    status, at_start = packet_transport(viewer, args.timeout)
    require(at_start['paused'] == '1' and at_start['position'] == '0', 'packet Home did not pause at the start')
    require(Path(status['map']).name.upper() == 'RNET1.MAP', 'packet demo did not start on the first map')

    click(viewer, 205, 143)  # Seek to about 75%, after the recorded map change
    status, later = packet_transport(viewer, args.timeout)
    require(later['paused'] == '1' and int(later['position']) > int(at_start['position']),
            'packet timeline seek did not advance while paused')
    require(Path(status['map']).name.upper() == 'RNET2.MAP', 'packet seek did not enter the second map')

    tap(viewer, KEY_PERIOD)
    _, stepped = packet_transport(viewer, args.timeout)
    require(int(stepped['position']) == int(later['position']) + 1, 'packet period did not advance exactly one tick')
    tap(viewer, KEY_COMMA)
    _, stepped = packet_transport(viewer, args.timeout)
    require(stepped['position'] == later['position'], 'packet comma did not rewind exactly one tick')

    click(viewer, 247, 185)  # 2x preset
    _, faster = packet_transport(viewer, args.timeout)
    require(faster['speed'] == '2' and faster['position'] == later['position'] and faster['paused'] == '1',
            'packet speed selection did not preserve the paused timeline position')

    tap(viewer, KEY_END)
    _, at_end = packet_transport(viewer, args.timeout)
    require(at_end['paused'] == '1' and at_end['position'] == at_end['duration'], 'packet End did not pause at EOF')
    snapshots = records(viewer.text(), 'NET snapshot ')
    require(snapshots and snapshots[-1]['hash'] == packet_info['last_snapshot']['hash'],
            'packet EOF world differs from the recording')
    screenshot(viewer, 'packet-eof')

    tap(viewer, KEY_HOME)
    status, rewound = packet_transport(viewer, args.timeout)
    require(rewound['position'] == '0' and Path(status['map']).name.upper() == 'RNET1.MAP',
            'packet rewind from EOF did not restore the first map')
    restored = check_hidden_ui(viewer)
    _, after_hide = packet_transport(viewer, args.timeout)
    require(after_hide['paused'] == '1' and after_hide['position'] == '0', 'Hide UI changed packet playback state')
    close_to_attract(viewer, attract, restored, args.timeout)
    poll_status(viewer, lambda row: row['role'] == 'offline', 'packet tool closes into attract mode', args.timeout)
    viewer.stop()
    require(viewer.process.returncode == 0 and not viewer.forced, 'packet viewer did not exit cleanly')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, default=ROOT / 'rednukem')
    parser.add_argument('--assets', type=Path, required=True)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--timeout', type=float, default=30)
    args = parser.parse_args()
    args.binary = args.binary.resolve()
    args.assets = args.assets.resolve()
    args.grp = next(path for path in args.assets.iterdir() if path.name.lower() == 'duke3d.grp')
    args.renderer = 3
    require(os.environ.get('DISPLAY'), 'demo menu check requires DISPLAY')
    root = args.output.resolve() if args.output else Path(tempfile.mkdtemp(prefix='rednukem-demo-menu-'))
    if args.output:
        root.mkdir(parents=True, exist_ok=False)
    generate(root / 'fixture')
    add_audio_fixture(root / 'fixture')
    library = build_driver(root)
    games = []
    result = {'passed': False, 'failures': []}
    try:
        input_demo = record(args, root, library, games)
        result['audio'] = check_input_demo(args, root, library, games, input_demo)
        packet_demo, info = record_packet_demo(args, root, library, games)
        check_packet_demo(args, root, library, games, packet_demo, info, input_demo)
        result['passed'] = True
    except (Failure, OSError, subprocess.TimeoutExpired) as error:
        result['failures'].append(str(error))
    finally:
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
