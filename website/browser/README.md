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

### Public server list

Host `server-list.json` on a public HTTPS server and set the repository Actions
variable `BROWSER_SERVER_LIST_URL` to the full file URL. The **Publish website**
workflow embeds the URL in the Pages deployment.

The Pages launcher and in-game server browser fetch the file when loading or
refreshing the server list. Edit the JSON on its host to update the listings.
Changing the URL requires redeploying Pages. The JSON can include both `blood`
and `duke` entries in one `servers` array. Its host must allow cross-origin
requests from the Pages site. See the
[server-list format](server/README.md#publish-the-public-server-list).

Pages can publish with `BROWSER_SERVER_LIST_URL` unset. A configured
multiplayer bridge provides live listings alongside any public entries.

Pages clients can also join by entering a server address and port directly.
Direct joins use the native host's UDP game port.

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

The local launcher and in-game server browser list only GameSpy discoveries,
excluding rooms hosted by your own bridge. The release ZIP uses the GameSpy
registrations configured for the native release. You can join through the local
UDP bridge by choosing a listed server, entering an address and port, or opening
an invitation. When you host a match with a publicly reachable UDP endpoint,
the bridge can advertise it on GameSpy for other players to find. See the
[local GameSpy settings](server/README.md#local-gamespy-discovery-and-advertising).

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
  Add `:port` if it uses a port other than `23513`. Native NBlood and Rednukem
  v4.0.0 release builds enable browser transports by default on listen and
  dedicated hosts. Custom builds can disable them with `USE_WEBNET=0`. For
  direct joins, the browser tries WebTransport over QUIC first and falls back
  to WebRTC for a numeric IP address. Use matching network protocol versions
  and open or forward the host's game UDP port. The
  [native transport notes](../../source/build/doc/webnet-transport.md) describe
  the built-in certificates.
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
