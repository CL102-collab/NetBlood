# Authoritative multiplayer

NBlood uses a UDP client/server protocol. The server runs the world at 30 ticks
per second and owns combat, damage, enemies, pickups and map transitions. Clients
send input commands, predict local movement and immediate weapon presentation,
then reconcile with acknowledged server snapshots. Remote players and moving
geometry interpolate between snapshots. Prediction never applies damage or
runs weapon callbacks on a client.

View interpolation is enabled by default (`cl_interpolate 1`). Ordinary
snapshot acknowledgements preserve the local camera's movement blend, including
when the server has acknowledged every pending input. First snapshots and
teleports still reset the view immediately.

All participants need matching game content and a build that supports the
16-player protocol. Missing or different maps are downloaded automatically.
Legacy demo playback remains available.

## Hitscan lag compensation

Dedicated and listen servers keep one second of player collision history: 31
samples at the 30 Hz simulation rate, independently of the snapshot send rate
(20 snapshots per second by default). Each input command includes the server
time represented by the client's interpolated view. The server bounds that
time using the connection's measured latency and its snapshot interval, then
keeps the validated time with the queued command.

For a player's hitscan shot, the server temporarily moves the other players to
their historical collision poses, interpolating positions between samples.
Hitscan autoaim uses the same history. The shooter stays at the authoritative
firing position. The server restores all poses and sector lists before applying
damage, triggers, or effects, so the normal authoritative snapshots and events
announce the result. Projectile simulation continues to use the current world.

History is cleared across map changes, respawns, disconnections and teleports;
shots cannot reach back into another life. Rewind never exceeds one second.
The history follows simulation samples; client interpolation between less
frequent snapshots can differ slightly during abrupt direction changes.
Walls, doors, monsters and other map objects use their current collision state.
This means a player can receive a valid delayed hit after moving behind cover.

## Hosting and joining

