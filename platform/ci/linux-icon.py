#!/usr/bin/env python3
"""Export the existing game icon for Linux desktop packages."""
import argparse
from pathlib import Path

from PIL import Image

sources = {"netblood": "blood", "rednukem": "rr"}
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("destination", type=Path)
parser.add_argument("game", choices=sources, nargs="?", default="netblood")
args = parser.parse_args()

repository = Path(__file__).resolve().parents[2]
args.destination.parent.mkdir(parents=True, exist_ok=True)
with Image.open(repository / "source" / sources[args.game] / "rsrc/game_icon.ico") as icon:
    icon.convert("RGBA").resize((48, 48), Image.Resampling.LANCZOS).save(args.destination)
