# Server browser and public listings

Open **Multiplayer → Server Browser** in NBlood or Rednukem to look for internet
games. The browser lists the server name, country flag when available, ping,
player count and capacity, game mode, map, and whether a password is required.
The name defaults to the server's IP address and port. Select a server to see
its address and port below the list or to join it.

Listen hosts and dedicated servers send GameSpy v0 heartbeats to the configured
master servers over IPv4. The game and status queries use the same UDP port
(23513 by default). If you host behind a router, forward that port so the master
server and prospective players can reach the game.

## Set a server name

Start a dedicated server with `-servername "My Server"`. On a graphical host,
run `servername "My Server"` in the console before or during hosting. Run
`servername` to show the current setting or `servername ""` to reset it to the
IP address and port.

Names can contain up to 20 printable ASCII characters, including spaces. Use
quotes around names with spaces. Backslashes and carets are reserved, and a
custom name needs at least one non-space character. The custom name is sent
in the GameSpy `hostname` field.

## Configure master servers

Set `MasterServers` in the `[Network]` section of `nblood.cfg` or `rednukem.cfg`.
Separate entries with commas. The entry format is `host[:listPort[:heartbeatPort]]`.
The default list port is TCP 28900 and the default heartbeat port is UDP 27900.
For example, to use a local master server with custom ports:

```ini
[Network]
MasterServers = "127.0.0.1:28901:27901"
```

An empty value disables announcements and master lookups. The defaults are the
general-purpose masters shown online in the [333networks directory][directory]
on December 14, 2026.

- `master.333networks.com`
- `master.errorist.eu`
- `master.gonespy.com`
- `master-au.unrealarchive.org`
- `master.noccer.de`
- `master.newbiesplayground.net`
- `master.eatsleeput.com`
- `master.frag-net.com`
- `master.nofisto.com`
- `shadowmavericks.com`

`sof1master.sofvault.org` serves Soldier of Fortune. `master.exsurge.net` is on
the [affiliate list][affiliates] and did not report online when the defaults were
checked.

## Game registration

Set `MasterGameName` and `MasterGameCipher` under `[Network]` in the game's
configuration file to override the build's registration. Use the same pair on
the host and on clients that browse for it. Quit the game before editing the
file and start it again to load the settings. Replace both example values below
with the pair registered by your operator.

```ini
[Network]
MasterGameName = "approved_game_id"
MasterGameCipher = "Ab12Cd"
```

The name is case-sensitive and accepts 1–20 ASCII letters, digits or
underscores. The cipher is six case-sensitive ASCII letters or digits. An
invalid pair disables master announcements and shows an error when browsing.

The public 333networks operators must load the game name and its cipher in
their catalog. Their GameSpy implementation checks game names against its
[`SupportedGames.json`][games] catalog when it receives a heartbeat or a client
list request. The project discusses new game support through its
[support channels][contact].

### Defaults for GitHub packages

Set these repository secrets under **Settings → Secrets and variables → Actions**
before running the Build or Release workflow. Supply both values for each game
you want to configure.

| Game | Name secret | Cipher secret |
| --- | --- | --- |
| NBlood | `nblood_gamename` | `nblood_cipher` |
| Rednukem | `rednukem_gamename` | `rednukem_cipher` |

Packages built with these secrets use the compiled pair when both config fields
are blank or absent. Pull request builds and builds without a supplied pair
require manual configuration. Remove both lines from an older config to pick
up the new defaults if it saved the previous provisional values.

These are public GameSpy registration values. GitHub keeps them out of source
control, and the packaged executables contain them.

[directory]: https://master.333networks.com/s/333networks
[affiliates]: https://333networks.com/masterserver
[games]: https://code.333networks.com/MasterServer-Qt5-current/tree/data/SupportedGames.json
[contact]: https://333networks.com/contact
