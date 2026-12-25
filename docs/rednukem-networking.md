# Rednukem multiplayer

Rednukem uses an authoritative UDP client/server protocol for Duke Nukem 3D,
Redneck Rampage, and Redneck Rampage Rides Again.
The server runs gameplay at 30 ticks per second. Clients send inputs, predict
local movement, and receive
validated world snapshots; they do not run a second copy of the gameplay
simulation. Players can join after a level has started.

This protocol is separate from NBlood's protocol and from the original
lockstep multiplayer protocol. Live sessions use Rednukem protocol 5.
Clients and servers must use the same live protocol version and compatible base
game data. Duke Nukem 64, NAM/NAPALM, World War II GI, and Deer Huntin' are
outside this multiplayer port's scope.
Their existing offline modes remain available.

Servers require validation revision `1` or newer for the map and snapshot
validators, along with the current join handshake. Servers reject mismatched
network protocols before offering map content. Raise the protocol version
when a handshake or packet-format change is incompatible.

The automated live-game checks use Duke shareware assets with generated test
maps and CON scripts. RR/RRRA state paths have been reviewed
in source, but their commercial game assets were unavailable for runtime
validation. The same limitation applies to Atomic Edition's episode 4 intro.

## Hosting and joining

See [Server browser and public listings](server-browser.md) to find or advertise
internet games.

The same executable provides both a graphical host and a dedicated server:

```sh
# Dedicated co-op server, up to eight players.
./rednukem -dedicated -server 8 -gametype coop -v1 -l1 -port 23513

# Dedicated team game with a score limit and map rotation.
./rednukem -dedicated -server 8 -gametype teams -scorelimit 30 \
  -maprotation E1L1,E1L2,E1L3 -port 23513

# Fill to four Deathmatch players with bots once someone joins.
./rednukem -dedicated -server 8 -minplayers 4 -gametype deathmatch

# Graphical host. The host uses one of the eight player slots.
./rednukem -server 8 -gametype deathmatch -map arena.map

# Join a running server.
./rednukem -client 192.168.1.10 -port 23513

# Password-protected host and matching client.
./rednukem -dedicated -server 8 -password example-password
./rednukem -client 192.168.1.10 -password example-password
```

