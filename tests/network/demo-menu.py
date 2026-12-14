#!/usr/bin/env python3
"""Exercise Blood input and packet demos through the native SDL demo player."""
# SPDX-License-Identifier: GPL-2.0-only
import argparse
import json
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import tempfile
import time

from PIL import Image, ImageChops

from run import Failure, Game, build_driver, inspect_demo, records, require


ENTER, ESCAPE, CONSOLE = 40, 41, 53
MAP_KEY, COMMA, PERIOD, F11, F12 = 43, 54, 55, 68, 69
SHRINK_SCREEN, ENLARGE_SCREEN = 45, 46
HOME, END, PAGE_DOWN, LEFT, DOWN, UP = 74, 77, 78, 80, 81, 82
FORWARD, YES = 26, 28

OPEN, HIDE, CLOSE = (46, 22), (274, 22), (274, 45)
REWIND, PLAY_PAUSE, CAMERA = (49, 161), (159, 161), (270, 161)
FILE_ROW, TURN, LATE_SEEK, SPEED_2X = (182, 48), (139, 143), (235, 143), (247, 185)
WORLD = (0.25, 0.35, 0.75, 0.56)
MAP_WORLD = (0.08, 0.12, 0.92, 0.68)
VIEW_EDGE = (0.015, 0.35, 0.045, 0.60)
TITLE = (0.32, 0.02, 0.68, 0.14)
ELAPSED = (0.07, 0.69, 0.20, 0.742)
VIEW_LABEL = (0.77, 0.78, 0.92, 0.84)
SCOREBOARD_PANEL = (0.05, 0.34, 0.95, 0.66)


def tap(game, *keys):
    for key in keys:
        game.key(key, True)
        try:
            game.input_barrier()
            time.sleep(0.16)
        finally:
            if game.process.poll() is None:
                game.key(key, False)
        game.input_barrier()


def click(game, position):
    # Blood's 320×200 menu fills the fixture's 640×480 window.
    x, y = 2 * position[0], 12 * position[1] // 5
    # The dummy display has no physical mouse to deliver the window enter event.
    os.write(game.events, b"-7 1\n")
    for event in (f"-5 {x} {y}", f"-6 {x} {y} 1", f"-6 {x} {y} 0"):
        os.write(game.events, (event + "\n").encode())
        game.input_barrier()
        time.sleep(0.18)


def screenshot(game, name):
    directory = game.path / "screenshots"

    def captures():
        return set(directory.glob("blud*.png")) | set(game.path.glob("blud*.png"))

    before = captures()
    tap(game, F12)
    game.wait(lambda _text: bool(captures() - before), name + " screenshot")
    output = game.path / (name + ".png")
    shutil.copyfile(next(iter(captures() - before)), output)
    return output


def image_region(path, region):
    with Image.open(path) as image:
        left, top, right, bottom = region
        width, height = image.size
        return image.convert("RGB").crop((int(left * width), int(top * height),
                                          int(right * width), int(bottom * height)))


def same_region(before, after, region=WORLD):
    return ImageChops.difference(image_region(before, region), image_region(after, region)).getbbox() is None


def same_elapsed(before, after):
    # Keep bright timecode glyphs and discard the world behind the translucent panel.
    first, second = [image_region(path, ELAPSED).convert("L").point(lambda value: 255 if value >= 150 else 0)
                     for path in (before, after)]
    require(first.getbbox() and second.getbbox(), "elapsed timecode is missing from the toolbar")
    return ImageChops.difference(first, second).getbbox() is None


