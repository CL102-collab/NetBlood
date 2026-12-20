# Blood and Duke Nukem 3D in the browser

The browser builds run NBlood and Rednukem as WebAssembly. Both games offer
hardware-accelerated Polymost with WebGL 2 or experimental WebGPU. The separate
software build draws the scene on the CPU and presents through Canvas 2D.
Emscripten runs the game on a worker, with a separate mixer thread and an audio
worklet.

## Build

Install and activate [Emscripten SDK](https://emscripten.org/docs/getting_started/downloads.html)
4.0.23, then build both variants from the repository root.

```sh
make -j3 PLATFORM=WEB web
make -j3 PLATFORM=WEB NOOPENGL=1 web
```

Native and browser builds can play together when their game network protocol
versions match. If the launcher or game reports a protocol mismatch, update
the client or server to a build with the same protocol version.

## GitHub Pages

Set the repository's Pages source to **GitHub Actions** and run the manual
**Publish website** workflow from the branch you want to publish. It builds
both games and publishes the launcher at `browser/` under the site's Pages URL.
The launcher uses a scoped service worker to enable cross-origin isolation for
WebAssembly threads. Players choose their own writable game-data folder.

Pages clients read compatible native server addresses from
[`browser/server-list.json`](server-list.json) on the deployed site. To refresh
it automatically, set the repository Actions variable `BROWSER_DIRECTORY_URL`
to the full HTTPS directory endpoint, such as
`https://directory.example/net/servers`. The endpoint must return a `servers`
array for both `game=blood` and `game=duke`. The Python service can run as a
directory alone. See the [directory setup](server/README.md#publish-a-browser-server-directory).
If the variable is unset, **Publish website** deploys the checked-in server list
even when the refresh option is selected.

Put the **Refresh browser server list** workflow on the repository's default
branch (`main` in this repository) to enable the schedule. It checks out
`browser` and dispatches **Publish website** from that branch. Allow `browser`
to deploy to the `github-pages` environment. The workflow checks the directory
once an hour at minute 17 UTC. Run **Refresh browser server list** manually to
check on demand.

When the list changes, **Publish website** stages it at
`browser/server-list.json` and deploys the complete site. The workflow reuses
the staged site if one exists for the exact source revision and builds it
otherwise. A failed refresh leaves the last deployed list in place. GitHub may
delay scheduled runs and Pages deployments, so allow for gaps between updates.

To read a directory independently of Pages deployments, set `directoryURL` in
[`site-config.js`](site-config.js) to an HTTPS directory endpoint. The launcher
and in-game browser try that endpoint first and fall back to the deployed JSON
if it is unavailable.

Pages clients can also join by entering a server address and port directly.
The server list and invitation links provide discovery. Gameplay goes directly
to the native host's UDP game port.

## Play locally

Download `netblood-browser.zip` from the Assets section of a GitHub release or
from the `package-browser` artifact in a successful **Build** run.

Use desktop Chrome or Edge. The downloadable ZIP includes the official x64
Windows embeddable Python runtime in `python/`. Linux and macOS use Python
3.7 or later from `PATH`. On Windows, the launcher uses installed Python 3.7
or later when you run it from a source checkout without the bundled runtime.

From the extracted ZIP or `website/browser` in a source checkout, use the
launcher for your operating system.

| Operating system | Launcher |
| --- | --- |
| Windows | Double-click `Play-In-Browser.bat`. |
| Linux | Run `./Play-In-Browser.sh` in a terminal. |
| macOS | Double-click `Play-In-Browser.command` in Finder or run it in Terminal. |

The launcher starts the game page, server directory, and UDP bridge at
`http://127.0.0.1:8765/`, then opens the page in your browser. The server
provides the cross-origin isolation headers required by WebAssembly threads.
Press Ctrl+C in the launcher window to stop it. Pass `--port 8766` to use
another port if the default is busy. Keep using the same origin to retain the
browser's remembered folder and settings.

Choose **Blood** or **Duke Nukem 3D**, then select the extracted game-data
folder. Blood expects the files from Blood 1.21, and Duke Nukem 3D can use
`DUKE3D.GRP` from Atomic Edition 1.5. If the launcher offers **Choose missing
files**, select the named files directly from your game folder. Chrome and Edge
can hide `BLOOD.INI` from the directory listing on Windows. The launcher checks
which graphics APIs the browser can use. It defaults to **WebGL 2 (hardware)**
when available and to **Software** otherwise. It restores your saved choice
when it is available.
Choose a resolution, then select **Play**. The browser remembers the selected
directory for each game and may ask you to renew access when you return.

WebGPU requires a compatible browser and GPU adapter. If WebGPU cannot start,
return to the launcher and choose **Software**.

With **WebGL 2 (hardware)** or **WebGPU (experimental)**, **Ambient occlusion**
and **Lighting and shadows** are off by default. You can enable them in each
game's **Renderer setup** menu.

For a WebGL 2 performance capture, add `?webgl-profile` to the launcher URL and
select **WebGL 2 (hardware)**. The browser console prints one `WEBGL_PROFILE`
JSON record with 300 frames after a 100-frame warm-up. To change the warm-up
length, pass a frame count such as `?webgl-profile=180`. GPU timings are
available when the browser provides the WebGL timer query extension.

After the game starts, choose **Fullscreen** or press Alt+Enter to let the game
capture Ctrl+W when you crouch and move forward. Press Alt+Enter again or hold
Esc to exit fullscreen. Tap Esc to open the game menu. For windowed play, bind
Crouch to a key other than Ctrl in the game's controls.

Game data stays on your device. The launcher writes the game's settings, saved
games, demos, screenshots, and other generated files to `.config` in the
selected folder. The browser package stores its settings as `.cfg.txt` files
for compatibility with Windows browsers. Existing `.cfg` settings are loaded
when the browser can read them and there is no corresponding `.cfg.txt` file.
Use the game's Quit command to finish writing pending changes
before closing the tab.

## Multiplayer

- **Join a native host** from the list or enter its hostname or IPv4 address.
  Add `:port` if it uses a port other than `23513`. A native listen or dedicated
  server with browser transports enabled serves both native and browser clients
  on its game UDP port. The browser tries WebTransport over QUIC first and
  falls back to WebRTC for a numeric address. Open or forward the game UDP port
  so it is reachable by browser guests. The [native transport notes](../../source/build/doc/webnet-transport.md)
  describe the built-in certificates.
- **Join through a bridge** by entering a server's WebSocket URL. HTTPS pages
  use `wss://` endpoints. The local launcher can also bridge UDP servers.
- **Host a multiplayer match** through the Python service. Keep the game tab
  and service running. Share the public UDP address with native guests over
  the internet and the local UDP address with guests on your LAN. The local
  launcher’s invitation link uses the public address when available. It
  opens in the guest’s running local launcher. LAN guests can enter the local
  address if their router can’t route them through its public address. If your
  router or ISP blocks incoming UDP, you may need to forward a port. For
  hosting from a Pages client, configure an HTTPS `bridgeURL` in
  [`site-config.js`](site-config.js).

See the [service setup](server/README.md) for configuring a server directory,
choosing a range of host UDP ports, and serving the game over HTTPS.
