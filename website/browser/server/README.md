# Browser multiplayer service

The [browser launcher](../README.md) runs the game website, directory, and UDP
bridge with Python 3.7 or later. Its defaults work for single-player and local
multiplayer. Use `--config` to list native servers, choose a UDP port range, or
host the website for other players.

## Configure the service

Copy [server.example.json](server.example.json) to `server.json` beside it
and edit it to have the launcher load it automatically. To use a different
file, pass its path to the launcher. For example, from the repository root on
Linux or macOS run:

```sh
./website/browser/Play-In-Browser.sh --config /path/to/server.json --no-browser
```

| Setting | Purpose |
| --- | --- |
| `listenAddress`, `listenPort` | Address and TCP port for the website, directory, and WebSocket bridge. Defaults to `127.0.0.1:8765`. |
| `publicUrl` | Public origin when serving behind an HTTPS reverse proxy. |
| `allowedOrigins` | Additional page origins permitted to open a WebSocket or fetch the directory. |
| `native`, `servers` | Native game listings for an exposed bridge or directory. `native` defines UDP endpoints bridged by this service. `servers` lists browser-direct native hosts or hosts with an existing WebSocket endpoint. |
| `gameSpy` | GameSpy registrations and master servers for local discovery and advertising browser-hosted games. Set it to `false` to disable both in the bridge. |
| `gameSpy.advertise` | Set to `false` to turn off bridge-managed advertisements and keep discovery. Defaults to `true`. |
| `directoryOnly` | Run just the server directory. It can run without the WebAssembly build. |
| `hosting.bindAddress` | Local IPv4 address where the service binds UDP sockets for browser hosts. |
| `hosting.advertiseAddress` | IPv4 address to advertise when STUN is disabled or no mapping is available. Set it for a manually forwarded port or to select a LAN interface. |
| `hosting.portRange` | Inclusive UDP port range to use for browser-hosted games. The operating system chooses a port when the range is omitted. |
| `hosting.stunServer` | Use `auto` for Google's public STUN servers, `off` to disable discovery, or a hostname or IPv4 address with an optional port (default `3478`). Defaults to `auto` unless `advertiseAddress` is set or the UDP socket binds to loopback. |
| `hosting.allowedUdp` | Extra outbound UDP destinations for browser hosts, listed as `{ "address": "IPv4", "port": 27900 }`. Replies to incoming peers are permitted by default. |

The server list uses `/net/servers?game=blood` or `/net/servers?game=duke`.
An exposed bridge lists its configured servers and active browser-hosted rooms.
A directory-only service lists the configured `servers` entries. When migrating
a configuration from the earlier service, you can drop its `staticRoot` setting.

## Local GameSpy discovery and advertising

The local launcher running on loopback fills both the launcher list and the
in-game server browser from GameSpy v0. It requests IPv4 server addresses from
the masters, queries their status over UDP, and filters out rooms hosted by the
same bridge. To join, select a listing, enter the host's address and port, or
open an invitation. Joining a discovered server uses the local UDP bridge.

The browser ZIP includes the same GameSpy registrations configured for the
native releases. For a source checkout, set `gameSpy` in `server/server.json`
or in the file supplied with `--config`. Replace the example names and ciphers
with the pairs registered by your GameSpy operator.

```json
{
  "gameSpy": {
    "masters": ["master.333networks.com"],
    "games": {
      "blood": { "name": "registered_blood_id", "cipher": "Ab12Cd" },
      "duke": { "name": "registered_duke_id", "cipher": "Ef34Gh" }
    }
  }
}
```

Omit `masters` to use the default master list. Each entry uses
`host[:listPort[:heartbeatPort]]`. The default list port is TCP `28900`, and the
default heartbeat port is UDP `27900`. See the
[native server browser settings](../../../docs/server-browser.md) for the default
masters and the GitHub package registration inputs.

