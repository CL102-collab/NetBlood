# SPDX-License-Identifier: GPL-2.0-or-later
"""Refresh the server list deployed with the browser games on GitHub Pages."""

import argparse
from ipaddress import IPv4Address
import json
import os
from pathlib import Path
import subprocess
import sys
import time
from urllib.error import HTTPError
from urllib.parse import parse_qsl, urlencode, urlsplit
from urllib.request import Request, urlopen


def public_url(url, scheme):
    if not isinstance(url, str):
        raise ValueError(f"Expected a {scheme} URL")
    parts = urlsplit(url)
    if (parts.scheme != scheme or not parts.hostname or parts.username is not None
            or parts.password is not None or parts.fragment):
        raise ValueError(f"Expected a {scheme} URL without credentials or a fragment")
    # Accessing the port also checks its syntax and range.
    if parts.port == 0:
        raise ValueError(f"Invalid {scheme} URL port")
    return parts


def read_json(url):
    request = Request(url, headers={"Accept": "application/json", "Cache-Control": "no-cache"})
    with urlopen(request, timeout=10) as response:
        return json.load(response)


def fetch_directory(url):
    parts = public_url(url, "https")
    query = [(key, value) for key, value in parse_qsl(parts.query, keep_blank_values=True)
             if key not in ("game", "format")]
    servers = []
    for game in ("blood", "duke"):
        listing = read_json(parts._replace(query=urlencode([*query, ("game", game)])).geturl())
        if not isinstance(listing, dict) or not isinstance(listing.get("servers"), list):
            raise ValueError(f"The {game} directory did not return a servers array")
        for server in listing["servers"]:
            if not isinstance(server, dict) or server.get("game") != game:
                raise ValueError(f"The {game} directory returned an invalid game entry")
            address, port = server.get("address"), server.get("port")
            if not isinstance(address, str) or type(port) is not int or not 1 <= port <= 65535:
                raise ValueError(f"The {game} directory returned an invalid server address or port")
            IPv4Address(address)
            if server.get("transport") != "direct":
                public_url(server.get("joinURL") or "", "wss")
            servers.append(server)
    return {"servers": servers}


def github_api(endpoint, *args):
    result = subprocess.run(["gh", "api", endpoint, *args], check=True,
                            capture_output=True, text=True, timeout=10)
    return json.loads(result.stdout) if result.stdout.strip() else None


def refresh_if_changed(directory_url, published_url, workflow, ref):
    listing = fetch_directory(directory_url)
    try:
        published = read_json(f"{published_url}?check={time.time_ns()}")
    except HTTPError as error:
        if error.code != 404:
            raise
        published = None
    if listing == published:
        return

    runs = github_api(f"{workflow}/runs?event=workflow_dispatch&per_page=10")["workflow_runs"]
    if any(run["status"] != "completed" for run in runs):
        return

    github_api(f"{workflow}/dispatches", "--method", "POST", "-f", f"ref={ref}",
               "-f", "inputs[refresh_server_list]=true")
    print("Requested a Pages deployment for the updated browser server list.", flush=True)


def check_for_updates(directory_url):
    repo = os.environ["GITHUB_REPOSITORY"]
    ref = os.environ["BROWSER_REF"]
    pages_url = github_api(f"repos/{repo}/pages")["html_url"]
    published_url = f"{pages_url.rstrip('/')}/browser/server-list.json"
    workflow = f"repos/{repo}/actions/workflows/pages.yml"
    refresh_if_changed(directory_url, published_url, workflow, ref)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--check", action="store_true", help="request deployment if the published list differs")
    mode.add_argument("--output", type=Path)
    args = parser.parse_args()
    directory_url = os.environ.get("BROWSER_DIRECTORY_URL", "")
    try:
        public_url(directory_url, "https")
        if args.output:
            listing = fetch_directory(directory_url)
            args.output.write_text(json.dumps(listing, indent=2, allow_nan=False) + "\n", encoding="utf-8")
        else:
            check_for_updates(directory_url)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        if isinstance(error, subprocess.CalledProcessError) and error.stderr:
            print(error.stderr.rstrip(), file=sys.stderr)
        parser.exit(1, f"Browser server list refresh failed: {error}\n")


if __name__ == "__main__":
    main()
