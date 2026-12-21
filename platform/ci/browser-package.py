# SPDX-License-Identifier: GPL-2.0-or-later
"""Stage the browser games for Pages or package them for local play."""

import argparse
import hashlib
from io import BytesIO
import json
import os
from pathlib import Path
import re
import shutil
from stat import S_IFREG
import subprocess
from tempfile import TemporaryDirectory
from time import gmtime
from urllib.parse import urlsplit
from urllib.request import urlopen
from zipfile import BadZipFile, ZIP_DEFLATED, ZipFile, ZipInfo

from package import DEFAULT_REPOSITORY, ROOT, git


BROWSER = ROOT / "website/browser"
BROWSER_ASSETS = (
    "index.html", "launcher.css", "launcher.js", "game-files.js", "audio.js", "audio-worklet.js",
    "native-transport.js", "native-transport-certs.js", "site-config.js", "isolation-worker.js",
    "build/nblood.mjs", "build/nblood.wasm", "build/rednukem.mjs", "build/rednukem.wasm",
    "build/software/nblood.mjs", "build/software/nblood.wasm",
    "build/software/rednukem.mjs", "build/software/rednukem.wasm",
)
LOCAL_FILES = (
    "README.md", "Play-In-Browser.bat", "Play-In-Browser.command", "Play-In-Browser.sh",
    "serve-browser-game.py", "gamespy.py",
    "server/README.md", "server/directory.example.json", "server/server.example.json",
)
REPO_NOTICES = (
    ("AUTHORS.md", "AUTHORS.md"),
    ("package/common/buildlic.txt", "BUILDLIC.TXT"),
    ("package/common/gpl-2.0.txt", "licenses/gpl-2.0.txt"),
    ("package/common/lgpl-2.1.txt", "licenses/lgpl-2.1.txt"),
    ("platform/ci/thirdparty-notices.txt", "licenses/thirdparty-notices.txt"),
    ("source/libtheora/COPYING", "licenses/Theora-COPYING.txt"),
    ("source/libsmackerdec/COPYING", "licenses/Smacker-COPYING.txt"),
    ("source/libxmp-lite/README", "licenses/libxmp-lite-README.txt"),
    ("source/blood/data/netcountry/FLAG-ICONS-MIT.txt", "licenses/FLAG-ICONS-MIT.txt"),
    ("source/blood/data/netcountry/IPVERSE-CC0.txt", "licenses/IPVERSE-CC0.txt"),
)
EMSCRIPTEN_LICENSES = (
    ("LICENSE", "Emscripten.txt"),
    ("system/lib/libc/musl/COPYRIGHT", "musl-COPYRIGHT.txt"),
    ("system/lib/libcxx/LICENSE.TXT", "libcxx.txt"),
    ("system/lib/libcxxabi/LICENSE.TXT", "libcxxabi.txt"),
    ("system/lib/compiler-rt/LICENSE.TXT", "compiler-rt.txt"),
    ("cache/ports/sdl2/SDL-release-2.32.8/LICENSE.txt", "SDL2.txt"),
)
PYTHON_WINDOWS_URL = "https://www.python.org/ftp/python/3.14.11/python-3.14.11-embed-amd64.zip"
# Published in the CPython entry of the release's SPDX file.
PYTHON_WINDOWS_SHA256 = "52b9775fe08eb7344068fb2ea161482cd78fdccbbe921603271cd60aaaec5964"


def copy_file(source, destination):
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, destination)
    destination.chmod(0o755 if source.stat().st_mode & 0o111 else 0o644)