On Windows, use `rednukem.exe`. Use `-client HOST[:PORT]` or `-connect HOST[:PORT]`
to join from the command line. A port in the address takes precedence over
`-port`. See [Dedicated server startup settings](#dedicated-server-startup-settings)
for the server, map, and game-data options.

From the main menu, choose **Multiplayer → Host a Game** to start a graphical
host. Set the player limit, UDP port, game mode, episode and map, friendly fire,
and weapon behavior. Editions with custom map support offer **User Map** under
Episode. **More Rules** includes monster behavior, difficulty, item and inventory
respawns, keys, and **Auto Aim**.

In Duke Nukem 3D, set **Min Players** under **Host a Game** or use `-minplayers N`
on a dedicated server to fill empty slots with bots. The minimum defaults to 0,
which disables bots, and values above **Max Players** use that capacity. The
host counts toward the minimum. A dedicated server adds bots when the first
human joins and removes them when the last human leaves. While humans are
playing, joining players replace bots as needed, and bots fill vacancies when
players leave. The scoreboard marks bots with `[BOT]`.
The server browser counts human players.

In Duke Nukem 3D, open **More Rules → Spawn Rules** to configure **Telefrag**,
**Spawn Area**, **Spawn with Weapon**, and **Spawn Protection**. Telefrags are on
by default. In Deathmatch and Teams, **Smart Random** prefers starts away from
enemies and out of their sight. **Farthest From Enemies** maximizes the distance
to the nearest enemy. Co-op uses its usual starts.

**Spawn Protection** grants 0–30 seconds of invulnerability after respawning in
any game type. The default is 0. A protected player's sprite is drawn at half
opacity while protection lasts. In Redneck Rampage, this setting is in
**More Rules**.

**Spawn with Weapon** applies on entry and after death. You can choose a
specific weapon, a random weapon, or **All Weapons** with maximum ammo for
the weapons available in the loaded edition. The default loadout includes
the pistol. Living co-op players carry their inventory to the next map as usual.

In Duke Nukem 3D, open **More Rules → Round Rules** for round settings.
**Time Limit Minutes** offers 0, 5, 10, 15, 20, 30, or 60 minutes. Co-op offers
**Number of Lives** (0–99, default 3). Competitive modes offer **Score Limit**
(0, 10, 25, 50, or 100). A time or score limit of 0 is unlimited. Duke's
**Level Exit** defaults to **Off**. Turn it on to allow map exit triggers in
Deathmatch and Teams. Set a password if needed, then select **Start Game**.
Use **End Game** to stop hosting and return to the title menu.

Graphical hosts can choose **Off** (default), **On**, **Hitscan Only**, or
**Unset** under **More Rules → Auto Aim**. Both graphical and dedicated servers
accept `-autoaim unset|off|on|hitscan`. With **Unset** (the dedicated default),
every player, including the listen host, starts with their saved Auto Aim
preference and can change it during play in **Options → Game Setup → Auto Aim**
or with `cl_autoaim 0` to turn it off. The other three modes apply to every player.

In Duke Nukem 3D, **More Rules → Instant Hitscan Weapons** lets the pistol,
chaingun, and shotgun fire on the same simulation tick that accepts the trigger
input. The wind-up time moves into recovery, preserving the stock interval
between shots. The host sets this for all players. The option defaults to **Off**.

**Multiplayer → Join a Game** accepts a server address, port, and optional masked
password. Protected connections, including Discord invitations and URI links,
open a password prompt when needed. Submit the password to retry, or press
Escape to cancel. The console command `password "example password"` sets it,
and `password ""` clears it. Passwords support up to 128 bytes. Clients joining
a protected server authenticate with a one-use challenge, so the join password
stays off the network. Live multiplayer requires the new join handshake on
both the client and the server.

A dedicated server loads the required game assets but creates no game window
or audio device. It reserves no player slot and keeps running when everyone
disconnects. A joining player verifies the content, loads the map, and receives
a complete snapshot before entering play. The server continues while they load.

Forward the server's UDP port when required by your network. STUN discovers a
public endpoint; it does not relay traffic or bypass restrictive NAT/CGNAT.

## Dedicated server startup settings

### Hosting and network

| Argument | Values and defaults |
| --- | --- |
| `-dedicated` | Start a headless server with up to 16 players by default. |
| `-recordserverdemos` | Automatically record packet demos on the dedicated server with at least two players, including at least one human. Bots count toward the total. Off by default. |
| `-server [PLAYERS]` | Set a capacity of 1–16 alongside `-dedicated`. Used alone, starts a graphical host that occupies one slot. The default capacity is 16. |
| `-minplayers N` | Minimum total players, including bots, while at least one human is on the dedicated Duke Nukem 3D server. Defaults to 0 and is capped at the player capacity. Joining players take priority over bots. |
| `-port PORT` | UDP port 1–65535. Default `23513`. |
| `-servername "NAME"` | Name a dedicated server in the browser. Use up to 20 printable ASCII characters. Quote names with spaces. Omit the option or pass `""` to list the server by address. |
| `-password TEXT` | Require a join password of up to 128 bytes. Quote passwords containing spaces. Omit the option or pass `""` to allow open joins. |
| `-rconpassword TEXT` | Enable the dedicated server's [remote console](#remote-console-rcon) with a separate password. An empty value disables RCON. |
| `-stunserver VALUE` | Choose automatic STUN discovery, a custom server, or `off`. Uses the values and defaults of `net_stunserver` below. |
| `-discord-server-address URI` | Override the public `rednukem://` join link for this server. See `discord_server_address` below. |
| `-noinstancechecking` | On Windows, skip the startup prompt when another game process is running. |

### Match rules and map rotation

Except where noted, these settings also apply to graphical hosts started with
`-server`. Boolean arguments accept `on`/`off`, `yes`/`no`, or `1`/`0`, regardless
of case for words.

| Argument | Values and defaults |
| --- | --- |
| `-gametype MODE` | `coop` (default), `deathmatch` (alias `dukematch`), or `teams`. |
| `-friendlyfire on\|off` | Permit players to damage teammates in co-op and teams. Default `off`. |
| `-scorelimit N`, `-fraglimit N` | 0–65535 for deathmatch and teams. Default `0` means unlimited. |
| `-timelimit MINUTES` | 0–10080 minutes. Default `0` means unlimited. |
| `-exitlevel` | Enable map exit triggers in Duke Nukem 3D Deathmatch and Teams. Off by default. |
| `-difficulty N`, `-s N`, `-sN` | Difficulty 0–4. Default `2`. |
| `-autoaim MODE` | `unset` (dedicated default) lets each player choose their own mode. `off` (graphical host default), `on`, and `hitscan` (Hitscan Only) set one mode for all players. |
| `-instanthitscan` | Enable **Instant Hitscan Weapons** on a dedicated Duke Nukem 3D server. Off by default. |
| `-spawnprotection SECONDS` | 0–30 seconds of invulnerability after respawning in any game type. Default `0` disables protection. |
| `-telefrag on\|off` | Allow teleporter kills in Duke Nukem 3D. Default `on`. |
| `-spawnarea MODE` | `random` (default), `smart`, or `farthest`. Applies in Duke Nukem 3D Deathmatch and Teams. |
| `-spawnweapon LOADOUT` | Duke Nukem 3D only. `default` (pistol), `pistol`, `shotgun`, `chaingun`, `rpg`, `pipebomb`, `shrinker`, `devastator`, `tripbomb`, `freezethrower`, `expander`, `random`, or `all`. `all` supplies maximum ammo for the weapons available in the loaded edition. |
| `-weaponsstay MODE` | `norespawn`, `permanent` (default), `respawn`, or `markers`. |
| `-weaponstay on\|off` | Older form for `-weaponsstay permanent` (`on`) or `norespawn` (`off`). |
| `-itemsstay MODE` | `norespawn` (default), `respawn`, or `markers`. Both respawn modes also restore inventory pickups. |
| `-respawnitems on\|off`, `-itemrespawn on\|off` | Older forms for `-itemsstay respawn` (`on`) or `norespawn` (`off`). |
| `-monsters MODE` | `none`, `spawn`, or `respawn`. Defaults to `spawn` in co-op and `none` in deathmatch and teams. |
| `-respawnmonsters on\|off`, `-monsterrespawn on\|off` | Older forms for `-monsters respawn` (`on`) or `spawn` (`off`). |
| `-nodudes` | Disable monsters, equivalent to `-monsters none`. |
| `-respawninventory on\|off` | Enable inventory pickup respawns independently of item respawns. Default `off`. |
| `-losekeys on\|off`, `-keepkeys on\|off` | Co-op key policy on death. By default keys are lost. Use `-losekeys off` or `-keepkeys on` to retain them. |
| `-holsterweapon on\|off`, `-chaseview on\|off` | Allow weapon holstering or chase view in dedicated deathmatch. Both default to `off` there. Co-op, teams, and graphical hosts allow both. |
| `-lives N` | Lives per player per level in co-op. Range 0–255, default `4`. Set `0` for unlimited respawns. |

`permanent` keeps weapon pickups available. `respawn` restores collected
pickups after a delay, and `markers` shows their locations during that delay.
Monster `spawn` enables the map's enemies. Monster `respawn` also brings killed
enemies back. Use these named rules for a network match because the server
applies them over the legacy `-cN`, `-m`, and `-tN` options.

#### Starting map and rotation

| Argument | Values and defaults |
| --- | --- |
| `-vN`, `-lN` | Select a one-based episode (1–7) and level (1–64). Default `-v1 -l1`. Use an episode and level available in the loaded game. |
| `-map FILE`, bare `.map` filename | Start on an explicit map in a registered edition. With `-map`, the `.map` suffix is optional. |
| `-maprotation LIST` | Comma-separated map filenames or episode aliases such as `E1L1,E1L2,arena.map`. Omit padding around commas. |
| `-maplist FILE` | Read a local rotation file of up to 128 KiB. Use one map per line. Blank lines and comments starting with `;` are ignored, including comments after a map. The `#` character is preserved in map names. Relative paths start from the launch directory. |

A valid explicit map takes precedence. Otherwise, the server uses the first
rotation entry if configured, or the selected episode and level. The last
`-maprotation` or `-maplist` supplied sets the rotation. A rotation holds up to
256 entries, each at most 240 bytes and free of `..`. It wraps after the last
entry. If the starting map is in the rotation, the next map follows it. A
starting map outside the rotation is followed by the first entry. Without a
rotation, co-op advances through the episode. Competitive score and time limits
reload the current map. An enabled **Level Exit** follows the map's exit
destination.

### Game data and configuration

| Argument | Purpose |
| --- | --- |
| `-gamegrp FILE` | Select the main game archive, such as `DUKE3D.GRP` or `REDNECK.GRP`. The engine normally detects installed game archives. |
| `-j DIR` | Add a game-data search directory. Repeat the flag for multiple directories. |
| `-game_dir DIR` | Select a mod directory and add it to the search path. A relative mod directory also loads its archives. |
| `-g FILE`, `-grp FILE` | Add a GRP, ZIP, PK3, or PK4 archive. Repeat to set the load order. A bare archive filename also adds it. |
| `-addon N` | Select a detected Duke add-on. `1` is Duke It Out in D.C., `2` is Duke: Nuclear Winter, and `3` is Duke Caribbean: Life's a Beach. `0` leaves selection to normal game-data detection. |
| `-x FILE`, `-mx FILE` | Select the main CON script or add a CON module, respectively. A bare `.con` filename selects the main script. |
| `-h FILE`, `-mh FILE` | Select the main DEF file or add a DEF module, respectively. A bare `.def` filename selects the main file. |
| `-rts FILE` | Select a Remote Ridicule sound bank for taunts. A bare `.rts` filename also works. |
| `-clipmap FILE` | Add a sprite clipping map in builds that support clip shapes. |
| `-noautoload` | Skip the `autoload` directories. Rednukem loads explicit archives and archives in a relative mod directory separately. |
| `-usecwd` | Use the launch directory for game data and configuration. |
| `-cfg FILE` | Select an alternate configuration file. Default `rednukem.cfg`. |
| `-cachesize KIB` | Request an art cache in KiB. Default 196608 KiB (192 MiB) on standard builds, or 8192 KiB (8 MiB) on GEKKO. A loaded DEF can override the request, and the engine can reduce it to fit detected memory. |

The short options `-g`, `-h`, `-j`, and `-x` also accept the value joined
directly to the flag.

### Network console settings

For startup console settings, use `settings.cfg` or the matching
`<name>_settings.cfg` when using `-cfg <name>.cfg`. Rednukem runs that script
and then `autoexec.cfg` before the server starts. Enter each setting as a
console command, such as `net_snapshotrate 30`. An explicit `-stunserver` or
`-discord-server-address` takes precedence over the corresponding value in
either script. A `password` command in a startup script can replace the launch
password.

| Console setting | Values and defaults |
| --- | --- |
| `net_stunserver VALUE` | `auto` (default) uses Google's public STUN servers on UDP 19302. Choose `off` or a custom `HOST[:PORT]`. Custom ports range from 1 to 65535 and default to 3478. Put IPv6 literals in brackets. |
| `discord_server_address URI` | Advertise an explicit public `rednukem://` link of up to 128 bytes after normalization. An omitted port uses `23513`. Default `""` advertises the STUN-discovered link when available. |
| `net_packetcopies COUNT` | Total UDP datagrams per transmission, including the original. Range 1–8, default `1`. |
| `net_snapshotrate RATE` | Server snapshots per second. Range 1–30, default `20`. Simulation runs at 30 Hz. |
| `sv_autoteambalance 0\|1` | Keep team sizes within one player in teams mode. Default `1` enables balancing. |

### Managing a running server

Reaching a score or time limit opens a **15-second intermission** with the
final scoreboard and a countdown. Gameplay stops during the intermission
while networking continues.

Use `server_rule NAME VALUE` in the server console to change an exposed rule,
for example `server_rule friendlyfire on` or `server_rule autoaim hitscan`.
Use `server_rule autoaim unset` on a dedicated or graphical host to restore each
player's saved Auto Aim preference and let them change it during play.
Use `password TEXT` to change the password for future joins or `password ""`
to open the server.
Use `servername "NAME"` before starting a listen game or while hosting to set
its public name for the current process. Use `servername` to show the current
name and `servername ""` to list the server by address.
`maplist` displays the rotation, `nextmap` advances it, and `restartmap`
restarts the current map with starting equipment. `changelevel 1 2` selects
episode 1, level 2; `map arena.map` loads a custom map.

With a positive co-op life limit, lethal damage leaves a player
downed. A living teammate can approach and press **Use** to revive them with
up to 50 health, preserving equipment and the current life. Revival requires
close range and line of sight. A downed player can instead hold **Use for three
seconds** to spend a life; releasing the key cancels the hold. Release and press
Use again to respawn when lives remain. Eliminated players spectate surviving
teammates using **See Co-op View**. When everyone is eliminated, the intermission
leads to a fresh restart of the current map.

Life budgets reset on a new level. Changing `server_rule lives` during play also
resets everyone's budget and returns downed or eliminated players to play.
Reconnecting with the same address and name
during a level retains the remaining lives and downed/eliminated state. Normal
co-op progression carries health and equipment into the next level and clears
the old level's keys. Restarts reset equipment. Supported episode and RRRA
cinematics are coordinated across players and rendered on graphical instances.

## Chat, voting, scoreboard, and lagometer

Open **Send Message** to chat. In team games, Tab switches between public and
team chat while keeping the draft. The console equivalents are `say MESSAGE`
and `say_team MESSAGE`. The server chooses team-message recipients from the
current team assignments.

Players can propose `callvote map MAP`, `callvote next`, `callvote restart`,
or, in team games, `callvote shuffle`. Answer with `vote yes` / `vote no`, or
the displayed F1/F2 controls when those keys are unbound. Votes last 30 seconds;
the caller votes yes automatically. At least 51% of the original eligible
players must approve. Late joiners cannot vote in an existing ballot, and
departures do not lower its threshold. Accepted vote calls have a two-minute
per-player cooldown. Votes cannot interrupt the match intermission.

Team balancing is controlled by `sv_autoteambalance` in the
[network console settings](#network-console-settings). A passed shuffle vote
assigns balanced random teams on the current map.

Press **Home** in the browser or **F11** in the desktop game to toggle the
scoreboard. The **Show DukeMatch Scores** control can be remapped. The `scores`
console command toggles the same scoreboard. It shows server-supplied names,
teams, scores, lives, ping, connection time, and country flags. Country lookup
uses the bundled offline database. Private and unknown addresses have no country
flag. Players who leave their name blank receive an available **Duke00–Duke99**
name.

The frag grid at the top of the screen is hidden by default. Enter
`r_playerfrags 1` in the console to show it in deathmatch or team deathmatch.
Enter `r_playerfrags 0` to hide it again.

`cl_lagometer 1` (alias `net_lagometer 1`) enables the network graph. It displays
snapshot timing, round-trip latency, missing updates, and connection trouble.
`net_socialstatus` prints scoreboard and voting information to the console.

## Maps and addons

Host an addon using its normal resource selections. The server advertises the
loaded base archives, addon files, load order, compiled CON identity, and current
map. Clients supply their own compatible base game archives. Duke Nukem 3D's
Atomic Edition 1.5 and 20th Anniversary World Tour base GRPs can be used
together. Missing or incompatible required files are reported with their sizes
and content checksums.

Missing or different custom maps download automatically over the game
connection. They must pass content and map-structure checks before loading.
Binary Build map versions 7–9 are supported, up to 16 MiB, including validated
TROR links. Text-format version 10 maps are not supported by this transfer path.
Addon resources are also downloaded when necessary. Verified downloads live in
`.rednukem-addon-cache/` under the game's working directory, separated by content
identity. Installed files are not replaced, and archives stay packed.

Changing the active addon requires an **automatic restart and reconnect**.
The restart retains the server address, accepted password, and local startup
settings. An already active matching addon does not need a restart. The cache
is checked before reuse; transfer, verification, or activation failures stop
joining with a diagnostic. Addons requiring another executable or external
installation steps still require manual installation. Keep cached maps and the
matching addon available for packet-demo playback.

Gameplay sounds and taunts are relayed by the server. Dedicated servers keep
sound timing without opening an audio device; active loops are included when
a player joins or starts a packet recording.

## STUN, Discord, and connection links

`net_stunstatus` (alias `net_stun_status`) displays discovery status and the
available `rednukem://` join link. Set discovery with `-stunserver` or
[`net_stunserver`](#network-console-settings).

On a client, the scoreboard footer shows the server IP address and UDP port used
for that connection. Listen hosts see their STUN-discovered address when
discovery succeeds.

Rednukem enables Rich Presence automatically for Duke Nukem 3D and its PC add-ons
when the Discord desktop app is running and signed in on the same computer.
For other Rednukem games or to use a custom Discord application, set its public
Application ID with `discord_appid ID` or the startup option `-discord-appid ID`.
Use `discord_appid ""` to restore the game's default. `discord_status` shows the
active application ID and connection state.

Presence publishes the map, mode, session time, and party size, and supports
joining and inviting through Discord. Discord uses the human player count for
party capacity, so an invited player can replace a bot on a full in-game roster.
It registers a per-user Discord launcher; `discord_register` retries that
registration. Duke Nukem 3D invitations can start the game from a shared
Rednukem installation with multiple games. Discord Rich Presence runs on
graphical instances. Use `discord_enabled 0` or `-discord-disabled` to disable
it.

Both graphical and dedicated hosts can use
`discord_server_address rednukem://public-host:23513` (or
`-discord-server-address URI`) to advertise an explicit join link. Use
`discord_server_address ""` to return to the STUN-discovered link.

On Windows and Linux, Rednukem automatically registers `rednukem://` links for
your OS user on startup if there is no configured handler. Linux requires
`xdg-utils`. If you move the executable or want another installation to open
links, choose **Register connection links** in the Windows or Linux GTK launcher
for that installation. Use `-setup` to open the launcher if it is hidden.
Running `./rednukem -register-uri` (`rednukem.exe` on Windows) also registers
links and exits without loading the game.

Open a link directly with
`./rednukem -connect-uri rednukem://server.example:23513` or pass a bare URI
such as `./rednukem rednukem://server.example:23513`.
Links accept hostnames, IPv4, and bracketed IPv6 addresses; the omitted port
defaults to 23513. A link contains only the endpoint: passwords, map paths,
queries, and fragments are not supported. Link launches accept no additional
arguments; use ordinary `-client` launching when extra startup options are
needed. Configure the local game installation before using external links.

## Demos and compatibility

Choose **Play Demo** below **Multiplayer** on the title screen, then use
**Open** to browse for an `.edm`, `.dmo`, or `.rnpd` file. Click the
timeline to seek. The player shows elapsed and remaining time and offers
rewind, a Play/Pause toggle, one-tick stepping, and speed presets from
0.25× to 3×. Demos start in first person. Use the camera button to cycle
through **Demo Cam**, **3rd Person** (the F7 chase view), and **1st Person**.
The button shows the next view in the cycle. **Hide UI** hides the controls,
and Escape toggles them. In multiplayer packet demos, press your **See Co-op
View** key to cycle through the recorded players. While the controls are hidden,
press your scoreboard key in the browser or **F11** on desktop to toggle the
scoreboard. Select **Close** to return to the title menu and its automatic demo
rotation. Title music is muted while the player is open.

Use Tab or the arrow keys to navigate, and Enter to activate a control.
With the timeline focused, Left and Right seek one second at a time.
Space toggles playback, Home and End seek to the beginning and end, and
comma and period step backward and forward one tick.

**Demo Autorecording** in **Player Setup** defaults to **On**. Clients and listen
hosts begin recording when at least two humans are in the game and finish when
the local player disconnects or stops hosting. The files are named
`auto-YYYYMMDD-HHMMSS-NNN.rnpd`. Use `demo_autorecord off` to disable future
automatic recordings. The game saves this setting in its cvars config file.

Add `-recordserverdemos` to a `-dedicated` launch to save one `.rnpd` file for
all players. Recording begins when at least two players are in the match,
including at least one human. It ends when the last human leaves or the total
drops below two players. Each recording opens a new
`auto-YYYYMMDD-HHMMSS-NNN.rnpd` file in the server's working directory.
Only public chat is saved in these shared demos.

Use `net_record` to start a manual recording while alone in a live game or with
autorecording off.

```text
net_record match
net_stoprecord
net_disconnect
net_playback match.rnpd
```

`net_record match` saves `match.rnpd`. You can also supply the `.rnpd` suffix
when recording. `net_playback` takes the full filename including the extension.

A manual dedicated-server recording needs an active player to set its initial
viewpoint.
Packet demos store accepted authoritative snapshots and presentation messages,
including changing rosters and map transitions. Recording starts with a full
snapshot and uses changes against the previous recorded snapshot when they save
space. Each map or viewpoint bootstrap starts a fresh baseline. While snapshots
are arriving, the recorder writes an indexed full snapshot about every five
seconds. Seeking loads the nearest checkpoint at or before the target when that
saves replaying earlier packets. Deflate compression still groups the records
into blocks. Recording can start during a match.
Playback uses the snapshot path without rerunning gameplay or requiring a live
server. It verifies the recorded CRC of each map before applying its snapshots.
Keep the matching game, addon, and maps available locally. Earlier packet demos
require a build that supports their format.

Legacy `.dmo` playback and the existing `.edm` input-demo recorder/player retain
their offline paths.
Original lockstep demos are not converted to packet demos, and their fixed
roster format cannot represent hot joins. Existing lockstep multiplayer clients
cannot connect to the authoritative server. A `NETCODE=0` build retains offline
play and legacy demos but cannot host or join this multiplayer protocol.

## Remote console (RCON)

Start a dedicated Rednukem server with `-rconpassword "your-rcon-password"`.
In the game console, set the same password and issue the command.

```text
rconpassword "your-rcon-password"
rcon status
rcon kick 1
```

RCON uses the current server's game UDP address by default. From the title
screen, or to manage a different server, first enter `rconaddress host:port`.
The port defaults to 23513. Enclose IPv6 addresses in brackets. Use
`rconaddress ""` to select the current server again. The client password is
kept for the current process. Use `rconpassword ""` to clear it.

| Command | Effect |
| --- | --- |
| `rcon status` | List the current map, game mode, and connected players with slot numbers. |
| `rcon kick SLOT` | Disconnect the player at the slot number shown by `rcon status`. |
| `rcon map E1L2` | Load an available server map. |
| `rcon next` | Advance through the map rotation or co-op episode. In a competitive game without a rotation, restart the current map. |
| `rcon restart` | Restart the current map. |
| `rcon shuffle` | Reassign teams on the current map in team games. |

The last three commands apply the corresponding successful vote action
immediately. Authentication uses a one-use challenge on the game port, and
commands and replies are sent in readable form. Use a strong RCON password
distinct from the server's join password.

## Diagnostics and transport settings

Use the graphical game's console or dedicated-server standard input. On
Windows, the dedicated server accepts commands from a terminal or a
standard-input pipe. Set packet copies and snapshot rate with the
[network console settings](#network-console-settings).

| Command or setting | Purpose |
| --- | --- |
| `net_status` | Session role, map generation, server tick, players, rules, life states, and snapshot diagnostics. |
| `net_fakelag 100` | Add a fixed 100 ms delay per incoming or outgoing UDP datagram. Range 0–999 ms. |
| `net_fakejitter 50` | Add an independently chosen delay of 0–50 ms per datagram on top of `net_fakelag`. Range 0–999 ms. |
| `net_fakeloss 5` | Independently drop 5% of incoming and outgoing datagrams on average. Range 0–100%. |
| `net_disconnect` | Leave the session or packet-demo playback. |
| `net_audiostatus` | Logical sound instances, loops, and received/playback counts. |
| `quit` | Exit the game or dedicated server. |

Use the three `net_fake*` commands on either end of a localhost session to
exercise the client lagometer with simulated network conditions. Each setting
applies to the game process where you enter it and defaults to `0`. The graph
shows measured round-trip latency and snapshot loss.

The wire format encodes numeric fields explicitly in little-endian order.
Full/delta snapshots use the shared LZ4 codec, with acknowledged baselines and
full-state recovery. Snapshot application validates world references and
rebuilds sprite lists before presenting the state. Native pointers, savegame
loading, and server credentials are not part of world snapshots.

The implementation is in `source/rr/src/rnet*.cpp`. Tests under
`tests/rednukem-network/` cover the snapshot codec, content, gameplay rules,
packet demos, and real game processes; Rednukem social and URI tests also live
under `tests/network/`.
