#!/usr/bin/env python3
"""Assemble and audit a self-contained, two-architecture macOS application."""
import argparse
import hashlib
import os
import pathlib
import plistlib
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import zipfile

ARCHITECTURES = ("x86_64", "arm64")
NATIVE = sys.platform == "darwin"


def macho_tool(native, llvm):
    return native if NATIVE else f"llvm-{llvm}{os.environ.get('LLVM_SUFFIX', '-20')}"


def run(*args):
    return subprocess.check_output(args, text=True)


def dependencies(path, arch):
    return {line.strip().split(" (", 1)[0]
            for line in run(macho_tool("otool", "otool"), "-arch", arch, "-L", path).splitlines()
            if line.startswith("\t")}


def linux_signer(work):
    version = "0.29.0"
    release = f"apple-codesign-{version}-x86_64-unknown-linux-musl"
    sha256 = "dbe85cedd8ee4217b64e9a0e4c2aef92ab8bcaaa41f20bde99781ff02e600002"
    archive = work / "downloads" / f"{release}.tar.gz"
    archive.parent.mkdir(parents=True, exist_ok=True)
    if not archive.is_file():
        with tempfile.TemporaryDirectory(dir=archive.parent) as directory:
            download = pathlib.Path(directory) / archive.name
            run("curl", "--fail", "--location", "--retry", "3", "--output", download,
                f"https://github.com/indygreg/apple-platform-rs/releases/download/apple-codesign/{version}/{archive.name}")
            if hashlib.sha256(download.read_bytes()).hexdigest() != sha256:
                raise SystemExit(f"SHA256 mismatch for {archive.name}")
            download.replace(archive)
    if hashlib.sha256(archive.read_bytes()).hexdigest() != sha256:
        raise SystemExit(f"SHA256 mismatch for {archive}; remove it and run the build again")
    signer = work / "tools" / "rcodesign"
    signer.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=signer.parent) as directory:
        executable = pathlib.Path(directory) / signer.name
        with tarfile.open(archive) as source, source.extractfile(f"{release}/rcodesign") as binary:
            with executable.open("xb") as destination:
                shutil.copyfileobj(binary, destination)
        executable.chmod(0o755)
        executable.replace(signer)
    return signer


def verify_adhoc_signature(signer, path, metadata=()):
    # rcodesign's verify command treats an empty CMS field as an error. For
    # ad-hoc signatures, check the CodeDirectory's SHA256 hashes instead.
    for index in range(len(ARCHITECTURES)):
        options = ("--config-file", "/dev/null", "--universal-index", str(index))
        directory = subprocess.check_output((signer, "extract", *options, "code-directory-raw", path))
        (magic, length, _, flags, hash_offset, _, n_special, n_pages, _,
         hash_size, hash_type, _, page_shift) = struct.unpack_from(">9I4B", directory)
        if (magic, length, hash_size, hash_type) != (0xFADE0C02, len(directory), 32, 2) or not flags & 2:
            raise SystemExit(f"Invalid ad-hoc CodeDirectory for slice {index} of {path.name}")
        expected = [directory[offset:offset + hash_size].hex() for offset in
                    range(hash_offset, hash_offset + n_pages * hash_size, hash_size)]
        actual = run(signer, "compute-code-hashes", *options, "--page-size", str(1 << page_shift), path)
        if not expected or actual.splitlines() != expected:
            raise SystemExit(f"Invalid code hashes for slice {index} of {path.name}")
        for slot, file in metadata:
            offset = hash_offset - slot * hash_size
            if slot > n_special or directory[offset:offset + hash_size] != hashlib.sha256(file.read_bytes()).digest():
                raise SystemExit(f"Invalid signature hash for {file.name} in slice {index} of {path.name}")


