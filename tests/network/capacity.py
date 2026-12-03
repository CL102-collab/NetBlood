#!/usr/bin/env python3
"""Join 16 real Blood players, move slot 15, and reject an excess connection."""

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

from cinematics import capture_window, focus_window, free_port
from password import tap
from run import Failure, Game, build_driver, records, require


CAPACITY = 16
STARTS = tuple((x, y, 0) for x in (-7168, -5632, -4096, -2560)
               for y in (-7968, -7456, -6944, -6432))


def status(game):
    offset = len(game.text())
    if not game.dedicated:
        focus_window(game)
    game.command_text("net_status")
    text = game.text()[offset:]
    sessions = records(text, "NET status ")
    require(sessions, f"{game.name}: missing network status")
    return {"session": sessions[-1],
            "players": {int(row["slot"]): row for row in records(text, "NET player ")},
            "scoreboard": sorted(int(row["slot"]) for row in records(text, "NET scoreboard "))}


def wait_status(game, predicate, description, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        state = status(game)
        if predicate(state):
            return state
        time.sleep(0.1)
    raise Failure(f"{game.name}: timed out waiting for {description}")


def main():
    repository = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, default=repository / "nblood")
    parser.add_argument("--assets", type=Path, required=True)
    parser.add_argument("--engine-data", type=Path, default=repository)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--timeout", type=float, default=60)
    parser.add_argument("--listen", action="store_true", help="count a local host player toward capacity")
    parser.add_argument("--scoreboard-screenshot", action="store_true", help="capture the compact scoreboard")
    args = parser.parse_args()
    for name in ("binary", "assets", "engine_data"):
        setattr(args, name, getattr(args, name).resolve())
    require(os.environ.get("DISPLAY"), "clients need DISPLAY (use an Xvfb wrapper)")
    require(args.binary.is_file() and args.assets.is_dir(), "build executable and supply game assets first")
    root = args.output.resolve() if args.output else Path(tempfile.mkdtemp(prefix="netblood-capacity-"))
    if args.output:
        root.mkdir(parents=True, exist_ok=False)
    print(f"Capacity evidence: {root}", flush=True)
    source_binary = args.binary
    args.binary = root / "nblood-tested"
    shutil.copy2(source_binary, args.binary)
    library = build_driver(root)
    spec = importlib.util.spec_from_file_location("coop_lives_fixture", Path(__file__).with_name("coop-lives-fixture.py"))
    fixture = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fixture)
    map_name = "NBCAPACITY.MAP"
    fixtures = {map_name: fixture.lives_map(starts=STARTS)}
    port = free_port()
    games = []
    result = {"passed": False, "source_binary": str(source_binary), "listen": args.listen,
              "binary_sha256": hashlib.sha256(args.binary.read_bytes()).hexdigest(), "failures": []}

    def connect(name, slot=None):
        game = Game(name, args, root, library, port, initial_files=fixtures)
        games.append(game)
        if slot is not None:
            game.wait(lambda text: f"NET client slot={slot} snapshot=" in text,
                      f"initial snapshot in slot {slot}", args.timeout)
            focus_window(game)
            game.command_text("vidmode 640 400 8 0\nr_upscalefactor 2\nr_maxfps 30")
        return game

    def stop(game):
        if not game.dedicated and game.process.poll() is None:
            focus_window(game)
        game.stop()

    def full(state):
        expected = list(range(CAPACITY))
        return sorted(state["players"]) == expected and state["scoreboard"] == expected

    try:
        dedicated = not args.listen
        arguments = ["-server", str(CAPACITY), "-port", str(port), "-gametype", "coop", f"-map={map_name}"]
        if dedicated:
            arguments.insert(0, "-dedicated")
        server = Game("server", args, root, library, port, dedicated=dedicated,
                      launch_arguments=arguments, initial_files=fixtures)
        games.append(server)
        server.wait(lambda text: "NET server_tick=" in text, "server advances", args.timeout)

        for slot in range(int(args.listen), CAPACITY):
            high_client = connect(f"client-{slot}", slot)
        result["server_full"] = wait_status(server, full, "server sees all players", args.timeout)
        result["client_full"] = wait_status(high_client, full, "client sees all players", args.timeout)
        highest_slot = CAPACITY - 1
        before = result["server_full"]["players"][highest_slot]
        require(tuple(int(before[axis]) for axis in ("x", "y")) == STARTS[highest_slot][:2],
                "highest slot did not use its indexed map start")

        focus_window(high_client)
        high_client.key(26, True)  # W: ordinary forward movement.
        try:
            high_client.input_barrier()
            time.sleep(0.4)
        finally:
            high_client.key(26, False)
        high_client.input_barrier()
        after = status(server)["players"][highest_slot]
        require(int(after["x"]) > int(before["x"]) and int(after["ack"]) > int(before["ack"]),
                "highest slot's input did not move its authoritative player")
        result["slot15_movement"] = {"before": before, "after": after}

        if args.scoreboard_screenshot:
            focus_window(high_client)
            high_client.command_text('bind F11 "gamefunc_Show_Scoreboard"')
            high_client.key(68, True)
            try:
                high_client.input_barrier()
                result["scoreboard_screenshot"] = capture_window(high_client, root / "scoreboard-16.png")
            finally:
                high_client.key(68, False)

        excess = connect("client-over-capacity")
        excess.wait(lambda text: "NET rejected: Server full" in text, "server-full rejection", args.timeout)
        require(full(status(server)), "a rejected connection changed the active roster")
        focus_window(excess)
        tap(excess, 67)  # F10 opens Quit from the connection screen.
        tap(excess, 28)  # Y confirms.
        excess.process.wait(timeout=10)
        excess.stop()
        stop(high_client)
        wait_status(server, lambda state: highest_slot not in state["players"], "slot 15 leaves", args.timeout)
        connect("client-slot15-rejoin", highest_slot)
        result["rejoined"] = wait_status(server, full, "slot 15 can be reused", args.timeout)

        for game in reversed(games):
            stop(game)
            require(game.process.returncode == 0 and not game.forced, f"{game.name}: unclean shutdown")
        result["passed"] = True
    except (Failure, OSError, subprocess.SubprocessError) as error:
        result["failures"].append(str(error))
    finally:
        for game in reversed(games):
            if game.events is not None:
                game.stop()
        result["games"] = {game.name: game.result() for game in games}
        (root / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(("PASS" if result["passed"] else "FAIL") + f": {root / 'result.json'}", flush=True)
    for failure in result["failures"]:
        print(failure)
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