The same executable supports a graphical listen server and a dedicated server.
Use the Multiplayer menu to host or join, or launch from a terminal. See the
[dedicated server startup settings](#dedicated-server-startup-settings) for all
server options, defaults, and allowed combinations.

See [Server browser and public listings](server-browser.md) to find or advertise
internet games.

```sh
# Dedicated co-op server, up to 16 players, default map E1M1.
./nblood -dedicated -server 16 -gametype coop -port 23513

# Co-op with six lives per player for each level (default: four).
./nblood -dedicated -gametype coop -lives 6

# Dedicated team server with teammate damage.
./nblood -dedicated -gametype teams -friendlyfire on -port 23513

# Fill to four Bloodbath players with bots once someone joins.
./nblood -dedicated -server 8 -minplayers 4 -gametype bloodbath

# Dedicated Bloodbath server allowing holstering and chase view.
./nblood -dedicated -gametype bloodbath -holsterweapon on -chaseview on

# Join it, including after the level has already started.
./nblood -client 192.168.1.10 -port 23513

# Graphical host; the host occupies one of the 16 player slots.
./nblood -server 16 -gametype bloodbath -port 23513
```

On Windows, substitute `nblood.exe` for `./nblood`. Supply `-j=/path/to/Blood`
when the game assets are elsewhere. Game types are `coop`, `bloodbath`, and
`teams`. Dedicated servers default to eight slots. Use `-maxplayers N` or
`-server N` to select a capacity from 1 to 16. `-map E1M2` selects an initial
map. The dedicated server needs game assets, runs without a window or audio
device, leaves all player slots available, and continues running after everyone
disconnects. A joining client loads the map and receives a complete snapshot
before entering play while the server continues running.

Set **Min Players** under **Multiplayer → Host a Game** to fill empty slots with
bots. Use `-minplayers N` for dedicated servers. The minimum defaults to 0,
which disables bots, and values above **Max Players** use that capacity. The
host counts toward the minimum. A dedicated server adds bots when the first
human joins and removes them when the last human leaves. While humans are
playing, joining players replace bots as needed, and bots fill vacancies when
players leave. The scoreboard marks bots with `[BOT]`.
The server browser counts human players.

Listen hosts can choose **Off** (default), **On**, **Hitscan Only**, or **Unset**
under **Auto Aim** on the multiplayer setup screen before choosing **Start Game**.
Both graphical and dedicated servers accept `-autoaim unset|off|on|hitscan`.
With **Unset** (the dedicated default), every player, including the listen
host, starts with their saved Auto Aim preference and can change it during play
in **Options → Game Setup → Auto Aim** or with `cl_autoaim 0` to turn it off.
The other three modes apply to every player.

Open **Spawn Rules** on the multiplayer setup screen to configure **Telefrag**,
**Spawn Area**, **Spawn with Weapon**, and **Spawn protection**. Telefrags are on
by default. In Bloodbath and Teams, **Smart Random** prefers starts away from
enemies and out of their sight. **Farthest From Enemies** maximizes the distance
to the nearest enemy. Co-op uses its usual starts.

**Spawn with Weapon** applies on entry and after death. You can choose a
specific weapon, a random weapon, or **All Weapons** with maximum ammo.
The default loadout is the pitchfork. Living co-op players carry their
inventory to the next map as usual.

**Spawn protection** gives players 0–30 seconds of invulnerability after
respawning in any game type. The default is 0. A protected player's sprite is
drawn at half opacity while protection lasts.

Set **Level Exit** to **On** on the multiplayer setup screen to allow map exit
triggers in Bloodbath and Teams. It defaults to **Off**. The server follows the
map's normal or secret destination, or advances through its configured rotation.
Co-op keeps its usual level progression.

Add `-password "crypt key"` to a dedicated or graphical server launch to require a
password. On a running graphical host, use `password "crypt key"` in the
console to set or change it, or `password ""` to open the game. Changes apply
to new joins. The host password lasts for the current hosting session and is
separate from the remembered password under **Multiplayer → Join a Game**.
Clients joining a protected server authenticate with a one-use challenge, so
the join password stays off the network. Live multiplayer requires the new
join handshake on both the client and the server.

Dedicated servers accept `-friendlyfire on|off`, defaulting to `off`. It controls
damage between teammates in team games and between players in co-op; self-damage
is unaffected. The setting persists across map changes and cannot be changed by
connected clients. `net_status` reports the effective value as `friendly_fire`.

When a dedicated server's score or time limit is reached, the match ends with a
**15-second pause** before the next map loads. All clients automatically see the
final scoreboard and a countdown at the bottom of the screen. Movement, combat,
AI and level timers stop during this pause; network traffic and joining remain
available. The results include the winning frag and stay fixed if players join
or leave while the countdown runs. A player joining during the pause sees the
same results and the time remaining.

At the deadline, the server advances once to the next map in its rotation,
wrapping after the last entry. With `-episode`, co-op time limits follow the
episode's normal exit. In other games without a rotation, the limit reloads
the current map. The next match starts with a fresh scoreboard. Active player
votes are canceled, and new votes cannot interrupt the pause. The operator
can still change maps explicitly.
Vote- and operator-triggered map changes outside this pause remain immediate;
the pause applies to automatic score/time limit endings. Packet demos preserve
the final results and the countdown; legacy input demos remain unchanged.
`net_status` reports `NET intermission`
with its active state, remaining milliseconds and frozen level time.

Open chat with the **Send Message** control. Normal chat shows **`say:`**.
In team games and co-op, a **Tab key icon** appears before the prompt: press
Tab to switch to **`team say:`**, or press it again to return to normal chat.
Switching keeps your draft; Enter sends it and Escape cancels it. Each new
chat starts in normal mode. Bloodbath offers normal chat only.

Team messages appear as **`[TEAM] Name: message`** and reach only players on
the sender's team, including the sender. In co-op, all players are teammates.
The server selects recipients from its current team assignments. Packet demos
retain only the chat delivered to their recorded player; opposing-team chat
is not included.

Players can propose **`callvote restart`** in co-op, Bloodbath and team games.
A passed vote restarts the **current map with fresh scores and starting
equipment**, preserving the game mode, server settings, team assignments and
map rotation position. Restart voting works on dedicated and listen servers,
with or without a map rotation.

In team games, players can also propose **`callvote shuffle`** in the console.
Players answer with **`vote yes`** or **`vote no`**; **`vote_status`** shows the
current ballot and **`vote_maps`** lists available vote commands and maps.
Team shuffling is available without a map rotation. Bloodbath and co-op reject
shuffle requests, and `-mapvote off` disables map, restart and shuffle votes.

If the shuffle passes, the server randomly divides all currently connected
players into two teams whose sizes differ by at most one, then restarts the
**current map with fresh scores and starting equipment**. Players respawn with
their new team's color and spawn points. The map rotation position and all
server settings stay the same; the new teams persist into subsequent maps.
Connection ages and vote cooldowns are retained. Packet demos record the vote,
restart and resulting team assignments.

Map, restart and shuffle votes share the same rules: a vote runs for **30 seconds**, the
caller automatically votes yes, and at least **51% of the players eligible at
the start** must vote yes. Late joiners can watch but cannot vote in that ballot;
departures do not lower its threshold. Only one vote can run at once, and each
player has a shared **two-minute cooldown** between accepted vote calls.
Votes cannot interrupt the end-of-match pause. Server rules, including
the game type, remain under the server operator's control.

In dedicated Bloodbath games, holstering weapons and chase view are disabled by
default. Enable either with `-holsterweapon on` or `-chaseview on`; both options
accept `on|off`. These restrictions do not affect co-op, team games, graphical
hosts, single player, or legacy demo playback. The settings are sent to joining
clients and retained across map changes, and clients cannot override them.
`net_status` reports the effective permissions as `holster_weapon` and
`chase_view`. These options restrict the player controls; normal weapon switching
and weapon lowering caused by gameplay still work.

In the graphical host setup, select **Cooperative** and set **Number of Lives**
between **Friendly Fire** and **Player Keys**. It accepts 0 to 99 and defaults
to **3 lives per player per level**. Dedicated co-op servers use `-lives N`,
accept 0 to 255 and default to **4**. Both settings count the initial life.
Set the limit to **0** for unlimited ordinary respawns.

With a positive life limit, lethal damage puts a player into a kneeling state.
A living teammate can approach and press **Use** to revive them with **50 health**,
preserving their current life and inventory. Revival requires line of sight and
close range. Kneeling players cannot fight or move and remain safe from further
damage while waiting. To give up instead, hold **Use for three seconds**;
releasing it cancels the hold. The
screen shows the bound key and hold progress. Only giving up deducts a life;
press Use again after the death animation to respawn if any lives remain.

Players with no lives left can only spectate surviving teammates. The **See
Co-op View** control cycles between them; the HUD shows the target and bound key.
Remaining lives appear only on the co-op scoreboard for every player, with `DOWN`
or `OUT` labels for incapacitated or eliminated players. Once every connected
player is out of lives, the server fully restarts the **current map**: all player
keys, weapons, ammo, armor, inventory and powerups reset, monsters and pickups
return, and everyone receives a fresh life
budget. The usual starting pitchfork is provided. An empty server does not loop
through restarts. New levels also replenish lives; a successful co-op level exit
retains the normal inventory-carryover rules.

Late joiners receive their own full budget. Reconnecting with the same address
and player name during a level retains remaining lives and kneeling/eliminated
status. Lives and revival state are authoritative, reported by `net_status`, and
included in packet demo recording/playback. Legacy input demos remain unchanged.

The port uses UDP. Clients connect directly to the server address. The server
checks protocol, content and map identity.

### Join links on Windows and Linux

NBlood automatically registers `netblood://` links for your OS user on startup
if there is no configured handler. Registration needs no administrator or root
access. Windows registers `netblood` under `HKEY_CURRENT_USER\Software\Classes`.
Linux requires `xdg-utils`, installs `netblood.desktop` in
`$XDG_DATA_HOME/applications` (normally `~/.local/share/applications`), and uses
`xdg-mime` to associate `x-scheme-handler/netblood`.

If you move the executable or want another installation to open links, choose
**Register connection links** in the Windows or Linux GTK launcher for that
installation. Start the game with `-setup` to open the launcher if it is hidden.
You can also register from the command line without loading game assets.

```sh
./nblood -register-uri
```

```bat
nblood.exe -register-uri
```

Websites and chat messages can now link to `netblood://server.example:23513`.
The browser may ask whether to open NBlood. Hostnames, IPv4, and bracketed IPv6
are supported, for example `netblood://192.0.2.10:23513` and
`netblood://[2001:db8::10]:23513`. Omit the port to use **23513**. A single
trailing slash is accepted. Credentials, query strings, fragments and map paths
are not supported; the server selects the map and game rules.

You can also open a link directly with
`./nblood 'netblood://server.example:23513'` or
`./nblood -connect-uri 'netblood://server.example:23513'` (`nblood.exe` on
Windows). Link launches accept exactly one URI and **no additional arguments**;
use ordinary `-client`/`-port` launching when you need other command-line options.
Malformed links stop with an error before game options or files are processed.

A link starts a new game process and joins automatically, skipping intros and
the usual startup dialog once a configuration exists. The initial working
directory is the executable's directory, so a browser's directory cannot
change which portable game files are found. Normal user-profile settings and
Steam/GOG asset discovery still apply. Set up the installation and its game
assets normally before opening links. The existing Windows prompt for an
already-running copy still applies; links do not replace an active session.

Discord can also display the current session and let friends join or invite
players through its desktop client. See [Discord Rich Presence](discord.md) for
Application ID configuration and launch registration.

Hosted games can use [public STUN discovery](stun.md) to find their mapped UDP
endpoint for connection links and Discord invitations. Google's public servers
are the default; `-stunserver off` disables discovery. STUN does not guarantee
reachability through restrictive NAT/CGNAT.

### Client version compatibility

On connection, the server advertises its required network protocol version and
build label before admitting a player or transferring game content. The current
required protocol is **11** for both native and browser builds. The build label
identifies the executable for diagnostics. Raise the protocol version when the
join handshake or gameplay packet format changes incompatibly.

An older client receives an error showing its version and the server requirement,
with instructions to update the game and reconnect. A newer client connecting to
an older server is told to ask the server administrator to update or use a
matching game version. Updated clients keep this message on the connection
screen; no map or gameplay state is loaded after an incompatible advertisement.

The version announcement uses a stable connection format separate from gameplay
packets. A diagnostic rejection also uses the connecting client's advertised
protocol so earlier clients can read the explanation through their existing
error handling. Live gameplay requires an exact protocol match.
Clients and servers also need the current join handshake, which validates
passwords with a one-use challenge before transferring content.

### Automatic map downloads

When a joining client's installed map is missing or has a different checksum,
the client first checks its download cache, then requests the server's current
map if necessary. This also works when the server changes maps. A progress
indicator appears while downloading; the client enters play only after the
complete map passes checksum and format validation. Other players and the
server continue running during the transfer.

Downloads use the existing reliable UDP connection in bounded windows of four
16 KiB chunks. Maps are limited to 16 MiB. The server serves only its current
map, and clients cannot request arbitrary server files. Interrupted transfers
are discarded; a later connection starts a fresh transfer.

Validated maps are stored in `.nblood-map-cache/` under the game's working
configuration directory (`-usecwd` uses the current directory). Generated cache
filenames use the map identity, never the server's path. Installed maps are not
overwritten. The cache is checked again before reuse; corrupted files trigger a
fresh download. If downloading or saving fails, joining stops with an error in
the console. The cache can be removed while the game is closed to reclaim space.

This map-transfer step sends only the `.MAP` file. An addon server advertises
its resource package separately, before map loading, as described below.

### Automatic addon activation and downloads

Start an addon server with the same resource options used to play that addon
locally. For example, if Death Wish is installed in `addons/DeathWish`:

```sh
./nblood -dedicated -game_dir addons/DeathWish -ini DW.INI \
  -gametype coop -episode 1 -port 23513
```

Use the INI filename supplied by the installed package. Keep additional
`-g`, `-h`, `-mh`, `-rff`, `-snd` or `-art` options required by its launcher.
The server advertises the selected files and their loading order automatically;
there is no addon-specific information to put into an invitation. A normal
`netblood://server.example:23513` link, Discord invitation, or in-game connection
uses the same activation process.

After any required password is accepted, the client checks for an exact matching
addon in its installation/search directories and their `addons/` and `mods/`
subdirectories. A matching installed package is reused without downloading it.
Otherwise, the client downloads the required addon files directly from the game
server over the existing reliable UDP connection, displaying progress. File
sizes and MD5 checksums must match before the package can be used. Players still
need their own installed base Blood game data; base archives are not supplied
by the server. Files explicitly placed in an addon directory, including
replacement archives, are treated as addon content.

When different resources must be activated, the game displays **"NetBlood has
to restart to activate the server's addon"**, then automatically restarts and
reconnects. The accepted server password and normal local configuration are
retained, so no second password entry or manually edited launcher is necessary.
The server keeps running during the download and restart. An already active
matching addon joins without restarting.

Downloaded packages are kept in `.nblood-addon-cache/` in the game's working
configuration directory. Files remain inside an addon-specific directory, with
their original relative layout; installed addons and configuration files are
not overwritten. Archive files stay packed. The cache is rechecked before
reuse, and missing or corrupted files are downloaded again. A complete package
is published only after all its files verify. A failed transfer or activation
stops joining with a diagnostic instead of loading a partial package or
repeatedly restarting. The cache can be removed while the game is closed to
reclaim space.

The transferable package contains game resources such as the selected INI,
archives, definition scripts, maps, artwork, models, sounds and cinematics.
It does not install or run addon executables or shell scripts. Addons that need
an external installer, custom executable, or files outside their resource
package still need manual installation.

## Missing or different mod assets

Before downloading a map or entering the game, clients check the server's
required asset manifest. A failed check shows each affected filename, its
expected size in bytes, and its expected MD5 checksum. The report distinguishes
missing files, different contents (including changes with the same file size),
and correct files that are present but were not loaded by the selected mod.
Use Page Up and Page Down to browse the error screen. The full report is also
written to the game log and `net-content-mismatch.txt` in the current game
configuration directory. For example:

```text
NET asset missing: EXAMPLE.DAT | size=0 bytes | md5=d41d8cd98f00b204e9800998ecf8427e
```

The values describe the server's required file, so they can be compared with
the mod package using `md5sum` or another MD5 utility. Automatic addon activation
runs before this check. If the final check still fails, verify the base game
installation and the server's addon setup; files outside the advertised addon
package may need to be installed manually. Resource selections are fixed at
startup, which is why activating a different addon requires the automatic
restart above.

The inventory covers selected RFF archives, ART files, external resource
overrides, loaded definition scripts and their tracked asset dependencies.
Maps use the separate map-transfer check. If files match but effective gameplay
definitions differ, the error advises checking extra overrides and load order.
File diagnostics require updated clients and servers. Earlier authoritative
clients retain their original fingerprint check and receive a shorter error.
MD5 identifies file contents here; it is not a signature or an authenticity check.

## Dedicated server startup settings

Run `./nblood -dedicated` (`nblood.exe -dedicated` on Windows) to start an open
eight-player co-op server on UDP port 23513. With the stock `BLOOD.INI`, the
initial map is E1M1. Dedicated mode skips the setup window, intro, and demo
loop. It runs without a window or audio device.

Use `-option value` or `-option=value`. Use the equals form for values that
start with `/` or `-`, for example `-j=/srv/blood/assets`. Quote values with
spaces. Game types, mode names, and `on`/`off` ignore letter case. Use decimal
integers for numeric server rules. A repeated rule takes its last value.

### Server mode and connection

| Option | Values and defaults |
| --- | --- |
| `-dedicated` | Starts a headless server. The match-rule flags below require it except for `-autoaim`, which also works with `-server`. |
| `-recordserverdemos` | Automatically record packet demos on the dedicated server with at least two players, including at least one human. Bots count toward the total. Off by default. |
| `-maxplayers N`, `-server N` | Player capacity 1–16, default 8 in dedicated mode. Supply the same capacity if using both forms. `-server N` by itself starts a graphical host. |
| `-minplayers N` | Minimum total players, including bots, while at least one human is on the dedicated server. Defaults to 0 and is capped at the player capacity. Joining players take priority over bots. |
| `-port PORT` | UDP listen port 1–65535, default 23513. The server listens on all interfaces. |
| `-servername NAME` | Dedicated server name in the [server browser](server-browser.md#set-a-server-name), up to 20 characters. The default is the IP address and port. |
| `-password TEXT` | Case-sensitive, up to 128 bytes, with spaces allowed and control characters excluded. Omit it or use `-password ""` for an open server. Use this flag to set a dedicated server's password. |
| `-rconpassword TEXT` | Enable the dedicated server's [remote console](#remote-console-rcon) with a separate password. An empty value disables RCON. |
| `-stunserver VALUE` | `auto` (default, Google), `off`, an empty value, or a hostname/IP with an optional port. Custom endpoints default to port 3478. Use brackets around IPv6 addresses. A `netblood://` prefix is accepted for an endpoint. See [STUN configuration](stun.md#configuration). |

### Game mode and maps

| Option | Values and defaults |
| --- | --- |
| `-gametype MODE` | `coop` (default), `bloodbath`, or `teams`. |
| `-map MAP` | Initial stock map name such as `E1M2`, or the path to an external map file. By default the server starts on the first map in the selected INI. |
| `-maplist FILE.txt` | A `.txt` filename on the game search path, without a directory. The server starts with the first entry and cycles the list. The file may contain 1–256 maps and be up to 128 KiB. |
| `-episode N` | Co-op episode to play and repeat. Use a valid non-Bloodbath episode from the selected INI, numbered 1–7. Starts at its first map and follows its normal and secret exits. |

Choose at most one of `-map`, `-maplist`, or `-episode`. A rotation file takes
one map per line, with or without the `.MAP` extension. Blank lines are allowed.
A `;` starts a comment, including after a map name. A `#` is part of the map
name. UTF-8 files with a byte order mark are accepted. The initial map and the
entries in a rotation or selected episode must resolve and pass map validation
before the server starts listening.

### Match rules

| Option | Values and defaults |
| --- | --- |
| `-timelimit MINUTES` | 0–10080 minutes per map. `0` (default) means unlimited. |
| `-scorelimit N` | 0–2147483647. `0` (default) means unlimited. A nonzero limit requires Bloodbath (individual frags) or teams (team score). |
| `-exitlevel` | Enable map exit triggers in Bloodbath and Teams. Off by default. |
| `-autoaim MODE` | `unset` (dedicated default) lets each player choose their own mode. `off` (graphical host default), `on`, and `hitscan` (Hitscan Only) set one mode for all players. |
| `-spawnprotection SECONDS` | 0–30 seconds of invulnerability after respawning in any game type. Default `0` disables protection. |
| `-telefrag on\|off` | Allow teleporter kills. Default `on`. |
| `-spawnarea MODE` | `random` (default), `smart`, or `farthest`. Applies in Bloodbath and Teams. |
| `-spawnweapon LOADOUT` | `default` or `pitchfork` (default), `flare`, `sawedoff`, `tommygun`, `napalm`, `dynamite`, `spraycan`, `tesla`, `lifeleech`, `voodoo`, `proximity`, `remote`, `random`, or `all`. `all` supplies maximum ammo for every weapon. |
| `-weaponsstay MODE` | `norespawn`, `permanent` (default), `respawn`, or `markers`. |
| `-itemsstay MODE` | `norespawn` (default), `respawn`, or `markers`. |
| `-monsters MODE`, `-nodudes` | `none`, `spawn`, or `respawn`. Defaults to `spawn` in co-op and `none` in Bloodbath or teams. `-nodudes` takes no value and selects `none`. The last of the two flags wins. |
| `-friendlyfire on\|off` | Default `off`. Enables damage between teammates in teams and between players in co-op. |
| `-holsterweapon on\|off` | Default `off` in dedicated Bloodbath. Co-op and teams always permit holstering. |
| `-chaseview on\|off` | Default `off` in dedicated Bloodbath. Co-op and teams always permit chase view. |
| `-mapvote on\|off` | Default `on`. Allows players to call the map, restart, or team-shuffle votes available in the current mode. |
| `-difficulty N`, `-s N` | Co-op only. Difficulty 0–4, default 2. |
| `-losekeys on\|off` | Co-op only. Default `on`, which removes keys on death. |
| `-lives N` | Co-op only. Lives per player per level, 0–255, default 4 including the initial life. `0` enables unlimited respawning. |

Weapon, item, and monster modes are available in all three game types.
`norespawn` removes a pickup after collection. `permanent` keeps weapons
available. `respawn` restores pickups after a delay, and `markers` shows a
marker while they are absent. Monster `spawn` enables the map's monsters.
Monster `respawn` also restores killed monsters after a delay. A map's respawn
flags can force or suppress a pickup's usual behavior. Ammo follows the weapon
mode for respawning and the item mode for markers.

### Game data and configuration

| Option | Values and defaults |
| --- | --- |
| `-j DIR` | Adds a game-data search directory. Repeat for multiple directories. |
| `-game_dir DIR` | Sets the addon/mod directory and adds it to the search path. A relative mod directory can also supply automatically loaded archives. |
| `-g ARCHIVE`, `-grp ARCHIVE` | Loads an additional game archive such as `.grp`, `.zip`, `.pk3`, or `.pk4`. Repeat to load multiple archives in order. With no dot in the argument, `.grp` is appended. |
| `-ini FILE` | Selects the episode and map definitions explicitly. Ordinarily Blood uses `BLOOD.INI`. |
| `-h FILE` | Replaces the main definitions file, normally `blood.def`. |
| `-mh FILE` | Loads an additional definitions module. Repeat to load multiple modules. |
| `-rff FILE` | Replaces the main resource archive, normally `BLOOD.RFF`. |
| `-snd FILE` | Replaces the sound resource archive, normally `SOUNDS.RFF`. |
| `-art PREFIX` | Loads ART files using a different base name. `-art CUSTOM` reads `CUSTOM000.ART`, `CUSTOM001.ART`, and so on. The default prefix is `TILES`. |
| `-noautoload` | Skips the normal `autoload` directories. Explicit addon archives still load. |
| `-usecwd` | Uses the launch directory for an isolated installation and configuration. On Windows, the `user_profiles_enabled` marker can still select the user profile. |
| `-cfg FILE`, `-setupfile FILE` | Selects a setup configuration, normally `nblood.cfg`. For unattended runs, create the alternate file before launching. |
| `-cachesize KIB` | ART cache size in KiB. The initial default is 98,304 KiB (96 MiB). A higher saved `CacheSize` or a DEF cache directive can change the effective size. |
| `-maxalloc BYTES` | Resource heap size for builds compiled with `USE_QHEAP`. Default 64 MiB. A zero value selects 32 MiB. |

You can also pass a `.map`, `.def`, `.grp`, `.zip`, `.pk3`, or `.pk4` filename
directly. A bare map name without an extension selects the initial map. These
forms serve the same purpose as `-map`, `-h`, or `-g` respectively. See
[automatic addon activation](#automatic-addon-activation-and-downloads) for
the resources clients can download from the server.

### Settings read from configuration scripts

The server reads `nblood_cvars.cfg` before opening the UDP socket. With, for
example, `-cfg league.cfg`, it reads `league_cvars.cfg` instead. If that cvar
file is missing, it tries `settings.cfg` or `league_settings.cfg`, respectively.
The dedicated server executes `autoexec.cfg` after opening the socket and before
starting the first map. These settings are console variables, so write them as
`name value` lines in a configuration script.

| Setting | Values and defaults |
| --- | --- |
| `net_stun_server` | Same values as `-stunserver`, which takes precedence. Set this in the pre-network cvar file to affect initial discovery. |
| `net_packetcopies` | 1–8 UDP datagrams per transmission, default 1. Can be set in `autoexec.cfg` or on standard input. |
| `net_snapshotrate` | 1–30 snapshots per second, default 20. The simulation runs at 30 Hz. Can be set in `autoexec.cfg` or on standard input. |

Use `-port` for the listener and `-password` for dedicated join authentication.
The `net_port` and `net_address` variables fill in menu fields. The `password`
console variable configures the graphical listen password or the saved client
password. See [console controls](#console-controls) for commands available
after launch, including `net_status` and `restartmap`.

Running with `-dedicated` already enables the behavior of `-nosetup`, `-quick`,
and `-nodemo`. Use `-help` or `-?` to view the executable's help. Client mode,
demo playback, and `-validate` require a separate launch. Use
`-recordserverdemos` for automatic recording or [`net_record`](#demos) to start
a manual recording once a player has joined.

## Console controls

The dedicated server accepts console commands on standard input. The graphical
game uses its usual in-game console. Settings can also be placed in
`autoexec.cfg`.

| Command or setting | Meaning |
| --- | --- |
| `net_status` | Session, player, scoreboard, snapshot, prediction and UDP statistics. |
| `cl_interpolate 1` | Client view interpolation; enabled by default. |
| `net_packetcopies 1` | Total UDP datagrams per transmission, including the original. Range 1–8. |
| `net_snapshotrate 20` | Server snapshots per second; range 1–30, default 20. Simulation stays at 30 Hz. |
| `net_lagometer 1` | Enable the network graph; `0` hides it. |
| `net_fakelag 100` | Add a fixed 100 ms delay per incoming or outgoing UDP datagram. Range 0–999 ms. |
| `net_fakejitter 50` | Add an independently chosen delay of 0–50 ms per datagram on top of `net_fakelag`. Range 0–999 ms. |
| `net_fakeloss 5` | Independently drop 5% of incoming and outgoing datagrams on average. Range 0–100%. |
| `net_disconnect` | Leave the current network session or packet playback. |
| `changelevel 1 2` | Server changes to episode 1, level 2. |
| `map E1M2` | Server loads the named map. |
| `restartmap` | Server restarts the current map. |
| `quit` | Exit; the dedicated server closes its session normally. |

By default, each endpoint sends one copy of each UDP datagram. Higher
`net_packetcopies` settings send identical datagrams with the same ENet
identifiers, so receivers discard the duplicates. Clients include up to eight
recent unacknowledged commands in each input message, so a later message can
recover commands from a lost datagram. ENet retransmits reliable control
messages as needed. Input and snapshot updates use separate channels.

Only the server chooses maps and match rules. Clients can change presentation
settings without changing authoritative gameplay.

## Remote console (RCON)

Start a dedicated NBlood server with `-rconpassword "your-rcon-password"`.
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
| `rcon map E1M2` | Load an available server map. |
| `rcon next` | Advance to the next co-op level or the next map in the configured rotation. |
| `rcon restart` | Restart the current map. |
| `rcon shuffle` | Reassign teams and restart the map in team games. |

The last three commands apply the corresponding successful vote action
immediately. Authentication uses a one-use challenge on the game port, and
commands and replies are sent in readable form. Use a strong RCON password
distinct from the server's join password.

## Lagometer

The graph sits at the right edge, just above the blue team flag, leaving both
team scores visible. Its position stays fixed when the game view is reduced.

The graph follows the presentation used by Quake III Arena:

- The upper graph shows snapshot timing: blue while interpolating, yellow when
  updates are late and the client has exhausted its interpolation interval.
- The lower graph shows round-trip latency in green, delayed updates in yellow,
  and missing snapshots in red.
- A connection interruption indicator appears when updates or input
  acknowledgements stop arriving.

It uses the shared HUD drawing path for software, Polymost, Polymer and Vulkan.
Use the three `net_fake*` commands on either end of a localhost session to
exercise the client graph with simulated network conditions. Each setting
applies to the game process where you enter it and defaults to `0`. The graph
shows measured round-trip latency and snapshot loss.

Reference: id Software's
[`CG_DrawLagometer`](https://github.com/id-Software/Quake-III-Arena/blob/master/code/cgame/cg_draw.c).

## Scoreboard

Press **Home** in the browser or **F11** in the desktop game to toggle the
multiplayer scoreboard. `Show Scoreboard` is available in the keyboard controls
menu for remapping. On desktop, an existing custom F11 binding is preserved.
When upgrading an older desktop configuration, an unbound F7 can be used
instead. F7 normally selects chase view. If both keys are occupied, choose a
binding in the controls menu.

The player grid at the top of the screen is hidden by default. Enter
`r_playerfrags 1` in the console to show it or `r_playerfrags 0` to hide it.

The scoreboard shows each player's country flag, name, score, round-trip
ping to the server in milliseconds, and whole minutes connected to the server.
The server refreshes this information once per second. Connection time continues
across map changes and resets when a player reconnects. The local player on a
listen server has zero network latency.

Empty multiplayer names receive the first available name from `Caleb00` through
`Caleb99`. The server checks names case-insensitively, including players still
joining, and reuses the lowest available number after a player leaves. This also
applies to the local player on a listen server. Nonempty names are unchanged.

In team games, players are ordered by score within their team, and your row is
highlighted. The scoreboard groups players below blue and red team headers and
gives joining players a neutral section. When space is limited, a compact
layout uses `B`, `R`, and `J` in a team column to keep all 16 rows visible.

Country flags use an offline IPv4/IPv6 country database bundled with the game; no
external lookup service or server configuration is needed. The data describes
the IP network's registration country, which can differ from the player's
physical location, particularly with VPNs, proxies and international ISPs.
Private, loopback and unknown addresses receive a neutral flag. Only the
country code is sent to clients or included in packet demos, not the IP address.
The country data is CC0 and the flag artwork is MIT licensed; source details
and regeneration instructions are in
[`source/blood/data/netcountry/`](../source/blood/data/netcountry/README.md).

## Demos

Choose **Play Demo** below **Multiplayer** on Blood's title screen. **Open**
browses for original or NBlood `.dem` files and packet demos (`.nbpk` or
`.nbpd`). Click the timeline to seek. The player displays elapsed and
remaining time and has rewind, Play/Pause, single-tick stepping, and speed
presets from 0.25× to 3×.

The camera starts in first person. Use **Demo Cam**, **3rd Person**, and
**1st Person** to cycle through the demo's usual camera, chase view, and
first person. Use **Hide UI** or Escape to hide the controls, and Escape
to show them again. In multiplayer packet demos, press your **See Co-op View**
key to cycle through the recorded players. While the controls are hidden,
press your scoreboard key in the browser or **F11** on desktop to toggle the
scoreboard. **Close** returns to the title menu. Title music is muted while the
player is open.

Use Tab or the arrow keys to navigate, and Enter to activate a control.
Left and Right seek one second when the timeline is focused. Space toggles
playback, Home and End go to the beginning and end, and comma and period
step backward and forward one tick.

**Demo Autorecording** in **Player Setup** defaults to **On**. Clients and listen
hosts begin recording when at least two humans are in the game and finish when
the local player disconnects or stops hosting. The files are named
`auto-YYYYMMDD-HHMMSS-NNN.nbpk`. Use `demo_autorecord off` to disable future
automatic recordings. The game saves this setting in its cvars config file.

Add `-recordserverdemos` to a `-dedicated` launch to save one `.nbpk` file for
all players. Recording begins when at least two players are in the match,
including at least one human. It ends when the last human leaves or the total
drops below two players. Each recording opens a new
`auto-YYYYMMDD-HHMMSS-NNN.nbpk` file in the server's working directory.
Only public chat is saved in these shared demos.

Start a manual recording while alone in a live game, or with autorecording off.
The game adds `.nbpk` unless the path already ends in `.nbpk` or `.nbpd`.

```text
net_record match
net_stoprecord
```

After disconnecting, use the full filename for console playback.

```text
net_playback match.nbpk
```

A manual dedicated-server recording needs an active player to set its initial
viewpoint. It chooses another viewpoint if that player leaves and keeps the file
open across periods with no players. A listen server starts with its local
player's viewpoint.

Packet demos begin with the current map/session information and a complete
snapshot, so recording can start midway through a match. When it saves space,
the recorder stores changes against the previous recorded snapshot. Each map
or viewpoint bootstrap starts a fresh baseline. While snapshots are arriving,
the recorder writes an indexed full snapshot about every five seconds. Seeking
loads the nearest checkpoint at or before the target when that saves replaying
earlier packets. The recorder applies Deflate to blocks of snapshot records,
presentation events and timing. Earlier packet demos
require a build that supports their format. Retransmissions and duplicate
datagrams are not recorded multiple times. Playback presents the recorded
authoritative state, including hot joins, disconnects and map transitions.

Scoreboard updates are also recorded, so playback shows the original names,
scores, pings, connection times and country flags.

Downloaded maps remain in the cache for offline packet-demo playback. Map bytes
are not embedded in the demo: moving a recording to another machine also
requires its maps, or that machine must first join a server to download them.
An unavailable map stops playback with an error instead of trying to download
from an offline server.

The legacy `-record` input recorder and existing demo playback/validation remain
available for offline sessions. Legacy demos have a fixed roster in their
header and cannot describe hot joins; live sessions use packet demos. Original
Blood 1.21 validation demos still exercise the original simulation and RNG
sequence. A packet demo is a recording of observed authoritative state, so it
serves a different purpose from deterministic input-demo validation.

## Protocol and verification

Wire fields use explicit little-endian encodings and bounded lengths, rather
than native C++ structure layouts or pointers. Snapshots encode client-visible
world, collision, player and HUD state, with versioned LZ4 full/delta envelopes.
A delta identifies the exact acknowledged baseline; a missing baseline causes
full-state recovery. Map generations separate sessions across level changes,
and sprite generations prevent interpolation or sounds attaching to a reused
sprite slot. Server AI pointers and event queues remain server-private.

The current wire protocol is version 11. Live sessions require the same
protocol and the current join handshake. Scoreboard metadata is independent of
the deterministic game state.

Relevant code is in `source/blood/src/network.cpp`, `netprotocol.h`,
`netsnapshot*.cpp`, `netpredict.cpp`, `netevents.cpp`, `netdemo.cpp` and
`netlag.cpp`. Scoreboard metadata and country lookup use `netscoreboard.h` and
`netcountry.cpp`. Asset checks and reports use `netcontent*.cpp` and `netassets.h`.
The GNU build and Windows project include these files.

Protocol and real-socket tests are under `tests/network/`. The integration
runner starts real game processes and exercises delayed joins, movement,
impairment, disconnect/rejoin, map changes and packet recording/playback.
Legacy fidelity is checked separately with `tests/demo-validation/run.py`.