When you host a match with the local launcher, the bridge advertises the room to
the configured GameSpy masters once it has the game's registration and a public
IPv4 address and UDP port. The bridge uses the STUN mapping or the address and
port you [configure for manual forwarding](#https-and-internet-hosting).
The UDP endpoint must be reachable from the internet for other players and the
master servers to reach the match. The bridge stops sending heartbeats when the
host quits, and the master servers expire the listing.

Set `gameSpy.advertise` to `false` to keep discovery and turn off bridge-managed
advertisements. Set `gameSpy` to `false` to disable both bridge features. To let
the game advertise instead, turn off bridge-managed advertisements and set
`MasterGameName`, `MasterGameCipher`, and `MasterServers` in the browser game's
settings. Use numeric IPv4 addresses in the game's `MasterServers` and add their
UDP heartbeat endpoints to `hosting.allowedUdp`.

## Native dedicated and listen hosts

Anyone using the local launcher can enter a reachable native hostname or
IPv4 address and UDP port in **Join a server**. For an exposed bridge, add a host
to `native` to include it in the public directory and relay players to it. This
example points to an NBlood game on the same machine as the bridge.

```json
{
  "native": {
    "blood": {
      "name": "Blood co-op",
      "address": "127.0.0.1",
      "port": 23513,
      "advertiseAddress": "192.0.2.10"
    }
  }
}
```

Use the `duke` key for Rednukem and distinct UDP ports if both games run on the
same address. The bridge connects to `address` and `port`. Set
`advertiseAddress` to the reachable IPv4 address shown to players. Start the
native game separately with its usual listen or dedicated server options.

The `servers` array lists native hosts in an exposed bridge or directory. Each
entry supplies `game` (`blood` or `duke`), `name`, IPv4 `address`, and UDP `port`.
Set `transport` to `direct` for a native host with browser-direct transport
enabled. Set `joinURL` to advertise a WebSocket
endpoint as a fallback or for a WebSocket-only listing. Use `wss://` for a
public website. Optional display fields include `map`, `mode`, `players`,
`maxPlayers`, and `passworded`.

## Publish the public server list

For GitHub Pages, host a `server-list.json` file on a public HTTPS server. Put
the listings for both games in its `servers` array. This file lists one
browser-compatible native NBlood server.

```json
{
  "servers": [
    {
      "game": "blood",
      "name": "Blood co-op",
      "address": "192.0.2.10",
      "port": 23513,
      "transport": "direct"
    }
  ]
}
```

Set the repository Actions variable `BROWSER_SERVER_LIST_URL` to the full file
URL, such as `https://directory.example/server-list.json`. The host can send
`Access-Control-Allow-Origin: *` so the Pages site can read it. The Pages
launcher and in-game server browser show the entries for the selected game.
Update the JSON on its host whenever the listings change.

## HTTPS and internet hosting

Set `publicUrl` to the website's HTTPS origin and configure a reverse proxy
to forward HTTP requests and WebSocket upgrades to the service. The service
sets COOP and COEP headers for WebAssembly threads and serves the `.wasm`
files as `application/wasm`. If a different origin serves the launcher, add
that origin to `allowedOrigins`. The public service bridges only the native
targets configured by its operator.

For browser-hosted matches, the host tab runs the game and the service binds
the UDP socket. Browser guests can join over the service's WebSocket using
the invitation link. The room closes when the host disconnects.

The bridge asks STUN for the public IPv4 address and mapped UDP port using
the room's game socket. The public endpoint appears in the game and invitations
from the local launcher, and in the server directory of an exposed bridge.
Guests opening a local launcher invitation use their own launcher's UDP bridge.
The game also shows the LAN address for guests on the same network. The bridge
refreshes the mapping about every 10 seconds and falls back to the configured or
LAN address if it expires. A router or ISP can still block incoming UDP to a
mapped endpoint. For manual port forwarding, bind the bridge to a reachable
interface or `0.0.0.0`, set `hosting.advertiseAddress` to the public IPv4
address, and forward the chosen `hosting.portRange` to the same UDP ports on
the bridge.
