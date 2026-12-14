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
import zlib

from PIL import Image, ImageChops

from fixtures import room_map
from run import (Game, Failure, ROOT, build_driver, expect_packet_map_mismatch, generate,
                 inspect_demo, poll_status, records, require)


KEY_ENTER = 40
KEY_ESCAPE = 41
KEY_TAB = 43
KEY_SPACE = 44
KEY_SHRINK_SCREEN = 45
KEY_ENLARGE_SCREEN = 46
KEY_COMMA = 54
KEY_PERIOD = 55
KEY_DOWN = 81
KEY_HOME = 74
KEY_END = 77
KEY_FORWARD = 26
KEY_LEFT = 80
KEY_F11 = 68
KEY_F12 = 69
KEY_Q = 20
KEY_R = 21
KEY_T = 23
KEY_M = 16
KEY_FIRE = 13  # SDL_SCANCODE_J

PLAY_PAUSE = (159, 161)
REWIND = (49, 161)
CAMERA = (270, 161)
OPEN = (46, 22)
HIDE_UI = (274, 22)
CLOSE = (274, 45)
TURN_POSITION = (130, 143)
GAME_VIEW = (0.25, 1 / 3, 0.75, 0.5)
MAP_WORLD = (0.08, 0.12, 0.92, 0.68)
VIEWPORT_LOWER = (0.22, 0.52, 0.78, 0.68)
PLAYER_TITLE = (0.34, 0.02, 0.66, 0.125)
MAP_TITLE = (0.19, 0.49, 0.81, 0.62)
MAIN_LOGO = (0.34, 0.06, 0.66, 0.18)
ELAPSED_TIME = (0.07, 0.69, 0.20, 0.742)
SCOREBOARD_PANEL = (0.05, 0.40, 0.95, 0.60)
STABLE_VIEW = 'cl_viewbob 0\ncl_weaponsway 0\n'
TITLE_HZ = 1000
LEVEL_HZ = 700
LOAD_SCREEN_MARKER = '964267139'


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


def map_title_visible(frame):
    # The Duke HUD draws the map name in red over the fixture's gray walls.
    region = image_region(frame, MAP_TITLE)
    colors = region.getcolors(region.width * region.height)
    return sum(count for count, (r, g, b) in colors if r >= 100 and r > 2 * g and r > 2 * b) > 200