def record_input(args, root, library, games):
    game = Game("input-recorder", args, root, library, launch_arguments=["-record", "fixture.dem"])
    games.append(game)
    marker = "Level ready: map="
    game.wait(lambda text: "Waiting for network players!" in text, "recording title menu", args.timeout)
    tap(game, ENTER, ENTER, ENTER)  # New Game, first stock episode, default difficulty.
    game.wait(lambda text: marker in text, "input recording map", args.timeout)
    for key, seconds in ((FORWARD, 1.15), (LEFT, 1.0), (FORWARD, 0.85), (LEFT, 0.7)):
        game.key(key, True)
        try:
            game.input_barrier()
            time.sleep(seconds)
        finally:
            game.key(key, False)
        game.input_barrier()

    # Changing levels finalizes the explicit legacy -record file.
    game.command_text("restartmap")
    game.wait(lambda text: text.count(marker) >= 2, "input recording finalized", args.timeout)
    game.stop()
    require(game.process.returncode == 0 and not game.forced, "input recorder did not exit cleanly")
    demo = game.path / "fixture.dem"
    header = demo.read_bytes()[:14]
    require(len(header) == 14, "input recording header is incomplete")
    signature, _, _, ticks = struct.unpack("<4sHii", header)
    require(signature == b"EDM\x1a" and ticks >= 90, f"input recording did not finalize: {ticks} ticks")
    return demo


def check_cli(args, root, library, games, demo, name):
    game = Game(name, args, root, library, legacy_demos=True, initial_files={"explicit.dem": demo},
                launch_arguments=["-playback", "explicit.dem"])
    games.append(game)
    marker = "level ready: map="
    data = demo.read_bytes()
    if data.startswith(b"DEM\x1a"):
        marker += data[48:192].split(b"\0", 1)[0].decode("ascii").casefold()
    game.wait(lambda text: marker in text.casefold(), "explicit command-line playback", args.timeout)
    # The legacy playback loop opens Main on startup and leaves the first item selected.
    tap(game, UP, ENTER, YES)
    game.wait(lambda _text: game.process.poll() is not None, "legacy playback exit", args.timeout)
    game.stop()
    require(game.process.returncode == 0 and not game.forced, f"{name} did not exit cleanly")


def open_player(args, root, library, games, demo, name):
    viewer = Game(name, args, root, library, initial_files={f"Menu sample{demo.suffix}": demo},
                  launch_arguments=[])
    games.append(viewer)
    viewer.wait(lambda text: "Waiting for network players!" in text, "title menu startup", args.timeout)
    tap(viewer, DOWN)
    if not args.no_packet:
        tap(viewer, DOWN)
    tap(viewer, ENTER)
    screenshot(viewer, "idle-toolbar")
    click(viewer, OPEN)
    click(viewer, FILE_ROW)
    return viewer


def check_visibility(viewer, shown):
    tap(viewer, ESCAPE)
    hidden = screenshot(viewer, "hidden-by-escape")
    require(not same_region(shown, hidden, TITLE) and same_region(shown, hidden),
            "Escape did not hide the toolbar over the paused view")
    tap(viewer, ESCAPE)
    restored = screenshot(viewer, "shown-by-escape")
    require(same_region(shown, restored, TITLE) and same_region(shown, restored),
            "Escape did not reveal the toolbar over the paused view")
    click(viewer, HIDE)
    require(same_region(hidden, screenshot(viewer, "hidden-by-button"), TITLE), "Hide UI did not hide the toolbar")
    tap(viewer, ESCAPE)


