#!/usr/bin/env python3
"""Restore the pinned Duke Nukem 3D shareware GRP for integration tests."""

import argparse
import hashlib
import http.client
import io
import os
from pathlib import Path
import tempfile
import time
import urllib.request
import zipfile

ARCHIVE_NAME = "3dduke13.zip"
# Mirror of the original 3D Realms FTP shareware distribution.
ARCHIVE_URL = f"https://ftp.idtech.space/3drealms/share/{ARCHIVE_NAME}"
ARCHIVE_SIZE = 5924374
ARCHIVE_SHA256 = "c67efd179022bc6d9bde54f404c707cbcbdc15423c20be72e277bc2bdddf3d0e"
INNER_ARCHIVE = "DN3DSW13.SHR"
GRP_NAME = "DUKE3D.GRP"
GRP_SHA256 = "f943d0c2e2a0803a644a2107c81ea897dec87596d9dd1a6a432131ad6f5818d6"


def verify(path, checksum):
    if path.is_file() and not path.is_symlink():
        with path.open("rb") as asset:
            if hashlib.file_digest(asset, "sha256").hexdigest() == checksum:
                return
    raise RuntimeError(f"missing or changed Duke Nukem 3D 1.3D test data: {path}")


def download_archive(url, path):
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.exists():
        with tempfile.TemporaryDirectory(prefix="duke13-download-", dir=path.parent) as temp:
            partial = Path(temp) / ARCHIVE_NAME
            attempts = 3
            for attempt in range(1, attempts + 1):
                try:
                    with urllib.request.urlopen(url, timeout=60) as response:
                        archive = response.read(ARCHIVE_SIZE + 1)
                    if len(archive) != ARCHIVE_SIZE:
                        raise RuntimeError("unexpected shareware archive size")
                    partial.write_bytes(archive)
                    verify(partial, ARCHIVE_SHA256)
                    partial.replace(path)
                    return
                except (OSError, RuntimeError, http.client.HTTPException) as error:
                    if attempt == attempts:
                        raise RuntimeError(f"required Duke shareware download failed: {error}") from error
                    print(f"Download attempt {attempt} failed: {error}; retrying", flush=True)
                    time.sleep(2 ** (attempt - 1))
    verify(path, ARCHIVE_SHA256)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--cache-dir", type=Path, required=True)
    parser.add_argument("--shareware-url", default=os.environ.get("NETBLOOD_TEST_DUKE_URL") or ARCHIVE_URL,
                        help="optional mirror of the exact pinned shareware archive")
    parser.add_argument("--verify-only", action="store_true")
    args = parser.parse_args()
    output = args.output_dir.resolve()
    if not output.exists() and not args.verify_only:
        archive = args.cache_dir.resolve() / ARCHIVE_NAME
        download_archive(args.shareware_url, archive)
        output.parent.mkdir(parents=True, exist_ok=True)
        with (tempfile.TemporaryDirectory(prefix="duke13-extract-", dir=output.parent) as temp,
              zipfile.ZipFile(archive) as outer,
              zipfile.ZipFile(io.BytesIO(outer.read(INNER_ARCHIVE))) as inner):
            staging = Path(temp) / "assets"
            staging.mkdir()
            asset = staging / GRP_NAME
            asset.write_bytes(inner.read(GRP_NAME))
            verify(asset, GRP_SHA256)
            staging.rename(output)
    verify(output / GRP_NAME, GRP_SHA256)
    print(f"Verified Duke Nukem 3D 1.3D test data in {output}", flush=True)


if __name__ == "__main__":
    main()