def write_fixture_tone(path, frequency, frame_count):
    sample_rate = 8000
    frames = b''.join(struct.pack('<h', int(9000 * math.sin(i * 2 * math.pi * frequency / sample_rate)))
                      for i in range(frame_count))
    with wave.open(str(path), 'wb') as sound:
        sound.setparams((1, 2, sample_rate, len(frames) // 2, 'NONE', 'not compressed'))
        sound.writeframes(frames)


def add_audio_fixture(directory):
    # Distinct original tones for positional firing and the title theme.
    write_fixture_tone(directory / 'demo-tone.wav', 440, 3200)
    write_fixture_tone(directory / 'demo-title.wav', TITLE_HZ, 8000)
    with (directory / 'fixture.con').open('a') as con:
        con.write('music 0 demo-title.wav\nmusic 1 demo-level.wav\n'
                  'definesound 100 demo-tone.wav 0 0 128 0 0\ndefine EVENT_FIRE 15\n'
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


def check_music_tones(viewer, stage, *, title, level):
    # Measure both music frequencies so in-demo effects do not count as music.
    time.sleep(0.15)  # Drain the previous state's audio buffers.
    start = pcm_position(viewer)
    time.sleep(0.25)
    frames = 4800  # 100 ms of the harness's 48 kHz stereo output.
    with (viewer.path / 'audio.pcm').open('rb') as capture:
        capture.seek(start)
        data = capture.read(frames * 4)
    require(len(data) == frames * 4, f'{stage}: SDL did not provide enough music samples')
    left = struct.unpack(f'={frames * 2}h', data)[::2]
    amplitudes = {}
    for theme, frequency, audible in (('title', TITLE_HZ, title), ('level', LEVEL_HZ, level)):
        omega = 2 * math.pi * frequency / 48000
        sine = sum(value * math.sin(omega * i) for i, value in enumerate(left))
        cosine = sum(value * math.cos(omega * i) for i, value in enumerate(left))
        amplitude = 2 * math.hypot(sine, cosine) / frames
        # Brief effects can leak into a measured frequency without the theme playing.
        require(amplitude > 100 if audible else amplitude < 75,
                f'{stage}: unexpected {theme} theme amplitude {amplitude:.1f}')
        amplitudes[theme] = round(amplitude, 1)
    return amplitudes


def check_demo_music(args, root, library, games, demo):
    # Only this viewer needs level music. The transport tests measure isolated effects.
    music_root = root / 'music'
    fixture = music_root / 'fixture'
    shutil.copytree(root / 'fixture', fixture)
    write_fixture_tone(fixture / 'demo-level.wav', LEVEL_HZ, 8000)
    shutil.copyfile(demo, fixture / 'edemo001.edm')
    viewer = Game('music-viewer', args, music_root, library, network_options=False, launch_arguments=[],
                  capture_audio=True, startup_music=True, extra_arguments=['-nologo'])
    games.append(viewer)
    viewer.wait(lambda text: ' duration: ' in text, 'startup attract demo', args.timeout)
    audio = {'attract': check_music_tones(viewer, 'startup attract demo without logos', title=True, level=False)}
    # The file browser opens in the working directory rather than the search path.
    shutil.copyfile(demo, viewer.path / 'edemo001.edm')
    tap(viewer, KEY_ESCAPE)  # Open the main menu over the attract demo.
    audio['title'] = check_music_tones(viewer, 'title before opening the demo player', title=True, level=False)

    tap(viewer, KEY_HOME, KEY_DOWN, KEY_DOWN, KEY_ENTER)
    audio['idle'] = check_music_tones(viewer, 'idle demo player', title=False, level=False)
    tap(viewer, KEY_ENTER)
    audio['browser'] = check_music_tones(viewer, 'demo browser', title=False, level=False)
    durations = viewer.text().count(' duration: ')
    click(viewer, 182, 49)
    viewer.wait(lambda text: text.count(' duration: ') > durations, 'input demo opened from browser', args.timeout)
    audio['playing'] = check_music_tones(viewer, 'playing demo', title=False, level=True)

    click(viewer, *HIDE_UI)
    audio['hidden'] = check_music_tones(viewer, 'hidden demo player', title=False, level=True)
    tap(viewer, KEY_ESCAPE)
    click(viewer, *CLOSE)
    audio['closed'] = check_music_tones(viewer, 'title after closing the demo player', title=True, level=False)
    viewer.stop()
    require(viewer.process.returncode == 0 and not viewer.forced, 'music viewer did not exit cleanly')
    return audio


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


def open_in_player(args, root, library, games, demo, name, check_idle_close=False, capture_audio=False,
                   demo_cams=True, show_map_title=False, rebind_controls=False):
    view_settings = STABLE_VIEW + f'cl_democams {int(demo_cams)}\nhud_showmapname {int(show_map_title)}\n'
    if rebind_controls:
        view_settings += ('unbind Tab\nbind M "gamefunc_Map"\n'
                          'unbind -\nbind R "gamefunc_Shrink_Screen"\n'
                          'unbind =\nbind T "gamefunc_Enlarge_Screen"\n')
    viewer = Game(name, args, root, library, network_options=False, launch_arguments=[],
                  capture_audio=capture_audio, autoexec_extra=view_settings)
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

    tap(viewer, KEY_ESCAPE)
    escaped = screenshot(viewer, 'hidden-ui-after-escape')
    require(same_region(hidden, escaped, PLAYER_TITLE), 'Escape with the UI visible did not hide it')
    require(same_region(hidden, escaped), 'Escape interrupted the paused recording')
    tap(viewer, KEY_ESCAPE)
    revealed = screenshot(viewer, 'revealed-ui-after-escape')
    require(same_region(with_ui, revealed, PLAYER_TITLE), 'Escape did not reveal the player UI a second time')
    require(same_region(with_ui, revealed), 'revealing the UI changed the paused recording view')
    return revealed


def check_hidden_automap(viewer, map_key=KEY_TAB, *, check_zoom=False, quick_press=False):
    shown = screenshot(viewer, 'automap-toolbar-visible')
    tap(viewer, map_key)
    require(same_region(shown, screenshot(viewer, 'map-key-with-toolbar')),
            'Map opened the automap while the toolbar was visible')

    tap(viewer, KEY_ESCAPE)
    world = screenshot(viewer, 'automap-hidden-3d')
    require(not same_region(shown, world, PLAYER_TITLE) and same_region(shown, world),
            'hiding the toolbar did not leave the paused 3D view')
    if map_key != KEY_TAB:
        tap(viewer, KEY_TAB)
        require(same_region(world, screenshot(viewer, 'automap-unbound-tab'), MAP_WORLD),
                'Tab opened the automap after Map was rebound to M')
    if quick_press:
        # Queue both SDL edges before the next menu update.
        os.write(viewer.events, f'{map_key} 1\n{map_key} 0\n'.encode())
        viewer.input_barrier()
    else:
        tap(viewer, map_key)
    overlay = screenshot(viewer, 'automap-overlay')
    require(not same_region(world, overlay, MAP_WORLD), 'Map did not open the automap overlay')
    tap(viewer, map_key)
    full = screenshot(viewer, 'automap-full')
    require(not same_region(full, overlay, MAP_WORLD) and not same_region(world, full, MAP_WORLD),
            'Map did not cycle from the overlay to the full automap')
    if check_zoom:
        tap(viewer, KEY_SHRINK_SCREEN)
        zoomed_out = screenshot(viewer, 'automap-zoomed-out')
        require(not same_region(full, zoomed_out, MAP_WORLD), 'Shrink Screen did not zoom the paused automap')
        tap(viewer, KEY_ENLARGE_SCREEN)
        require(not same_region(zoomed_out, screenshot(viewer, 'automap-zoomed-in'), MAP_WORLD),
                'Enlarge Screen did not zoom the paused automap')
    tap(viewer, map_key)
    require(same_region(world, screenshot(viewer, 'automap-cycle-to-3d')),
            'Map did not return to the paused 3D view')

    tap(viewer, map_key, map_key, KEY_ESCAPE)
    revealed = screenshot(viewer, 'automap-escape-to-toolbar')
    require(not same_region(world, revealed, PLAYER_TITLE) and same_region(shown, revealed)
            and same_region(shown, revealed, ELAPSED_TIME),
            'Escape from the automap did not restore the toolbar and the paused 3D view')
    tap(viewer, KEY_ESCAPE)
    require(same_region(world, screenshot(viewer, 'automap-next-hidden-session')),
            'hiding the toolbar again reopened the automap')
    tap(viewer, KEY_ESCAPE)


def check_hidden_screen_size(viewer, shrink_key=KEY_SHRINK_SCREEN, enlarge_key=KEY_ENLARGE_SCREEN):
    # Start with the full status bar overlaid so one normal shrink reserves space for it.
    viewer.command_text('r_size 8\nhud_statusbarmode 1')
    time.sleep(0.3)
    shown = screenshot(viewer, 'screen-size-toolbar-visible')
    tap(viewer, shrink_key)
    require(same_region(shown, screenshot(viewer, 'shrink-with-toolbar'), VIEWPORT_LOWER),
            'Shrink Screen changed the viewport while the toolbar was visible')

    tap(viewer, KEY_ESCAPE)
    world = screenshot(viewer, 'screen-size-original')
    if shrink_key != KEY_SHRINK_SCREEN:
        tap(viewer, KEY_SHRINK_SCREEN)
        require(same_region(world, screenshot(viewer, 'shrink-unbound-minus'), VIEWPORT_LOWER),
                'Minus still shrank the viewport after Shrink Screen was rebound')
    tap(viewer, shrink_key)
    smaller = screenshot(viewer, 'screen-size-smaller')
    require(not same_region(world, smaller, VIEWPORT_LOWER),
            'Shrink Screen did not reduce the viewport while the toolbar was hidden')
    if enlarge_key != KEY_ENLARGE_SCREEN:
        tap(viewer, KEY_ENLARGE_SCREEN)
        require(same_region(smaller, screenshot(viewer, 'enlarge-unbound-equals'), VIEWPORT_LOWER),
                'Equals still enlarged the viewport after Enlarge Screen was rebound')

    tap(viewer, KEY_ESCAPE)
    shown_smaller = screenshot(viewer, 'screen-size-smaller-with-toolbar')
    tap(viewer, enlarge_key)
    require(same_region(shown_smaller, screenshot(viewer, 'enlarge-with-toolbar'), VIEWPORT_LOWER),
            'Enlarge Screen changed the viewport while the toolbar was visible')

    tap(viewer, KEY_ESCAPE, enlarge_key)
    restored = screenshot(viewer, 'screen-size-restored')
    require(same_region(world, restored, VIEWPORT_LOWER) and same_region(world, restored),
            'Enlarge Screen did not restore the paused viewport while the toolbar was hidden')
    tap(viewer, KEY_ESCAPE)
    viewer.command_text('r_size 4')
    time.sleep(0.3)


def close_to_attract(viewer, attract, player_frame, timeout):
    shutil.copyfile(attract, viewer.path / 'edemo001.edm')
    durations = viewer.text().count(' duration: ')
    click(viewer, *CLOSE)
    viewer.wait(lambda text: text.count(' duration: ') > durations, 'attract demo after Close', timeout)
    require(not same_region(player_frame, screenshot(viewer, 'closed-to-attract'), PLAYER_TITLE),
            'Close left the player UI on screen')


def first_person_reference(args, root, library, games, demo):
    # Legacy demo camera mode with automatic cameras disabled observes the player.
    viewer = open_in_player(args, root, library, games, demo, 'camera-reference', demo_cams=False)
    viewer.wait(lambda text: ' duration: ' in text, 'input demo opened from browser', args.timeout)
    tap(viewer, KEY_END)
    click(viewer, *CAMERA)
    reference = screenshot(viewer, 'legacy-view-with-demo-cams-disabled')
    viewer.stop()
    require(viewer.process.returncode == 0 and not viewer.forced, 'camera reference viewer did not exit cleanly')
    return reference


def check_demo_camera(viewer, first_person, at_turn):
    tap(viewer, KEY_END)
    at_end = screenshot(viewer, 'first-person-at-end')
    difference = ImageChops.difference(image_region(first_person, GAME_VIEW), image_region(at_end, GAME_VIEW))
    # Separate GL contexts can differ by a few texture samples at polygon edges.
    require(all(high <= 2 for _, high in difference.getextrema()),
            'the default demo view did not match the first-person reference')

    click(viewer, *CAMERA)
    demo_cam = screenshot(viewer, 'demo-camera-at-end')
    require(not same_region(at_end, demo_cam), 'Demo Cam did not switch to the map camera')
    require(same_region(at_end, demo_cam, ELAPSED_TIME), 'Demo Cam changed the elapsed time')

    click(viewer, *TURN_POSITION)
    camera_at_turn = screenshot(viewer, 'demo-camera-after-seek')
    require(not same_region(at_turn, camera_at_turn), 'seeking lost the selected demo camera view')
    require(not same_region(demo_cam, camera_at_turn), 'seeking did not update the demo camera view')
    require(same_region(camera_at_turn, screenshot(viewer, 'demo-camera-still-paused')),
            'seeking in Demo Cam mode resumed playback')

    click(viewer, *CAMERA)
    chase_at_turn = screenshot(viewer, 'third-person-at-turn')
    require(not same_region(chase_at_turn, camera_at_turn) and not same_region(chase_at_turn, at_turn),
            '3rd Person did not select a distinct chase view')
    require(same_region(at_turn, chase_at_turn, ELAPSED_TIME), '3rd Person changed the elapsed time')

    tap(viewer, KEY_END)
    chase_at_end = screenshot(viewer, 'third-person-at-end')
    require(not same_region(chase_at_end, at_end) and not same_region(chase_at_end, demo_cam),
            'seeking lost the selected chase view')
    click(viewer, *TURN_POSITION)
    time.sleep(0.65)  # Let the chase camera ease out after encountering a wall.
    chase_after_seek = screenshot(viewer, 'third-person-after-seek')
    require(not same_region(chase_after_seek, at_turn) and not same_region(chase_after_seek, camera_at_turn),
            'seeking back lost the selected chase view')
    require(same_region(chase_at_turn, chase_after_seek, ELAPSED_TIME), '3rd Person seek changed the target time')
    require(same_region(chase_after_seek, screenshot(viewer, 'third-person-still-paused')),
            'seeking in 3rd Person resumed playback')

    click(viewer, *CAMERA)
    restored = screenshot(viewer, 'first-person-after-seek')
    require(same_region(at_turn, restored) and same_region(at_turn, restored, ELAPSED_TIME),
            '1st Person did not restore the player view at the seek position')


def check_input_demo(args, root, library, games, demo):
    first_person = first_person_reference(args, root, library, games, demo)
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

    click(viewer, *TURN_POSITION)  # Seek to the turn about one third into the recording
    at_turn = screenshot(viewer, 'seek-to-turn')
    require(not same_region(at_start, at_turn), 'timeline seek did not change the recorded view')
    time.sleep(0.35)
    require(same_region(at_turn, screenshot(viewer, 'paused-after-seek')),
            'timeline seek resumed a paused demo')

    tap(viewer, KEY_PERIOD)
    require(not same_region(at_turn, screenshot(viewer, 'step-forward')), 'period did not advance one tick')
    tap(viewer, KEY_COMMA)
    require(same_region(at_turn, screenshot(viewer, 'step-backward')), 'comma did not restore the previous tick')

    check_demo_camera(viewer, first_person, at_turn)
    click(viewer, *OPEN)
    browser = screenshot(viewer, 'browser-before-cancel')
    require(not same_region(at_turn, browser, PLAYER_TITLE), 'Open did not show the file browser')
    tap(viewer, KEY_ESCAPE)
    after_browser = screenshot(viewer, 'after-browser-cancel')
    require(same_region(at_turn, after_browser, PLAYER_TITLE), 'Escape did not return from the browser to the toolbar')
    require(same_region(at_turn, after_browser) and same_region(at_turn, after_browser, ELAPSED_TIME),
            'canceling the file browser changed the paused recording')
    check_hidden_automap(viewer, check_zoom=True)
    check_hidden_screen_size(viewer)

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
    restored = check_hidden_ui(viewer)
    close_to_attract(viewer, demo, restored, args.timeout)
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
    server.command_text('net_record recorded')
    server.wait(lambda text: 'NET recording recorded.rnpd' in text, 'packet recording', args.timeout)
    time.sleep(2)
    server.command_text('changelevel 1 2')
    poll_status(server, lambda row: Path(row['map']).name.upper() == 'RNET2.MAP',
                'second recorded map', args.timeout)
    time.sleep(6)  # Put a checkpoint on the second map before the 75% seek target.
    server.command_text('net_stoprecord')
    demo = server.path / 'recorded.rnpd'
    packet_info = inspect_demo(demo)
    expected_maps = {name: zlib.crc32((root / 'fixture' / name).read_bytes())
                     for name in ('RNET1.MAP', 'RNET2.MAP')}
    recorded_maps = {Path(row['name']).name.upper(): row['crc'] for row in packet_info['maps'].values()}
    require(recorded_maps == expected_maps, 'packet demo recorded the wrong map identities')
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


def scoreboard_visible(frame):
    # Polymost draws the scoreboard with an opaque blue-gray panel and gold title.
    panel = image_region(frame, SCOREBOARD_PANEL)
    colors = {color: count for count, color in panel.getcolors(panel.width * panel.height)}
    return colors.get((18, 24, 32), 0) > 10000 and colors.get((255, 204, 68), 0) > 200


def check_hidden_packet_scoreboard(viewer, position, timeout):
    shown = screenshot(viewer, 'packet-toolbar-before-scoreboard')
    tap(viewer, KEY_F11)
    require(not scoreboard_visible(screenshot(viewer, 'packet-f11-with-toolbar')),
            'F11 opened the scoreboard over the visible toolbar')

    tap(viewer, KEY_ESCAPE)
    hidden = screenshot(viewer, 'packet-hidden-before-scoreboard')
    require(not same_region(shown, hidden, PLAYER_TITLE), 'Hide UI left the packet toolbar visible')
    require(not scoreboard_visible(hidden), 'F11 while the toolbar was visible opened the scoreboard after Hide UI')
    tap(viewer, KEY_F11)
    scores = screenshot(viewer, 'packet-hidden-scoreboard')
    require(scoreboard_visible(scores), 'F11 did not open the scoreboard while the toolbar was hidden')
    require(same_region(hidden, scores, PLAYER_TITLE), 'F11 revealed the toolbar with the scoreboard')

    tap(viewer, KEY_F11)
    closed = screenshot(viewer, 'packet-hidden-scoreboard-closed')
    require(not scoreboard_visible(closed) and same_region(hidden, closed),
            'F11 did not restore the paused view after closing the scoreboard')

    tap(viewer, KEY_F11)
    require(scoreboard_visible(screenshot(viewer, 'packet-hidden-scoreboard-reopened')),
            'F11 did not reopen the hidden packet scoreboard')
    tap(viewer, KEY_ESCAPE)
    revealed = screenshot(viewer, 'packet-toolbar-after-scoreboard')
    require(same_region(shown, revealed, PLAYER_TITLE) and not scoreboard_visible(revealed),
            'Escape did not replace the scoreboard with the toolbar')
    tap(viewer, KEY_ESCAPE)
    rehidden = screenshot(viewer, 'packet-hidden-after-reveal')
    require(not scoreboard_visible(rehidden) and same_region(hidden, rehidden),
            'hiding the toolbar again reopened the scoreboard')
    tap(viewer, KEY_ESCAPE)
    _, state = packet_transport(viewer, timeout)
    require(state['paused'] == '1' and state['position'] == position,
            'using the scoreboard changed the paused packet playback position')


def check_packet_demo(args, root, library, games, demo, packet_info, attract):
    viewer = open_in_player(args, root, library, games, demo, 'packet-viewer', show_map_title=True, rebind_controls=True)
    viewer.wait(lambda text: 'NET content ready' in text, 'packet demo opened from browser', args.timeout)
    require(map_title_visible(viewer.path / 'demo-selection.png'), 'opening a packet demo did not show the map title')
    opening_load_screens = viewer.text().count(LOAD_SCREEN_MARKER)
    require(opening_load_screens > 0, 'opening a packet demo did not show the map loading screen')

    def wait_for_second_map():
        marker = 'NET content ready map=/RNET2.MAP'
        require(marker not in viewer.text(), 'packet playback changed maps before the Pause press')
        viewer.wait(lambda text: marker in text, 'second map while Pause is held', args.timeout)

    click(viewer, *PLAY_PAUSE, before_release=wait_for_second_map)  # Release on the second map.
    require(not map_title_visible(screenshot(viewer, 'packet-paused')),
            'normal packet playback showed a second map title')
    _, paused = packet_transport(viewer, args.timeout)
    require(paused['paused'] == '1', 'packet Pause button did not pause playback')
    load_screens = viewer.text().count(LOAD_SCREEN_MARKER)
    require(load_screens > opening_load_screens, 'normal playback did not show the second map loading screen')
    tap(viewer, KEY_HOME)
    require(not map_title_visible(screenshot(viewer, 'packet-rewound')), 'packet Home showed the map title')
    status, at_start = packet_transport(viewer, args.timeout)
    require(at_start['paused'] == '1' and at_start['position'] == '0', 'packet Home did not pause at the start')
    require(Path(status['map']).name.upper() == 'RNET1.MAP', 'packet demo did not start on the first map')
    require(viewer.text().count(LOAD_SCREEN_MARKER) == load_screens, 'packet Home showed a map loading screen')

    click(viewer, 205, 143)  # Seek to about 75%, after the recorded map change
    require(not map_title_visible(screenshot(viewer, 'packet-checkpoint')), 'packet checkpoint seek showed the map title')
    status, later = packet_transport(viewer, args.timeout)
    require(later['paused'] == '1' and int(later['position']) > int(at_start['position']),
            'packet timeline seek did not advance while paused')
    require(Path(status['map']).name.upper() == 'RNET2.MAP', 'packet seek did not enter the second map')
    require(viewer.text().count(LOAD_SCREEN_MARKER) == load_screens, 'packet checkpoint seek showed a map loading screen')
    target = int(later['position'])
    checkpoint = max((tick for tick in packet_info['checkpoints'] if tick <= target), default=0)
    second_map = next(row for row in packet_info['packets'] if row['type'] == 4
                      and Path(row['map_name']).name.upper() == 'RNET2.MAP')
    require(checkpoint > second_map['elapsed_ticks'], 'packet seek target has no second-map checkpoint')
    require(any(row['type'] == 7 and row['elapsed_ticks'] == checkpoint
                and row['generation'] == second_map['generation'] and row['baseline'] == 0
                for row in packet_info['packets']), 'packet checkpoint has no full second-map snapshot')
    expected = next(row for row in reversed(packet_info['packets'])
                    if row['type'] == 7 and row['elapsed_ticks'] <= target)
    snapshots = records(viewer.text(), 'NET snapshot ')
    require(snapshots and snapshots[-1]['hash'] == expected['hash'],
            'packet checkpoint seek differs from the recorded world')

    tap(viewer, KEY_PERIOD)
    _, stepped = packet_transport(viewer, args.timeout)
    require(int(stepped['position']) == int(later['position']) + 1, 'packet period did not advance exactly one tick')
    first_map_loads = viewer.text().count('NET content ready map=/RNET1.MAP')
    tap(viewer, KEY_COMMA)
    _, stepped = packet_transport(viewer, args.timeout)
    require(stepped['position'] == later['position'], 'packet comma did not rewind exactly one tick')
    require(viewer.text().count('NET content ready map=/RNET1.MAP') == first_map_loads,
            'packet checkpoint rewind replayed the first map')
    require(viewer.text().count(LOAD_SCREEN_MARKER) == load_screens, 'packet checkpoint rewind showed a map loading screen')

    click(viewer, 247, 185)  # 2x preset
    _, faster = packet_transport(viewer, args.timeout)
    require(faster['speed'] == '2' and faster['position'] == later['position'] and faster['paused'] == '1',
            'packet speed selection did not preserve the paused timeline position')

    check_hidden_automap(viewer, KEY_M, quick_press=True)
    check_hidden_screen_size(viewer, KEY_R, KEY_T)
    check_hidden_packet_scoreboard(viewer, faster['position'], args.timeout)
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


def check_packet_seek_map_identity(args, root, library, games, demo):
    viewer = open_in_player(args, root, library, games, demo, 'packet-changed-map')
    viewer.wait(lambda text: 'NET content ready' in text, 'packet demo opened before map replacement', args.timeout)
    tap(viewer, KEY_HOME)
    status, at_start = packet_transport(viewer, args.timeout)
    require(at_start['paused'] == '1' and at_start['position'] == '0' and
            Path(status['map']).name.upper() == 'RNET1.MAP', 'expected a paused first map before testing seek')

    ready_maps = viewer.text().count('NET content ready map=')
    # This map is valid and the same size as RNET2.MAP, with different wall coordinates.
    (viewer.path / 'RNET2.MAP').write_bytes(room_map())
    click(viewer, 205, 143)  # Seek past the recorded transition while paused.
    expect_packet_map_mismatch(viewer, 'RNET2.MAP', args.timeout)
    require(viewer.text().count('NET content ready map=') == ready_maps,
            'packet demo seek loaded a different same-name map')
    viewer.stop()
    require(viewer.process.returncode == 0 and not viewer.forced, 'packet viewer did not exit after map mismatch')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, default=ROOT / 'rednukem')
    parser.add_argument('--assets', type=Path, required=True)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--timeout', type=float, default=30)
    parser.add_argument('--music-only', action='store_true', help='check soundtrack transitions only')
    args = parser.parse_args()
    args.binary = args.binary.resolve()
    args.assets = args.assets.resolve()
    args.grp = next(path for path in args.assets.iterdir() if path.name.lower() == 'duke3d.grp')
    args.renderer = 3
    require(os.environ.get('DISPLAY'), 'demo menu check requires DISPLAY')
    root = args.output.resolve() if args.output else Path(tempfile.mkdtemp(prefix='rednukem-demo-menu-'))
    if args.output:
        root.mkdir(parents=True, exist_ok=False)
    generate(root / 'fixture', demo_camera=True)
    add_audio_fixture(root / 'fixture')
    # Log each loading screen draw, including frames that a later screenshot would miss.
    with (root / 'fixture' / 'fixture.con').open('a') as con:
        con.write('define EVENT_GETLOADTILE 19\nonevent EVENT_GETLOADTILE\n'
                  f'debug {LOAD_SCREEN_MARKER}\nendevent\n')
    library = build_driver(root)
    games = []
    result = {'passed': False, 'failures': []}
    try:
        input_demo = record(args, root, library, games)
        result['music'] = check_demo_music(args, root, library, games, input_demo)
        if not args.music_only:
            result['audio'] = check_input_demo(args, root, library, games, input_demo)
            packet_demo, info = record_packet_demo(args, root, library, games)
            check_packet_demo(args, root, library, games, packet_demo, info, input_demo)
            check_packet_seek_map_identity(args, root, library, games, packet_demo)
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