def check_hidden_automap(viewer, *, check_zoom=False, quick_press=False):
    shown = screenshot(viewer, "automap-toolbar-visible")
    tap(viewer, MAP_KEY)
    require(same_region(shown, screenshot(viewer, "map-key-with-toolbar")),
            "Map Toggle opened the automap while the toolbar was visible")

    tap(viewer, ESCAPE)
    world = screenshot(viewer, "automap-hidden-3d")
    require(not same_region(shown, world, TITLE) and same_region(shown, world),
            "hiding the toolbar did not leave the paused 3D view")
    if quick_press:
        # Queue both SDL edges before the next menu update.
        os.write(viewer.events, f"{MAP_KEY} 1\n{MAP_KEY} 0\n".encode())
        viewer.input_barrier()
    else:
        tap(viewer, MAP_KEY)
    overlay = screenshot(viewer, "automap-overlay")
    require(not same_region(world, overlay, MAP_WORLD), "Map Toggle did not open the automap overlay")
    tap(viewer, MAP_KEY)
    full = screenshot(viewer, "automap-full")
    require(not same_region(full, overlay, MAP_WORLD) and not same_region(world, full, MAP_WORLD),
            "Map Toggle did not cycle from the overlay to the full automap")
    if check_zoom:
        tap(viewer, SHRINK_SCREEN)
        zoomed_out = screenshot(viewer, "automap-zoomed-out")
        require(not same_region(full, zoomed_out, MAP_WORLD), "Shrink Screen did not zoom the paused automap")
        tap(viewer, ENLARGE_SCREEN)
        require(not same_region(zoomed_out, screenshot(viewer, "automap-zoomed-in"), MAP_WORLD),
                "Enlarge Screen did not zoom the paused automap")
    tap(viewer, MAP_KEY)
    require(same_region(world, screenshot(viewer, "automap-cycle-to-3d")),
            "Map Toggle did not return to the paused 3D view")

    tap(viewer, MAP_KEY, ESCAPE)
    revealed = screenshot(viewer, "automap-escape-to-toolbar")
    require(not same_region(world, revealed, TITLE) and same_region(shown, revealed) and same_elapsed(shown, revealed),
            "Escape from the automap did not restore the toolbar and the paused 3D view")
    tap(viewer, ESCAPE)
    require(same_region(world, screenshot(viewer, "automap-next-hidden-session")),
            "hiding the toolbar again reopened the automap")
    tap(viewer, ESCAPE)


def check_hidden_screen_size(viewer):
    shown = screenshot(viewer, "screen-size-toolbar-visible")
    tap(viewer, SHRINK_SCREEN, SHRINK_SCREEN)
    require(same_region(shown, screenshot(viewer, "shrink-with-toolbar"), VIEW_EDGE),
            "Shrink Screen changed the viewport while the toolbar was visible")

    tap(viewer, ESCAPE)
    world = screenshot(viewer, "screen-size-original")
    # From the default size, the second shrink adds a border on both sides.
    tap(viewer, SHRINK_SCREEN, SHRINK_SCREEN)
    smaller = screenshot(viewer, "screen-size-smaller")
    require(not same_region(world, smaller, VIEW_EDGE),
            "Shrink Screen did not inset the viewport while the toolbar was hidden")

    tap(viewer, ESCAPE)
    shown_smaller = screenshot(viewer, "screen-size-smaller-with-toolbar")
    tap(viewer, ENLARGE_SCREEN, ENLARGE_SCREEN)
    require(same_region(shown_smaller, screenshot(viewer, "enlarge-with-toolbar"), VIEW_EDGE),
            "Enlarge Screen changed the viewport while the toolbar was visible")

    tap(viewer, ESCAPE, ENLARGE_SCREEN, ENLARGE_SCREEN)
    restored = screenshot(viewer, "screen-size-restored")
    require(same_region(world, restored, VIEW_EDGE) and same_region(world, restored),
            "Enlarge Screen did not restore the paused viewport while the toolbar was hidden")
    tap(viewer, ESCAPE)


def close_to_title(viewer, timeout):
    click(viewer, CLOSE)
    # Page Down selects Quit in Blood's title menu. The toolbar ignores it.
    tap(viewer, PAGE_DOWN, ENTER, YES)
    viewer.wait(lambda _text: viewer.process.poll() is not None, "title menu Quit after Close", timeout)
    viewer.stop()
    require(viewer.process.returncode == 0 and not viewer.forced, f"{viewer.name} did not return to the title menu")


