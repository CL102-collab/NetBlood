#!/usr/bin/env python3
"""Stage redistributable game resources and verify the release matrix."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[2]
GAMES = ("netblood", "rednukem")
DEFAULT_REPOSITORY = "CommonLoon102/NetBlood"
SNAPSHOT_VERSION = "0.0.0"
VERSION_COMPONENT = r"(?:0|[1-9][0-9]*)"
APPIMAGE_VERSION = rf"{VERSION_COMPONENT}\.{VERSION_COMPONENT}\.{VERSION_COMPONENT}"
# The common set is based on package jobs under ten minutes in GitHub Actions run 46936380994.
COMMON_APPIMAGE_TARGETS = (("x86_64", "linux/amd64", "standard"),)
APPIMAGE_TARGETS = (
    *COMMON_APPIMAGE_TARGETS,
    ("i686", "linux/386", "standard"),
    ("i686-nosse2", "linux/386", "nosse2"),
    ("armhf", "linux/arm/v7", "standard"),
    ("arm64", "linux/arm64", "standard"),
)
APPIMAGE_ARCHITECTURES = tuple(arch for arch, _, _ in APPIMAGE_TARGETS)
COMMON_PACKAGE_SUFFIXES = (
    "windows-x86_64.zip",
    "windows-i686.zip",
    "windows-xp-i686-nosse2.zip",
    "windows-arm64.zip",
    "macos-universal.zip",
    "freebsd-amd64.tar.xz",
)
PACKAGE_SUFFIXES = (*COMMON_PACKAGE_SUFFIXES, "netbsd-i386-nosse2.tar.xz")
PACKAGE_SETS = ("common", "full")
BROWSER_PACKAGE = "netblood-browser.zip"


def checked_version(version):
    if not re.fullmatch(APPIMAGE_VERSION, version):
        raise argparse.ArgumentTypeError(f"Expected an AppImage version in x.y.z form, got {version!r}")
    return version


def appimage_name(game, version, arch):
    return f"{game}-{version}-{arch}.AppImage"


def appimage_targets(package_set):
    return COMMON_APPIMAGE_TARGETS if package_set == "common" else APPIMAGE_TARGETS


def release_packages(version, package_set="full"):
    suffixes = COMMON_PACKAGE_SUFFIXES if package_set == "common" else PACKAGE_SUFFIXES
    packages = []
    for game in GAMES:
        packages.extend(f"{game}-{suffix}" for suffix in suffixes)
        packages.extend(appimage_name(game, version, arch) for arch, _, _ in appimage_targets(package_set))
    packages.append(BROWSER_PACKAGE)
    return packages


def git(*args):
    return subprocess.check_output(["git", "-C", str(ROOT), *args], text=True).strip()


def stage(destination, game="netblood"):
    revision = os.environ.get("NETBLOOD_REVISION") or git("rev-parse", "HEAD")
    epoch = os.environ.get("SOURCE_DATE_EPOCH") or git("show", "-s", "--format=%ct", "HEAD")
    server = os.environ.get("GITHUB_SERVER_URL", "https://github.com")
    repository = os.environ.get("GITHUB_REPOSITORY", DEFAULT_REPOSITORY)
    source_url = os.environ.get("NETBLOOD_SOURCE_URL") or f"{server}/{repository}"
    if not re.fullmatch(r"[0-9a-f]{40}", revision):
        raise ValueError("NETBLOOD_REVISION must be the full source commit SHA")
    destination.mkdir(parents=True, exist_ok=True)
    # Explicit allowlist: never stage a developer's game data, config, or saves.
    resources = [(ROOT / "README.md", "readme.txt"),
                 (ROOT / "AUTHORS.md", "AUTHORS.md"),
                 (ROOT / "platform/ci/thirdparty-notices.txt", "licenses/thirdparty-notices.txt")]
    if game == "rednukem":
        application, game_data = "Rednukem", "Duke Nukem 3D game data"
        resources += [(ROOT / "dn64widescreen.pk3", "dn64widescreen.pk3"),
                      (ROOT / "docs/rednukem-networking.md", "rednukem-networking.md"),
                      (ROOT / "package/common/lgpl-2.1.txt", "licenses/lgpl-2.1.txt")]
    else:
        application, game_data = "NetBlood", "Blood game data"
        resources += [(ROOT / "nblood.pk3", "nblood.pk3")]
    resources += [(ROOT / "package/common" / name, name) for name in
                  ("buildlic.txt", "gpl-2.0.txt", "gamecontrollerdb.txt")]
    resources += [(ROOT / path, "licenses/" + path.removeprefix("source/").replace("/", "-"))
                  for path in ("source/libtheora/COPYING", "source/libsmackerdec/COPYING",
                               "source/mimalloc/LICENSE", "source/voidwrap/license.txt",
                               "source/libxmp-lite/README", "source/blood/data/netcountry/IPVERSE-CC0.txt",
                               "source/blood/data/netcountry/FLAG-ICONS-MIT.txt",
                               "source/blood/data/netcountry/README.md",
                               "source/mbedtls/LICENSE", "source/picotls/LICENSE",
                               "source/picotls/deps/cifra/COPYING", "source/picotls/deps/micro-ecc/LICENSE.txt",
                               "source/quicly/LICENSE", "source/quicly/deps/klib/LICENSE")]
    for source, name in resources:
        target = destination / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
        target.chmod(0o644)
    (destination / "build-info.json").write_text(json.dumps({
        "application": application, "revision": revision, "source_date_epoch": int(epoch),
        "source": f"{source_url.rstrip('/')}/tree/{revision}",
        "game_data_included": False,
    }, indent=2) + "\n")
    (destination / "BUILD-NOTICE.txt").write_text(
        '"Build Engine & Tools" Copyright (c) 1993-1997 Ken Silverman\n'
        "Ken Silverman's official web site: http://www.advsys.net/ken\n"
        "See the included license file buildlic.txt for license info.\n\n"
        f"{game_data} is required and is not included. See readme.txt.\n"
        "The exact application source revision is recorded in build-info.json.\n")
    print(f"Staged {len(resources)} resources in {destination}")


def verify_release(directory, version, package_set="full"):
    packages = release_packages(version, package_set)
    expected = set(packages)
    actual = {p.name for p in directory.iterdir() if p.is_file()
              and (p.suffix in (".zip", ".deb", ".AppImage") or p.name.endswith(".tar.xz"))}
    if actual != expected:
        raise ValueError(f"Incomplete package matrix: missing={sorted(expected - actual)}, "
                         f"unexpected={sorted(actual - expected)}")
    checksums = []
    for name in packages:
        path = directory / name
        if path.stat().st_size < 1024:
            raise ValueError(f"Empty or implausibly small package: {name}")
        with path.open("rb") as stream:
            digest = hashlib.file_digest(stream, "sha256").hexdigest()
        checksums.append(f"{digest}  {name}\n")
    (directory / "SHA256SUMS").write_text("".join(checksums))
    print(f"All {len(packages)} packages present; wrote SHA256SUMS")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    stage_parser = commands.add_parser("stage")
    stage_parser.add_argument("--destination", type=Path, required=True)
    stage_parser.add_argument("--game", choices=GAMES, default="netblood")
    verify_parser = commands.add_parser("verify-release")
    verify_parser.add_argument("--directory", type=Path, required=True)
    verify_parser.add_argument("--version", type=checked_version, default=SNAPSHOT_VERSION)
    verify_parser.add_argument("--package-set", choices=PACKAGE_SETS, default="full")
    targets_parser = commands.add_parser("appimage-targets")
    targets_parser.add_argument("--package-set", choices=PACKAGE_SETS, required=True)
    version_parser = commands.add_parser("appimage-version")
    version_parser.add_argument("--version", type=checked_version,
                                default=os.environ.get("APPIMAGE_VERSION") or SNAPSHOT_VERSION)
    name_parser = commands.add_parser("appimage-name")
    name_parser.add_argument("--game", choices=GAMES, required=True)
    name_parser.add_argument("--arch", choices=APPIMAGE_ARCHITECTURES, required=True)
    name_parser.add_argument("--version", type=checked_version, default=SNAPSHOT_VERSION)
    args = parser.parse_args()
    if args.command == "stage":
        stage(args.destination, args.game)
    elif args.command == "verify-release":
        verify_release(args.directory, args.version, args.package_set)
    elif args.command == "appimage-targets":
        print(json.dumps([{"arch": arch, "platform": platform, "baseline": baseline}
                          for arch, platform, baseline in appimage_targets(args.package_set)]))
    elif args.command == "appimage-version":
        print(args.version)
    else:
        print(appimage_name(args.game, args.version, args.arch))


if __name__ == "__main__":
    main()