def zip_app(app, archive):
    archive.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=archive.parent, delete=False) as temporary:
        try:
            with zipfile.ZipFile(temporary, "w", compression=zipfile.ZIP_DEFLATED) as output:
                for path in (app, *sorted(app.rglob("*"))):
                    # Preserve the app root and Unix modes, including the executable bit.
                    output.write(path, path.relative_to(app.parent))
            path = pathlib.Path(temporary.name)
            path.chmod(0o644)
            path.replace(archive)
        finally:
            pathlib.Path(temporary.name).unlink(missing_ok=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--game", choices=("netblood", "rednukem"), default="netblood")
    parser.add_argument("--build-root", required=True, type=pathlib.Path)
    parser.add_argument("--destination", required=True, type=pathlib.Path)
    parser.add_argument("--archive", type=pathlib.Path)
    args = parser.parse_args()
    repo = pathlib.Path(__file__).resolve().parents[2]
    work, app = args.build_root.resolve(), args.destination.resolve()
    if args.archive and args.archive.resolve().is_relative_to(app):
        parser.error("--archive must be outside the app directory")
    if app.exists():
        shutil.rmtree(app)
    contents = app / "Contents"
    frameworks = contents / "Frameworks"
    resources = contents / "Resources"
    executables = contents / "MacOS"
    for path in (frameworks, resources, executables):
        path.mkdir(parents=True)
    run(sys.executable, str(repo / "platform/ci/package.py"), "stage",
        "--game", args.game, "--destination", str(resources))
    if args.game == "rednukem":
        display_name, template, executable, icon = "Rednukem", "Rednukem", "rednukem", "eduke32.icns"
        game_files = "Supply your own Duke Nukem 3D game files. See readme.txt and rednukem-networking.md."
    else:
        display_name, template, executable, icon = "NetBlood", "NBlood", "NBlood", "nblood.icns"
        game_files = "Supply your own Blood 1.21 game files in the startup window."
    for name in (icon, "game.png"):
        shutil.copy2(repo / f"platform/Apple/bundles/{template}.app/Contents/Resources" / name, resources)
    lipo = macho_tool("lipo", "lipo")
    install_name_tool = macho_tool("install_name_tool", "install-name-tool")
    binary = executables / executable
    run(lipo, "-create", work / "x86_64" / executable.lower(),
        work / "arm64" / executable.lower(), "-output", binary)
    binary.chmod(0o755)
    for arch in ARCHITECTURES:
        if not any("/Metal.framework/" in dependency for dependency in dependencies(binary, arch)):
            raise SystemExit(f"Native Metal framework missing from the {arch} executable")

    # FLAC and VPX are linked statically. SDL is the only bundled dylib; audit
    # its transitive dependencies instead of trusting the build environment.
    sdl_name = "libSDL2-2.0.0.dylib"
    sdl = frameworks / sdl_name
    run(lipo, "-create", work / "x86_64/prefix/lib" / sdl_name,
        work / "arm64/prefix/lib" / sdl_name, "-output", sdl)
    dylibs = (sdl,)
    bundled = {path.name for path in dylibs}
    for path in (binary, *dylibs):
        run(lipo, path, "-verify_arch", *ARCHITECTURES)
        install_names = {name for arch in ARCHITECTURES for name in dependencies(path, arch)}
        for dependency in sorted(install_names):
            if dependency.startswith(("/usr/lib/", "/System/Library/")):
                continue
            name = pathlib.PurePosixPath(dependency).name
            if name not in bundled:
                raise SystemExit(f"Unbundled dependency in {path.name}: {dependency}")
            if dependency != "@rpath/" + name:
                run(install_name_tool, "-change", dependency, "@rpath/" + name, path)
        if path in dylibs:
            run(install_name_tool, "-id", "@rpath/" + path.name, path)
    run(install_name_tool, "-add_rpath", "@executable_path/../Frameworks", binary)
    for path in (binary, *dylibs):
        for arch in ARCHITECTURES:
            for dependency in dependencies(path, arch):
                if not dependency.startswith(("/usr/lib/", "/System/Library/", "@rpath/")):
                    raise SystemExit(f"Non-relocatable dependency in the {arch} {path.name}: {dependency}")

    license_dir = resources / "licenses"
    license_dir.mkdir(exist_ok=True)
    for source, target in (("SDL2/LICENSE.txt", "SDL2.txt"), ("FLAC/COPYING.Xiph", "FLAC.txt"),
                           ("libvpx/LICENSE", "libvpx.txt"), ("libvpx/PATENTS", "libvpx-PATENTS.txt")):
        shutil.copy2(work / "src" / source, license_dir / target)
    if not NATIVE:
        shutil.copy2(work / "toolchain" / "compiler-rt-LICENSE.txt", license_dir / "compiler-rt.txt")
    info = {
        "CFBundleDevelopmentRegion": "English", "CFBundleDisplayName": display_name,
        "CFBundleExecutable": executable, "CFBundleIconFile": icon,
        "CFBundleIdentifier": f"org.netblood.{display_name}", "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": display_name, "CFBundlePackageType": "APPL", "CFBundleVersion": "1",
        "CFBundleShortVersionString": "1.0", "LSMinimumSystemVersion": "11.0",
        "LSApplicationCategoryType": "public.app-category.action-games",
        "NSHighResolutionCapable": True, "NSSupportsAutomaticGraphicsSwitching": True,
        "NSPrincipalClass": "NSApplication",
    }
    (contents / "Info.plist").write_bytes(plistlib.dumps(info))
    (resources / "INSTALL.txt").write_text(
        "Requires macOS 11 or later. Both Intel and Apple Silicon are included.\n"
        f"{game_files}\n"
        "This macOS package includes software, Polymost OpenGL, and native Metal rendering.\n"
        "Metal requires a Metal-capable GPU; no MoltenVK runtime is used.\n"
        "This development package is ad-hoc signed, not Apple-notarized.\n")
    if NATIVE:
        for path in (*dylibs, binary, app):
            run("codesign", "--force", "--sign", "-", path)
        run("codesign", "--verify", "--deep", "--strict", app)
        help_output = subprocess.check_output(
            [binary, "-dedicated", "-?"], text=True, stderr=subprocess.STDOUT, timeout=90)
        if f"Usage: {executable.lower()} " not in help_output:
            raise SystemExit("Packaged native executable did not print its command-line help")
    else:
        signer = linux_signer(work)
        run(signer, "sign", "--config-file", "/dev/null", "--timestamp-url", "none", app)
        verify_adhoc_signature(signer, binary,
                               ((1, contents / "Info.plist"), (3, contents / "_CodeSignature" / "CodeResources")))
        for path in dylibs:
            verify_adhoc_signature(signer, path)
        print("macOS startup smoke check requires a native host.")
    if args.archive:
        zip_app(app, args.archive)
    print(f"Verified both architectures, dependency closure and signature: {app}")


if __name__ == "__main__":
    main()