def stage(destination, emscripten, revision, *, server_list_url=""):
    launcher_version = revision
    if server_list_url:
        url = urlsplit(server_list_url)
        if (url.scheme != "https" or not url.hostname or url.username is not None
                or url.password is not None or url.fragment or url.port == 0):
            raise ValueError("BROWSER_SERVER_LIST_URL must be an absolute HTTPS URL without credentials or a fragment")
        # Pages can deploy the same source revision with a different server list URL.
        launcher_version += "-" + hashlib.sha256(server_list_url.encode()).hexdigest()[:16]

    for name in BROWSER_ASSETS:
        copy_file(BROWSER / name, destination / name)
    for source, name in REPO_NOTICES:
        copy_file(ROOT / source, destination / name)
    for source, name in EMSCRIPTEN_LICENSES:
        copy_file(emscripten / source, destination / "licenses" / name)

    index = destination / "index.html"
    html, updated = re.subn(r'\./launcher\.js(?:\?v=[^\"]*)?', f"./launcher.js?v={launcher_version}",
                            index.read_text(encoding="utf-8"), count=1)
    if not updated:
        raise ValueError("Couldn't find the launcher script in the browser page")
    index.write_text(html, encoding="utf-8")
    with (destination / "site-config.js").open("a", encoding="utf-8") as config:
        config.write(f'\nsiteConfig.buildRevision = "{revision}";\n')
        if server_list_url:
            config.write(f"siteConfig.serverListURL = {json.dumps(server_list_url)};\n")

    server = os.environ.get("GITHUB_SERVER_URL", "https://github.com")
    repository = os.environ.get("GITHUB_REPOSITORY", DEFAULT_REPOSITORY)
    source_url = os.environ.get("NETBLOOD_SOURCE_URL") or f"{server.rstrip('/')}/{repository}"
    (destination / "BUILD-NOTICE.txt").write_text(
        '// "Build Engine & Tools" Copyright (c) 1993-1997 Ken Silverman\n'
        "// Ken Silverman's official web site: \"http://www.advsys.net/ken\"\n"
        '// See the included license file "BUILDLIC.TXT" for license info.\n\n'
        f"Corresponding source: {source_url.rstrip('/')}/tree/{revision}\n",
        encoding="utf-8",
    )


def stage_windows_python(destination):
    with urlopen(PYTHON_WINDOWS_URL, timeout=60) as response:
        distribution = response.read()
    if hashlib.sha256(distribution).hexdigest() != PYTHON_WINDOWS_SHA256:
        raise ValueError("Windows Python download has an unexpected SHA-256 digest")
    with ZipFile(BytesIO(distribution)) as archive:
        archive.extractall(destination)


def stage_gamespy_defaults(destination):
    registrations = {}
    for game, prefix in (("blood", "NBLOOD"), ("duke", "REDNUKEM")):
        name = os.environ.get(f"{prefix}_GAMENAME", "")
        cipher = os.environ.get(f"{prefix}_CIPHER", "")
        if not (name or cipher):
            continue
        if not re.fullmatch(r"[A-Za-z0-9_]{1,20}", name) or not re.fullmatch(r"[A-Za-z0-9]{6}", cipher):
            raise ValueError(f"Set a registered GameSpy game name and six-character cipher for {prefix}")
        registrations[game] = {"name": name, "cipher": cipher}
    if registrations:
        (destination / "server/gamespy-defaults.json").write_text(json.dumps(registrations) + "\n", encoding="utf-8")


def package_zip(destination, emscripten, revision):
    epoch = int(os.environ.get("SOURCE_DATE_EPOCH") or git("show", "-s", "--format=%ct", revision))
    # ZIP timestamps cannot represent dates before 1980. Use UTC for stable builds.
    timestamp = gmtime(max(epoch, 315532800))[:6]
    destination.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix=".browser-package-", dir=destination.parent) as temp:
        stage_dir = Path(temp) / "stage"
        stage(stage_dir, emscripten, revision)
        for name in LOCAL_FILES:
            copy_file(BROWSER / name, stage_dir / name)
        stage_gamespy_defaults(stage_dir)
        stage_windows_python(stage_dir / "python")

        zip_path = Path(temp) / "browser.zip"
        with ZipFile(zip_path, "w") as archive:
            for path in sorted(stage_dir.rglob("*")):
                if path.is_file():
                    member = ZipInfo(path.relative_to(stage_dir).as_posix(), timestamp)
                    member.create_system = 3  # Store Unix mode bits on every build host.
                    mode = 0o755 if path.stat().st_mode & 0o111 else 0o644
                    member.external_attr = (S_IFREG | mode) << 16
                    member.compress_type = ZIP_DEFLATED
                    with path.open("rb") as source, archive.open(member, "w") as target:
                        shutil.copyfileobj(source, target)
        zip_path.replace(destination)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("stage", "zip"))
    parser.add_argument("--destination", type=Path, required=True)
    parser.add_argument("--emscripten", type=Path, required=True)
    args = parser.parse_args()
    try:
        revision = os.environ.get("GITHUB_SHA") or os.environ.get("NETBLOOD_REVISION") or git("rev-parse", "HEAD")
        if not re.fullmatch(r"[0-9a-f]{40}", revision):
            raise ValueError("Expected the full source commit SHA")
        if args.command == "stage":
            server_list_url = os.environ.get("BROWSER_SERVER_LIST_URL", "").strip()
            stage(args.destination, args.emscripten, revision, server_list_url=server_list_url)
        else:
            package_zip(args.destination, args.emscripten, revision)
    except (OSError, ValueError, BadZipFile, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Browser packaging failed: {error}\n")


if __name__ == "__main__":
    main()