def check_input(args, root, library, games, demo):
    viewer = open_player(args, root, library, games, demo, "input-viewer")
    viewer.wait(lambda text: "Level ready: map=" in text, "opening recorded demo from file browser", args.timeout)
    click(viewer, PLAY_PAUSE)
    paused = screenshot(viewer, "paused")
    require(same_region(paused, screenshot(viewer, "pause-still")), "Play/Pause did not freeze input playback")
    click(viewer, REWIND)
    start = screenshot(viewer, "rewound")
    click(viewer, TURN)
    turn = screenshot(viewer, "seek-to-turn")
    require(not same_region(start, turn), "timeline seek did not move the recorded world")
    require(same_region(turn, screenshot(viewer, "seek-still-paused")), "timeline seek resumed playback")

    tap(viewer, PERIOD)
    require(not same_region(turn, screenshot(viewer, "forward-tick")), "period did not advance one input tick")
    tap(viewer, COMMA)
    require(same_region(turn, screenshot(viewer, "backward-tick")), "comma did not restore the previous tick")

    click(viewer, CAMERA)
    demo_cam = screenshot(viewer, "demo-camera")
    require(not same_region(turn, demo_cam, VIEW_LABEL), "the camera button did not advance to Demo Cam")
    click(viewer, CAMERA)
    chase = screenshot(viewer, "third-person")
    require(not same_region(demo_cam, chase) and not same_region(turn, chase),
            "3rd Person did not show a distinct chase view")
    require(same_elapsed(turn, chase), "the camera switch changed the elapsed time")
    tap(viewer, HOME)
    click(viewer, TURN)
    time.sleep(0.65)
    chase_after_seek = screenshot(viewer, "third-person-after-seek")
    require(not same_region(turn, chase_after_seek) and same_elapsed(turn, chase_after_seek),
            "seeking changed the chase camera mode or returned to the wrong tick")
    require(same_region(chase_after_seek, screenshot(viewer, "third-person-still-paused")),
            "seeking in 3rd Person resumed playback")
    click(viewer, CAMERA)
    first_person = screenshot(viewer, "first-person-restored")
    require(same_region(turn, first_person), "1st Person did not restore the recorded player view")

    click(viewer, OPEN)
    tap(viewer, ESCAPE)
    restored = screenshot(viewer, "browser-canceled")
    require(same_region(first_person, restored) and same_elapsed(first_person, restored),
            "canceling the file browser changed the paused recording")
    check_visibility(viewer, restored)
    check_hidden_automap(viewer, check_zoom=True)
    check_hidden_screen_size(viewer)

    tap(viewer, HOME)
    click(viewer, PLAY_PAUSE)
    time.sleep(0.6)
    require(not same_region(start, screenshot(viewer, "resumed")), "Play/Pause did not resume input playback")
    close_to_title(viewer, args.timeout)


def check_stock_ui(args, root, library, games, demo):
    viewer = open_player(args, root, library, games, demo, "stock-viewer")
    viewer.wait(lambda text: "Level ready: map=" in text, "opening the stock DOS demo", args.timeout)
    tap(viewer, END)
    ending = screenshot(viewer, "stock-eof")
    tap(viewer, HOME)
    beginning = screenshot(viewer, "stock-start")
    require(not same_elapsed(ending, beginning), "the stock demo did not seek back from EOF")
    close_to_title(viewer, args.timeout)


def record_packet(args, root, library, games):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    server = Game("packet-recorder", args, root, library, port, listen=True)
    games.append(server)
    server.wait(lambda text: "Level ready: map=" in text, "packet recording map", args.timeout)
    server.command_text("net_record recorded")
    demo = server.path / "recorded.nbpk"
    require(demo.is_file(), "packet recorder did not create its demo")
    time.sleep(6)
    server.command_text("changelevel 1 2")
    server.wait(lambda text: "level ready: map=e1m2" in text.casefold(), "second recorded packet map", args.timeout)
    time.sleep(6)
    server.command_text("net_stoprecord")
    recording = inspect_demo(demo)
    require(len(recording["checkpoints"]) >= 2, "packet fixture did not record two periodic checkpoints")
    server.stop()
    require(server.process.returncode == 0 and not server.forced, "packet recorder did not exit cleanly")
    return demo, recording


