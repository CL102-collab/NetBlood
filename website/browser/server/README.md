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
| `native`, `servers` | Native game listings. `native` defines UDP endpoints bridged by this service. `servers` advertises browser-direct native hosts or hosts with an existing WebSocket endpoint. |
| `directoryOnly` | Run just the server directory. It can run without the WebAssembly build. |
| `hosting.bindAddress` | Local IPv4 address where the service binds UDP sockets for browser hosts. |
| `hosting.advertiseAddress` | IPv4 address to advertise when STUN is disabled or no mapping is available. Set it for a manually forwarded port or to select a LAN interface. |
| `hosting.portRange` | Inclusive UDP port range to use for browser-hosted games. The operating system chooses a port when the range is omitted. |
| `hosting.stunServer` | Use `auto` for Google's public STUN servers, `off` to disable discovery, or a hostname or IPv4 address with an optional port (default `3478`). Defaults to `auto` unless `advertiseAddress` is set or the UDP socket binds to loopback. |
| `hosting.allowedUdp` | Extra outbound UDP destinations for browser hosts, listed as `{ "address": "IPv4", "port": 27900 }`. Replies to incoming peers are permitted by default. |

The script serves its own directory. When migrating a configuration from the
earlier service, you can drop its `staticRoot` setting.

## Native dedicated and listen hosts

Anyone using the local launcher can enter a reachable native hostname or
IPv4 address and UDP port in **Join a server**. Adding a native host to `native`
also makes it appear in the directory. This example points to an NBlood game on
the same machine as the service:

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

The `servers` array advertises native hosts. Each entry supplies `game`
(`blood` or `duke`), `name`, IPv4 `address` and UDP `port`. Set `transport` to
`direct` for a native host with
browser-direct transport enabled. Set `joinURL` to advertise a WebSocket
endpoint as a fallback or for a WebSocket-only listing. Use `wss://` for a
public website. Optional display fields include `map`, `mode`, `players`,
`maxPlayers`, and `passworded`.

## Publish a browser server directory

Copy [directory.example.json](directory.example.json) to your directory
configuration. Set `publicUrl` to the directory's HTTPS origin and
`allowedOrigins` to the origins that serve the launcher. Add compatible
native hosts to `servers`. For example:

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

Run the launcher with `--config /path/to/directory.json` and forward HTTPS
requests to `/net/servers` through your reverse proxy. Set `directoryURL` in
[`site-config.js`](../site-config.js) to the full HTTPS endpoint, such as
`https://directory.example/net/servers`. The browser adds `game=blood` or
`game=duke` to fetch the matching entries. Gameplay connects to the advertised
host when a direct entry is selected. The directory can run on a separate
machine.

For a static deployment, populate [`server-list.json`](../server-list.json)
with the same `servers` array. The launcher can use this file when the HTTPS
directory is unavailable. The default file has no preconfigured hosts. GameSpy
listings are independent and use the native master registration. This browser
directory lists configured entries, since the current GameSpy announcements
do not include browser-direct support. Restart the directory after editing its
configuration.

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
the room's game socket. The public endpoint appears in the server directory,
the game, and invitations from the local launcher. Guests opening a local
launcher invitation use their own launcher's UDP bridge. The LAN address
is also listed for guests on the same network. The bridge refreshes the
mapping about every 10 seconds and falls back to the configured or LAN
address if it expires. A router or ISP can still block incoming UDP to a
mapped endpoint. For manual port forwarding, bind the bridge to a reachable
interface or `0.0.0.0`, set `hosting.advertiseAddress` to the public IPv4
address, and forward the chosen `hosting.portRange` to the same UDP ports on
the bridge.

For GameSpy listings of browser rooms in the native server browser, set the
game's `MasterGameName`, `MasterGameCipher`, and `MasterServers`. Use numeric
IPv4 addresses in the browser game's `MasterServers` and allow their UDP
heartbeat endpoints in `hosting.allowedUdp`. [Native server browser documentation](../../../docs/server-browser.md)
