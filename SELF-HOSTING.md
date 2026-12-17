# Self-hosting rVclient

The whole path, from nothing to players in a match on your own servers. Each step points to the part of the
repository that has the details.

## Quick install (one machine)

Backend, game servers, firewall and start-at-boot in one go. It asks for your game folder and your community's name;
everything else is set up for you, with as many game servers as the machine's memory holds.

**Windows:** download this repository (Code > Download ZIP), unpack it and double-click **`Install-SelfHost.bat`**.

**Linux** (Ubuntu, Debian, Fedora; your game copy already on the machine):

```
curl -fsSL https://raw.githubusercontent.com/techwhipped/rvclient-selfhost/main/setup/install-linux.sh -o install.sh
sudo sh install.sh --game /path/to/Rumbleverse
```

At the end it shows your admin page and the invite link for your players. Open the ports it lists in your router or
your provider's firewall. Run it again any time to update; your data and settings stay. The rest of this guide is the
same thing step by step, for a backend and game servers on different machines or your own backend.

| Step | What | Details |
|---|---|---|
| 0 | What you need | [below](#0-what-you-need) |
| 1 | Your backend (`backend/` as it is, or your own) | [below](#1-your-backend), [`BACKEND-AGENT-GUIDE.md`](BACKEND-AGENT-GUIDE.md), [`conformance/`](conformance/README.md) |
| 2 | Your game servers (Windows or Linux) | [below](#2-your-game-servers), [`server-kit/README.md`](server-kit/README.md), [`box-agent/README.md`](box-agent/README.md) |
| 3 | Your players' launcher | [below](#3-your-players-launcher), [`launcher/README.md`](launcher/README.md) |
| 4 | Test | [below](#4-test) |
| 5 | Running it for real | [below](#5-running-it-for-real) |
| - | Building the native parts yourself (Client.dll, Server.dll, RVLoader) | [`BUILDING.md`](BUILDING.md) |

## 0. What you need

- Your own copy of Rumbleverse (each player and each game server needs the game files).
- A machine for the backend with Node.js 20 or newer (Windows, Linux or macOS), reachable by your players.
- A Windows or Linux machine for game servers: about 2 GB of memory per server on Windows, 2.7 GB on Linux, plus
  15 GB of disk for a copy of the game.
- To build your **own** backend instead: an AI coding agent (Claude Code, Codex, ...) or time.

## 1. Your backend

**Run the reference backend** (`backend/`, no packages to install):

```
node backend/server.mjs                     # data in backend/data
node backend/server.mjs --data D:\rvdata    # or anywhere you like
```

**On a Linux server**, run it as a service instead (Node.js 20 or newer; starts at boot, comes back after a crash):

```
curl -fsSL https://deb.nodesource.com/setup_24.x | sudo -E bash - && sudo apt install -y nodejs git   # Ubuntu / Debian
git clone <this repository> rvclient-selfhost && cd rvclient-selfhost
sudo sh backend/linux/install.sh            # run it again after a git pull to update; your data is kept
```

Its data is in `/opt/rvbackend/data`. The panel answers only on the server itself, so open it from your PC with
`ssh -L 7790:127.0.0.1:7790 you@your-server`, then `http://127.0.0.1:7790`. Open TCP 9977 and 7778 in your firewall.

The first start creates `<data>/settings.json` (ports, admin key, your servers) and `players.json`. It listens on:

| Port | What |
|---|---|
| 9977 (TCP) | game API, game servers and box agents (`gamePort`) |
| 7778 (TCP) | launcher service, WebSocket (`launcherPort`) |
| 7790 (TCP, this PC only) | admin panel: open `http://127.0.0.1:7790` (`adminPort`) |

The first time you open the admin panel it asks you to **create your admin account**: a username and password of your
own. You sign in with them from then on.

In the admin panel:

- **Settings:** your community's name, *Address your game servers use* (for example `http://192.168.1.20:9977`) and
  *Invite players* (the invite link and address for your players).
- **Hosts:** the machines your game servers run on. See step 2.
- **Servers:** your game servers, their settings (bots, warm spare, ...).
- **Matchmaking:** which modes are on, **Add server** for each mode, and custom matches (private, with a 6-digit code).
  A mode switched off stops its servers once nobody is playing.
- **Players, News:** accounts, blocks and renames; the news your players see in the launcher.
- **In-game news:** the notices in the game's main menu (carousel and pop-ups): your own titles, messages, pictures,
  dates and order, how fast the carousel turns and how often pop-ups show. Players see a change at their next game start;
  **Back to the original** restores the game's notices.

The same from a terminal: `node backend/manage.mjs status`, `servers ...`, `players ...`, `news ...` (the full list is at the top of `backend/manage.mjs`).

The game's menus work out of the box: the backend ships the menu data in `backend/defaults/` - `title-storage/` (the
mode tiles, notices, challenges and battle pass data the game downloads), `player-data.json` (a new player's starting
documents) and `entitlements.json` (every cosmetic unlocked). To change any of it, put your own copy in the data folder:
a file in `<data>/title-storage/` replaces the built-in one with the same name, `player-data-defaults.json` replaces
starting documents per type, and an `entitlements` list in `settings.json` replaces the built-in one. No game files
(paks, executables, art) are shipped - those come from your own game copy.

**Or build your own backend.** Open this repository in your agent and give it
[`BACKEND-AGENT-GUIDE.md`](BACKEND-AGENT-GUIDE.md). It works through milestones A-D and runs the
[conformance kit](conformance/README.md) after each one until everything passes:

```
node conformance/run.mjs --game http://127.0.0.1:9977 --launcher ws://127.0.0.1:7778 --milestone D \
    --server-ip 127.0.0.1 --server-port 7777 --secret <that server's secret> --config battleroyale-solo
```

## 2. Your game servers

Game servers run on **Windows** or **Linux**, on the backend's PC or any other machine, with the server kit
(`rvclient-selfhost-server-<version>.zip` from [Releases](../../releases), built from `server-kit/`). The full guide
is [`server-kit/README.md`](server-kit/README.md); in short:

1. **Admin panel:** **Hosts > Add a host**, name the machine, and keep the window open: it shows the Linux command and
   what the Windows setup asks for. (Game servers on another machine than the backend? Check the address under
   *Settings > Backend address for game servers* first.)
2. **On that machine**, unpack the kit, then:
   - **Linux:** install Docker (`sudo apt install docker.io unzip`) and run the command the panel showed
     (`sudo sh linux/install.sh --game ... --backend ... --box ... --key ...`, [details](server-kit/README.md#linux)). It
     copies your game into `/opt/rvserver` and runs the servers under Wine in a container named `rvserver`.
   - **Windows:** run `windows\Setup-Server.bat` ([details](server-kit/README.md#windows)).
3. **Admin panel:** the host shows **Connected**. On **Matchmaking**, press **Add server** next to each mode you want.
   Its address, port and settings are filled in, and it starts by itself in a minute or two. Not enough memory? The panel
   says so, with what to do.

No mod pak is needed on the servers: the supervisor writes the few engine settings a server needs into its own config
folder before it starts. Open UDP 7777-7999 in your firewall and router.

Your own backend: section 6 of [`BACKEND-AGENT-GUIDE.md`](BACKEND-AGENT-GUIDE.md) has the game-server contract.

## 3. Your players' launcher

**rVclient Self-Host** (`launcher/`, [details](launcher/README.md)). Download `rVclient-SelfHost-windows-x64.zip` or
`rVclient-SelfHost-linux-x64.tar.gz` from [Releases](../../releases) and give it to your players with your invite
link: the admin panel shows it under **Settings > Invite players** (`rvclient-selfhost://connect/<address>`).

- On first start it finds a community running on the same PC by itself; otherwise the player types your address or
  opens your invite link. It looks the community up at `<address>/selfhost.json` (the reference backend serves it; your
  own backend must too, see [`BACKEND-AGENT-GUIDE.md`](BACKEND-AGENT-GUIDE.md) section 6b).
- It is a separate app from the official launcher: its own settings and sign-ins. It never connects to the official
  service and sends your backend no machine name or PC id.
- Players who also use the official launcher keep one game folder: the Self-Host launcher puts its own Client.dll in
  place before the game starts and puts the previous one back when the game closes
  ([how](launcher/README.md#your-game-folder)).
- Linux / macOS players install the game with the regular rVclient setup first, then run the Self-Host launcher.
- It is not code-signed: Windows SmartScreen asks once (More info > Run anyway).

**Your own build:** `dotnet publish launcher -c Release -r win-x64 --self-contained` (or `linux-x64`, `osx-arm64`),
with the game files in `launcher/bundled/` ([details](launcher/README.md#build)). Sign it with your own certificate.

## 4. Test

1. The [conformance kit](conformance/README.md) passes milestones A-D against your backend.
2. The admin panel shows your servers **online** (their heartbeats arrive) and your host **Connected**.
3. A player signs in with the launcher and reaches the main menu.
4. Two players make a party and queue together into your server.

If something is off: [server-kit/README.md, Problems](server-kit/README.md#problems), the backend's console output,
and the launcher's log (`%LOCALAPPDATA%\rVclient-SelfHost`).

## 5. Running it for real

The admin panel signs you in with the **username and password** you created on its first visit. It only answers on
the backend's own machine (`127.0.0.1`); to use it from another PC, tunnel the port (for example
`ssh -L 7790:127.0.0.1:7790 you@your-server`). Passwords are stored only as a salted hash (`<data>/admin-login.json`),
and five wrong passwords in a row slow further tries down.

- **Forgot the password:** run `node backend/manage.mjs admin reset-login` on that machine, then open the panel to
  create the account again.
- **The admin key** (`adminKey` in `settings.json`) still works: `manage.mjs` uses it, and the sign-in page has
  "use the admin key". Treat it like a password.

- Put the game API and launcher service behind TLS (a reverse proxy), then set `publicGameUrl` / `publicLauncherUrl`
  and `trustProxy: true` in `settings.json`.
- Keep `settings.json` (server secrets, box keys, admin key) and `admin-login.json` out of git, and back up the data folder.
- Add your own rate limits and moderation; see [`NOT-INCLUDED.md`](NOT-INCLUDED.md) for what this repository leaves
  to you.

### Console access (the in-game debug console)

The game's debug console (`~`) and its admin / debug commands (spawn items, health, teleport, restart a match...) are for
your community's hosts only. On the admin page: **Players > a player > Give console access**. It works at once: their
console opens within a few seconds, without restarting the game. **Remove console access** closes it within seconds,
and your game servers drop that player's admin commands within 10 seconds. Everyone else's are always dropped by the
servers, whatever their game does. Give it only to yourself and people you trust.

### Voice and text chat

Both run over [ODIN](https://www.4players.io/odin/) by 4Players and need your own **access key**: create a free project
in the [4Players ODIN console](https://app.4players.io), copy its access key, and paste it on the admin page under
**Settings > Community > Voice and text chat**. Players' launchers get it when they sign in, so voice and the chat box
work for everyone from their next game start. Without a key, players see no chat box or voice controls at all.

## 6. Friends can't connect (Tailscale, VPS, home network)

Two things now happen by themselves:

- **The game goes where the launcher went.** If your address is a name (a Tailscale MagicDNS name, a dynamic-DNS name, your
  domain), the launcher passes the IPv4 address it reached your community on to the game. A game that can't look the
  name up itself, or gets a different answer (an old router cache, a DNS filter, Wine), still connects. The certificate
  check is unchanged. The game log says `host override from the launcher: <name> = <address>`.
- **Each player joins your servers on their own network's address.** The backend sees where a player comes from and
  gives them the host's address on that same network:

  | The player is on | They join on |
  |---|---|
  | The internet | The server's address in the panel (as before) |
  | Your tailnet (100.64.0.0/10) | The host's Tailscale address |
  | Your home network (same /24) | The host's LAN address: no router "NAT loopback" needed |
  | Hamachi (25.x) / Radmin VPN (26.x) | The host's address on that VPN |
  | The PC that runs the backend and the servers | 127.0.0.1 |

  This works for servers added on a **connected host** (Hosts page), because the host reports its addresses. The
  backend log says `player joins on the host address of their own network` the first time it happens for a player.
  Behind a reverse proxy, set `trustProxy: true`, or every player looks like they come from the proxy.

If it still fails:

- **Tailscale:** you and your friends need to be in the same tailnet (or share the machine with them). Invite them with
  your Tailscale address, for example `100.x.y.z:9977`. Nothing needs forwarding in your router for tailnet players, but
  Windows Firewall must allow UDP 7777-7999 for the Tailscale network (it may count as a *Public* network).
- **VPS:** open UDP 7777-7999 (and your backend's TCP ports) in the provider's firewall **and** on the machine (`ufw`).
  The server's address in the panel should be the VPS's public address (it is filled in by itself when the host
  connects from it).
- **Home PC with friends on the internet:** forward UDP 7777-7999 and the backend's TCP ports to the PC, and use your
  public address (the setup shows it) in the invite.
- **Still stuck:** the player's game log (`%LOCALAPPDATA%\Rumbleverse\Saved\Logs`) shows which address and port the
  game tried; the backend's console shows whether the player signed in at all.
