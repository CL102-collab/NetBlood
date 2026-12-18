# Blood and Duke Nukem 3D in the browser

The browser build runs NBlood and Rednukem as WebAssembly. Both games offer the
classic software renderer and hardware-accelerated Polymost. Both modes use a
WebGL 2 canvas to display frames. The software renderer draws the scene on the
CPU. Emscripten runs the game on a worker, with a separate mixer thread and an
audio worklet.

## Build

Install and activate [Emscripten SDK](https://emscripten.org/docs/getting_started/downloads.html)
4.0.23, then run this command from the repository root.

```sh
make -j3 PLATFORM=WEB web
```

## Play locally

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
`DUKE3D.GRP` from Atomic Edition 1.5. Select the renderer and resolution, then
choose **Play**. The browser remembers the selected directory for each game and
may ask you to renew access when you return.

Game data stays on your device. The launcher writes the game's settings, saved
games, demos, screenshots, and other generated files to `.config` in the
selected folder. Use the game's Quit command to finish writing pending changes
before closing the tab.

## Multiplayer

The same launcher handles multiplayer without a configuration file. Each
browser player can run it on their own computer.

- **Join a server** from the list or enter a native host's hostname or IPv4
  address. Add `:port` if it uses a UDP port other than `23513`. The local
  launcher connects to any native game reachable from your computer. You can
  also enter a server's WebSocket URL.
- **Host a multiplayer match** in the launcher or choose **Host a Game** in
  the game. Keep the game tab and launcher running. The launcher shows the
  host's LAN IPv4 address and UDP port. On the same network, guests can enter
  that address and port in their own browser launcher or join from a native
  copy of the game. The invitation link opens the guest's local launcher and
  fills in the game and server address.

The launcher and in-game server browsers list rooms on the service they use
and any native servers the operator has configured there. To reach a listen
host over the internet, guests need a reachable host IPv4 address and UDP port.
Forward that port on your router if the host is behind NAT.

See the [service setup](server/README.md) for configuring a server directory,
choosing a range of host UDP ports, and serving the game over HTTPS.