def packet_status(viewer, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        before = len(records(viewer.text(), "NET status "))
        # Gameplay key binds are disabled while the Blood menu is open.
        tap(viewer, CONSOLE)
        command = viewer.path / "text-1.txt"
        command.write_text("net_status")
        try:
            os.write(viewer.events, f"-4 1\n{ENTER} 1\n{ENTER} 0\n{CONSOLE} 1\n{CONSOLE} 0\n".encode())
            viewer.input_barrier()
        finally:
            command.unlink()
        viewer.wait(lambda text: len(records(text, "NET status ")) > before, "packet status from console", timeout)
        status = records(viewer.text(), "NET status ")
        transport = records(viewer.text(), "NET demo position=")
        time.sleep(0.3)  # Let the console close before sending another menu control.
        if transport and transport[-1]["seeking"] == "0":
            return status[-1], transport[-1]
    raise Failure("packet demo did not finish loading or seeking")


def scoreboard_visible(frame):
    # Polymost draws the scoreboard with an opaque background and cream title.
    panel = image_region(frame, SCOREBOARD_PANEL)
    colors = {color: count for count, color in panel.getcolors(panel.width * panel.height)}
    return colors.get((20, 20, 22), 0) > 10000 and colors.get((243, 229, 200), 0) > 200


def check_hidden_scoreboard(viewer, position, timeout):
    shown = screenshot(viewer, "packet-toolbar-before-scoreboard")
    tap(viewer, F11)
    require(not scoreboard_visible(screenshot(viewer, "packet-f11-with-toolbar")),
            "F11 opened the scoreboard over the visible toolbar")

    click(viewer, HIDE)
    hidden = screenshot(viewer, "packet-hidden-before-scoreboard")
    require(not same_region(shown, hidden, TITLE) and not scoreboard_visible(hidden),
            "Hide UI did not leave the paused packet view alone")
    tap(viewer, F11)
    scores = screenshot(viewer, "packet-hidden-scoreboard")
    require(scoreboard_visible(scores), "F11 did not open the scoreboard while the toolbar was hidden")
    require(same_region(hidden, scores, TITLE), "F11 revealed the toolbar with the scoreboard")

    tap(viewer, F11)
    closed = screenshot(viewer, "packet-hidden-scoreboard-closed")
    require(not scoreboard_visible(closed) and same_region(hidden, closed),
            "F11 did not restore the paused view after closing the scoreboard")

    tap(viewer, F11)
    require(scoreboard_visible(screenshot(viewer, "packet-hidden-scoreboard-reopened")),
            "F11 did not reopen the hidden packet scoreboard")
    tap(viewer, ESCAPE)
    revealed = screenshot(viewer, "packet-toolbar-after-scoreboard")
    require(same_region(shown, revealed, TITLE) and not scoreboard_visible(revealed),
            "Escape did not replace the scoreboard with the toolbar")
    tap(viewer, ESCAPE)
    rehidden = screenshot(viewer, "packet-hidden-after-reveal")
    require(not scoreboard_visible(rehidden) and same_region(hidden, rehidden),
            "hiding the toolbar again reopened the scoreboard")
    tap(viewer, ESCAPE)
    _, state = packet_status(viewer, timeout)
    require(state["paused"] == "1" and state["position"] == position,
            "using the scoreboard changed the paused packet playback position")


def check_packet(args, root, library, games):
    demo, recording = record_packet(args, root, library, games)
    snapshots = [row for row in recording["packets"] if row["type"] == 5]
    last = snapshots[-1]
    viewer = open_player(args, root, library, games, demo, "packet-viewer")
    viewer.wait(lambda text: "NET welcome" in text and "Level ready: map=" in text,
                "loading selected packet demo", args.timeout)
    click(viewer, PLAY_PAUSE)
    _, paused = packet_status(viewer, args.timeout)
    require(paused["paused"] == "1" and int(paused["position"]) < int(paused["duration"]),
            "Play/Pause did not freeze packet playback before EOF")
    tap(viewer, HOME)
    first_map, beginning = packet_status(viewer, args.timeout)
    require(beginning["paused"] == "1" and beginning["position"] == "0", "packet Home did not pause at the start")
    click(viewer, TURN)
    _, positioned = packet_status(viewer, args.timeout)
    require(positioned["paused"] == "1" and int(positioned["position"]) > 0, "packet timeline seek failed")
    tap(viewer, PERIOD)
    _, stepped = packet_status(viewer, args.timeout)
    require(int(stepped["position"]) == int(positioned["position"]) + 1, "packet period did not advance one tick")
    tap(viewer, COMMA)
    _, backed = packet_status(viewer, args.timeout)
    require(backed["position"] == positioned["position"], "packet comma did not rewind one tick")
    click(viewer, SPEED_2X)
    _, faster = packet_status(viewer, args.timeout)
    require(faster["speed"] == "2" and faster["position"] == positioned["position"] and faster["paused"] == "1",
            "packet speed changed the paused position")
    check_hidden_automap(viewer, quick_press=True)
    check_hidden_screen_size(viewer)
    check_hidden_scoreboard(viewer, faster["position"], args.timeout)
    tap(viewer, END)
    status, eof = packet_status(viewer, args.timeout)
    require(eof["paused"] == "1" and eof["position"] == eof["duration"], "packet End did not pause at EOF")
    require(int(status["map_generation"]) > int(first_map["map_generation"]), "packet seek did not load the second map")
    require(status.get("snapshot_hash") == last["hash"], "packet EOF world differs from the recording")

    first_map_loads = viewer.text().casefold().count("level ready: map=e1m1")
    click(viewer, LATE_SEEK)
    status, late = packet_status(viewer, args.timeout)
    late_position = int(late["position"])
    require(late["paused"] == "1" and recording["checkpoints"][1] <= late_position < int(eof["position"]),
            "backward seek did not target the second checkpoint")
    expected = [row for row in snapshots if row["elapsed_ticks"] <= late_position][-1]
    require(status.get("snapshot_hash") == expected["hash"], "world after checkpoint seek differs from the recording")
    require(viewer.text().casefold().count("level ready: map=e1m1") == first_map_loads,
            "backward checkpoint seek reloaded the first map")
    close_to_title(viewer, args.timeout)


def main():
    repository = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, default=repository / "nblood")
    parser.add_argument("--assets", type=Path, required=True)
    parser.add_argument("--stock-demos", type=Path)
    parser.add_argument("--engine-data", type=Path, default=repository)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--timeout", type=float, default=25)
    parser.add_argument("--no-packet", action="store_true", help="test an NBlood build without netcode")
    args = parser.parse_args()
    for attribute in ("binary", "assets", "engine_data", "stock_demos"):
        if getattr(args, attribute) is not None:
            setattr(args, attribute, getattr(args, attribute).resolve())
    require(os.environ.get("DISPLAY"), "demo menu check requires DISPLAY")
    args.renderer = 3
    root = args.output.resolve() if args.output else Path(tempfile.mkdtemp(prefix="blood-demo-menu-"))
    if args.output:
        root.mkdir(parents=True, exist_ok=False)
    library = build_driver(root)
    games = []
    result = {"passed": False, "failures": []}
    try:
        demo = record_input(args, root, library, games)
        check_cli(args, root, library, games, demo, "native-cli")
        check_input(args, root, library, games, demo)
        if args.stock_demos:
            stock = sorted(path for path in args.stock_demos.iterdir() if path.suffix.casefold() == ".dem")
            require(stock, "no DOS .dem files in the stock demo directory")
            for index, stock_demo in enumerate(stock):
                check_cli(args, root, library, games, stock_demo, f"stock-cli-{index}")
            check_stock_ui(args, root, library, games, stock[0])
        if not args.no_packet:
            check_packet(args, root, library, games)
        result["passed"] = True
    except (Failure, OSError, subprocess.TimeoutExpired) as error:
        result["failures"].append(str(error))
    finally:
        for game in reversed(games):
            game.stop()
        result["games"] = {game.name: game.result() for game in games}
        (root / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(("PASS" if result["passed"] else "FAIL") + f": {root / 'result.json'}", flush=True)
    for failure in result["failures"]:
        print(failure)
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
