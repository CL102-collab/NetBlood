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
| `publicUrl` | Origin for generated WebSocket and invitation URLs when serving behind an HTTPS reverse proxy. |
| `allowedOrigins` | Additional page origins permitted to open a WebSocket or fetch the directory. |
| `native`, `servers` | Native game listings. `native` defines UDP endpoints bridged by this service and `servers` defines listings with their own WebSocket endpoint. |
| `hosting.bindAddress` | Local IPv4 address where the service binds UDP sockets for browser hosts. |
| `hosting.advertiseAddress` | IPv4 address that guests use to reach the UDP socket. Set it explicitly for public hosting or to select a specific LAN interface. |
| `hosting.portRange` | Inclusive UDP port range to use for browser-hosted games. The operating system chooses a port when the range is omitted. |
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

The `servers` array adds native listings that have their own WebSocket bridge.
Each entry supplies `game`, `name`, `address`, `port`, and `joinURL`. Use a
publicly reachable `wss://` join URL for a public website. Optional fields
include `map`, `mode`, `players`, `maxPlayers`, and `passworded`.

## HTTPS and internet hosting

Set `publicUrl` to the website's HTTPS origin and configure a reverse proxy
to forward HTTP requests and WebSocket upgrades to the service. The service
sets COOP and COEP headers for WebAssembly threads and serves the `.wasm`
files as `application/wasm`. If a different origin serves the launcher, add
that origin to `allowedOrigins`. The public service bridges only the native
targets configured by its operator.

For browser-hosted matches, the host tab runs the game and the service binds
the UDP socket. Browser guests can use the invitation link to join over the
service's WebSocket. Native guests use the advertised IPv4 address and port.
To accept native guests over the internet, bind to a reachable interface or
`0.0.0.0`, advertise the public IPv4 address, and open or forward the chosen
UDP `hosting.portRange` to the service. The room closes when the host
disconnects.

For GameSpy listings of browser rooms in the native server browser, set the
game's `MasterGameName`, `MasterGameCipher`, and `MasterServers`. Use numeric
IPv4 addresses in the browser game's `MasterServers` and allow their UDP
heartbeat endpoints in `hosting.allowedUdp`. [Native server browser documentation](../../../docs/server-browser.md)
