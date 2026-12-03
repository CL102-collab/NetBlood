#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the native Linux URL registration code without game assets.

Requires a C++ compiler, gio and desktop-file-validate. All desktop registration
is isolated under temporary HOME/XDG directories; the user's handler is untouched.
"""

import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time


ROOT = Path(__file__).resolve().parents[2]
HELPER = r'''
#include "neturireg.h"
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <unistd.h>
int main(int argc, char** argv)
{
    std::string error;
    if (argc == 3 && std::strcmp(argv[1], "--register-discord") == 0)
    {
        if (neturi::registerDiscordHandler(argv[2], error)) return 0;
        std::cerr << error << '\n';
        return 1;
    }
    if (argc == 1 || (argc == 2 && std::strcmp(argv[1], "--ensure") == 0))
    {
        bool const registered = argc == 1 ? neturi::registerHandler(error) : neturi::ensureHandlerRegistered(error);
        if (registered) return 0;
        std::cerr << error << '\n';
        return 1;
    }
    if (!neturi::prepareLaunch(error))
    {
        std::cerr << error << '\n';
        return 1;
    }
    char* cwd = getcwd(nullptr, 0);
    if (!cwd) return 2;
    std::ofstream file(std::getenv("NETBLOOD_URI_TEST_LOG"), std::ios::binary);
    file << cwd << '\0';
    for (int i = 0; i < argc; ++i) file << argv[i] << '\0';
    std::free(cwd);
    return file ? 0 : 3;
}
'''


def run(argv, env, **kwargs):
    return subprocess.run(argv, env=env, text=True, capture_output=True, **kwargs)


def expect_launch(launch_log, arguments, *, allow_root_slash=False):
    expected = [arguments + [""]]
    if allow_root_slash:
        # gio launch can add a root slash when the URI has an empty path.
        expected.append([*arguments[:-1], arguments[-1] + "/", ""])
    deadline = time.monotonic() + 5
    actual = None
    while time.monotonic() < deadline:
        if launch_log.exists():
            actual = launch_log.read_bytes().decode().split("\0")
            if actual in expected:
                return
        time.sleep(0.02)
    raise AssertionError((actual, expected))


def test_automatic_registration(base, executable, env):
    profile = base / "automatic"
    profile.mkdir()
    fake_tools_path = env["PATH"]
    env = dict(env, PATH=os.environ.get("PATH", ""), DE="generic", XDG_CURRENT_DESKTOP="",
               XDG_CONFIG_HOME=str(profile / "config"), XDG_DATA_HOME=str(profile / "data"),
               XDG_CONFIG_DIRS=str(profile / "system-config"), XDG_DATA_DIRS=str(profile / "system-data"))
    registered_name = "netblood.desktop"
    mime = "x-scheme-handler/netblood"
    desktop = Path(env["XDG_DATA_HOME"]) / "applications" / registered_name
    mimeapps = Path(env["XDG_CONFIG_HOME"]) / "mimeapps.list"
    launch_log = Path(env["NETBLOOD_URI_TEST_LOG"])
    uri = "netblood://example.com:23513"

    result = run([str(executable), "--ensure"], env, cwd="/")
    assert result.returncode == 0, result
    assert f"{mime}={registered_name}" in mimeapps.read_text()
    first_handler = desktop.read_bytes()
    result = run(["gio", "open", uri], env, cwd="/")
    assert result.returncode == 0, result
    expect_launch(launch_log, [str(executable.parent), str(executable), "-connect-uri", uri], allow_root_slash=True)

    other_copy = profile / "another-copy"
    shutil.copy2(executable, other_copy)
    result = run([str(other_copy), "--ensure"], env, cwd="/")
    assert result.returncode == 0, result
    assert desktop.read_bytes() == first_handler

    other_handler = desktop.with_name("other-handler.desktop")
    other_handler.write_text("[Desktop Entry]\nType=Application\nName=Other handler\n"
                             f"Exec=/bin/true %u\nMimeType={mime};\n")
    result = run(["xdg-mime", "default", other_handler.name, mime], env)
    assert result.returncode == 0, result
    selected_handler = mimeapps.read_bytes()
    assert f"{mime}={other_handler.name}" in selected_handler.decode()
    result = run([str(other_copy), "--ensure"], env, cwd="/")
    assert result.returncode == 0, result
    assert desktop.read_bytes() == first_handler and mimeapps.read_bytes() == selected_handler

    result = run([str(other_copy)], env, cwd="/")
    assert result.returncode == 0, result
    assert f"{mime}={registered_name}" in mimeapps.read_text()
    launch_log.unlink()
    result = run(["gio", "open", uri], env, cwd="/")
    assert result.returncode == 0, result
    expect_launch(launch_log, [str(other_copy.parent), str(other_copy), "-connect-uri", uri], allow_root_slash=True)
    launch_log.unlink()

    retry_env = dict(env, XDG_DATA_HOME=str(profile / "retry-data"), XDG_CONFIG_HOME=str(profile / "retry-config"))
    failing = dict(retry_env, PATH=fake_tools_path, NETBLOOD_XDG_TEST_STATUS="4")
    result = run([str(executable), "--ensure"], failing, cwd="/")
    assert result.returncode == 1 and "exit status 4" in result.stderr, result
    assert not (Path(retry_env["XDG_DATA_HOME"]) / "applications" / registered_name).exists()
    result = run([str(executable), "--ensure"], retry_env, cwd="/")
    assert result.returncode == 0, result
    assert f"{mime}={registered_name}" in (Path(retry_env["XDG_CONFIG_HOME"]) / "mimeapps.list").read_text()


def main():
    for tool in (os.environ.get("CXX", "c++"), "gio", "xdg-mime", "desktop-file-validate"):
        if not shutil.which(tool):
            raise RuntimeError(f"Required test tool missing: {tool}")
    with tempfile.TemporaryDirectory(prefix="netblood-uri-registration-") as temporary:
        base = Path(temporary)
        source = base / "registration.cpp"
        source.write_text(HELPER)
        executable = base / "registration"
        subprocess.run([
            os.environ.get("CXX", "c++"), "-std=c++11", "-Wall", "-Wextra", "-Werror",
            "-I" + str(ROOT / "source/blood/src"), str(source),
            str(ROOT / "source/blood/src/neturireg.cpp"), "-o", str(executable),
        ], check=True)
        tools = base / "tools"
        tools.mkdir()
        fake = tools / "xdg-mime"
        fake.write_text("#!/usr/bin/python3\nimport json, os, sys\n"
                        "if sys.argv[1:3] == ['query', 'default']: sys.exit(0)\n"
                        "open(os.environ['NETBLOOD_XDG_TEST_LOG'], 'w').write(json.dumps(sys.argv[1:]))\n"
                        "sys.exit(int(os.environ.get('NETBLOOD_XDG_TEST_STATUS', '0')))\n")
        fake.chmod(0o755)
        home = base / "home"
        home.mkdir()
        env = dict(os.environ, HOME=str(home), XDG_DATA_HOME=str(base / "data"),
                   XDG_CONFIG_HOME=str(base / "config"),
                   PATH=str(tools) + os.pathsep + os.environ.get("PATH", ""),
                   NETBLOOD_XDG_TEST_LOG=str(base / "xdg.json"),
                   NETBLOOD_URI_TEST_LOG=str(base / "launched"))
        env.pop("APPIMAGE", None)
        env.pop("APPDIR", None)
        test_automatic_registration(base, executable, env)
        expected = ["default", "netblood.desktop", "x-scheme-handler/netblood"]
        uri = "netblood://example.com:23513"
        application_id = "1234567890123456789"
        discord_scheme = "discord-" + application_id
        discord_desktop = "netblood-" + discord_scheme + ".desktop"
        discord_mime = "x-scheme-handler/" + discord_scheme
        directories = ["plain", "a space", 'a "quote"', "a \\slash", "$dollar `tick`",
                       "percent %f %u %%", "a=b", "caf\u00e9", "trailing space "]
        for name in directories:
            directory = base / name
            directory.mkdir()
            installed = directory / "NetBlood"
            shutil.copyfile(executable, installed)
            installed.chmod(0o755)
            result = run([str(installed)], env, cwd="/")
            assert result.returncode == 0, (name, result.stderr)
            assert json.loads(Path(env["NETBLOOD_XDG_TEST_LOG"]).read_text()) == expected
            desktop = Path(env["XDG_DATA_HOME"]) / "applications/netblood.desktop"
            result = run(["desktop-file-validate", str(desktop)], env)
            assert result.returncode == 0, (name, result.stdout, result.stderr, desktop.read_text())
            launch_log = Path(env["NETBLOOD_URI_TEST_LOG"])
            launch_log.unlink(missing_ok=True)
            result = run(["gio", "launch", str(desktop), uri], env, cwd="/")
            assert result.returncode == 0, (name, result.stderr, desktop.read_text())
            expect_launch(launch_log, [str(directory), str(installed), "-connect-uri", uri], allow_root_slash=True)
            result = run([str(installed), "--register-discord", application_id], env, cwd="/")
            assert result.returncode == 0, (name, result.stderr)
            assert json.loads(Path(env["NETBLOOD_XDG_TEST_LOG"]).read_text()) == [
                "default", discord_desktop, discord_mime]
            desktop = Path(env["XDG_DATA_HOME"]) / "applications" / discord_desktop
            result = run(["desktop-file-validate", str(desktop)], env)
            assert result.returncode == 0, (name, result.stdout, result.stderr, desktop.read_text())
            actual_env = dict(env, PATH=os.environ.get("PATH", ""))
            result = run(["xdg-mime", "default", discord_desktop, discord_mime], actual_env)
            assert result.returncode == 0, (name, result.stderr)
            launch_log.unlink(missing_ok=True)
            # Even a hostile URI must remain a single trailing argument, never
            # additional game options or shell expansions.
            discord_uri = discord_scheme + "://--connect-uri/$touch%20ignored?%22%20-dedicated"
            result = run(["gio", "open", discord_uri], actual_env, cwd="/")
            assert result.returncode == 0, (name, result.stderr, desktop.read_text())
            expect_launch(launch_log, [str(directory), str(installed), "-discord-launch", application_id, discord_uri])
        # An AppImage's mounted engine is temporary. Both URL handlers must
        # launch its persistent outer executable, including paths with spaces.
        appimage_dir = base / "AppImage install"
        appimage_dir.mkdir()
        appimage = appimage_dir / "NetBlood.AppImage"
        shutil.copyfile(executable, appimage)
        appimage.chmod(0o755)
        appimage_env = dict(env, APPIMAGE=str(appimage), APPDIR=str(base / "mount"))
        for arguments, desktop_name, launch_arguments in (
            ([], "netblood.desktop", ["-connect-uri", uri]),
            (["--register-discord", application_id], discord_desktop,
             ["-discord-launch", application_id, "discord-" + application_id + "://"]),
        ):
            result = run([str(executable), *arguments], appimage_env, cwd="/")
            assert result.returncode == 0, result.stderr
            desktop = Path(env["XDG_DATA_HOME"]) / "applications" / desktop_name
            assert str(appimage).replace(" ", "\\s") in desktop.read_text(), desktop.read_text()
            result = run(["desktop-file-validate", str(desktop)], appimage_env)
            assert result.returncode == 0, result.stderr
            launch_log = Path(env["NETBLOOD_URI_TEST_LOG"])
            launch_log.unlink(missing_ok=True)
            result = run(["gio", "launch", str(desktop), launch_arguments[-1]], appimage_env, cwd="/")
            assert result.returncode == 0, result.stderr
            expect_launch(launch_log, [str(appimage_dir), str(appimage), *launch_arguments], allow_root_slash=True)
        for invalid_image in ("relative.AppImage", str(base / "missing.AppImage"),
                              str(appimage_dir), str(base / "invalid\nname")):
            result = run([str(executable)], dict(appimage_env, APPIMAGE=invalid_image))
            assert result.returncode == 1 and result.stderr.strip(), result
        appimage.chmod(0o644)
        result = run([str(executable)], appimage_env)
        assert result.returncode == 1 and "executable file" in result.stderr, result
        desktop = Path(env["XDG_DATA_HOME"]) / "applications" / discord_desktop
        original_contents = desktop.read_bytes()
        for invalid_id in ("", "0", "000", "18446744073709551616", "123456789012345678901",
                           "12a", "+12", " 12", "12\n", "12/../../bad", "12;echo", '12"',
                           "$(touch bad)", "12%1", "12\\42", "12\u0661"):
            result = run([str(executable), "--register-discord", invalid_id], env)
            assert result.returncode == 1 and "Application ID" in result.stderr, (invalid_id, result)
            assert desktop.read_bytes() == original_contents
        for valid_id in ("1", "18446744073709551615"):
            result = run([str(executable), "--register-discord", valid_id], env)
            assert result.returncode == 0, (valid_id, result.stderr)
        directory = base / "unsafe%=path"
        directory.mkdir()
        installed = directory / "NetBlood"
        shutil.copyfile(executable, installed)
        installed.chmod(0o755)
        result = run([str(installed)], env)
        assert result.returncode == 1 and "contains both '%' and '='" in result.stderr
        result = run([str(installed), "--register-discord", application_id], env)
        assert result.returncode == 1 and "contains both '%' and '='" in result.stderr
        fallback = dict(env)
        fallback.pop("XDG_DATA_HOME")
        assert run([str(executable)], fallback).returncode == 0
        assert (home / ".local/share/applications/netblood.desktop").is_file()
        for bad in ("relative", str(base / "bad\npath")):
            invalid = dict(env, XDG_DATA_HOME=bad)
            result = run([str(executable)], invalid)
            assert result.returncode == 1 and result.stderr.strip(), result
            invalid = dict(env, XDG_CONFIG_HOME=bad)
            result = run([str(executable), "--register-discord", application_id], invalid)
            assert result.returncode == 1 and result.stderr.strip(), result
        invalid = dict(env)
        invalid.pop("HOME")
        invalid.pop("XDG_DATA_HOME")
        assert "Set HOME" in run([str(executable)], invalid).stderr
        invalid = dict(env, PATH=str(base / "missing-tools"))
        assert "xdg-mime is missing" in run([str(executable)], invalid).stderr
        invalid = dict(env, NETBLOOD_XDG_TEST_STATUS="4")
        assert "exit status 4" in run([str(executable)], invalid).stderr
        blocked = base / "not-a-directory"
        blocked.write_text("file")
        invalid = dict(env, XDG_DATA_HOME=str(blocked))
        assert "not a directory" in run([str(executable)], invalid).stderr
        print(f"URL registration: {len(directories)} NetBlood + {len(directories)} Discord GIO launches, "
              "automatic registration, replacement, retry, Discord ID validation and failure cases passed")


if __name__ == "__main__":
    main()
