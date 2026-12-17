# rVclient (self-host edition)

![C++](https://img.shields.io/badge/C%2B%2B-Client.dll_/_Server.dll-00599C?logo=cplusplus&logoColor=white) ![JavaScript](https://img.shields.io/badge/JavaScript-Node.js_backend-339933?logo=nodedotjs&logoColor=white) ![C#](https://img.shields.io/badge/C%23-.NET_8_launcher-512BD4?logo=dotnet&logoColor=white) ![PowerShell](https://img.shields.io/badge/PowerShell-Windows_setup-5391FE?logo=powershell&logoColor=white) ![Shell](https://img.shields.io/badge/Shell-Linux_setup-4EAA25?logo=gnubash&logoColor=white)
![UI](https://img.shields.io/badge/UI-Avalonia-8B44AC?logo=avaloniaui&logoColor=white) ![Launcher](https://img.shields.io/badge/Launcher-Windows_%7C_Linux_%7C_macOS-0078D6?logo=windows&logoColor=white) ![Game servers](https://img.shields.io/badge/Game_servers-Windows_%7C_Linux_%2B_Wine-2496ED?logo=docker&logoColor=white) [![Release](https://img.shields.io/github/v/release/techwhipped/rvclient-selfhost?logo=github&logoColor=white)](https://github.com/techwhipped/rvclient-selfhost/releases/latest) [![License](https://img.shields.io/github/license/techwhipped/rvclient-selfhost)](LICENSE)

rVclient brings Rumbleverse back to life. This repository holds everything you need to run your **own** Rumbleverse
community: a backend you can run as it is (or build your own with an AI coding agent and the guide here), the players'
launcher, the game-client mod (`Client.dll`), the dedicated-server mod (`Server.dll`), the loader that starts them,
and setups for game servers on Windows and Linux. It never connects to the official rVclient service.

> **Status: early release.** Everything listed below works and has been played on Windows and Linux servers, but it is
> new: expect rough edges, and please report them under Issues.

## What's here

| Path | What it is | Read |
|---|---|---|
| [`backend/`](backend/) | A reference backend you can run as it is: accounts, friends, parties, matchmaking, your server list, and custom matches, and an admin panel for all of it. | [Self-hosting, step 1](SELF-HOSTING.md#1-your-backend) |
| [`BACKEND-AGENT-GUIDE.md`](BACKEND-AGENT-GUIDE.md) | Everything a backend must answer so the game, launcher and game servers work with it, in milestones A-D. For building your **own** backend with an AI coding agent (Claude Code, Codex, ...) or by hand. | the guide itself |
| [`conformance/`](conformance/) | Plays the game client, the launcher and a game server against a backend and tells you, in plain words, what doesn't match. Run it after every milestone. | [conformance/README.md](conformance/README.md) |
| [`launcher/`](launcher/) | **rVclient Self-Host**: the players' launcher (Windows, Linux, macOS). Sign up, friends, server list, custom matches, news, voice switch, Play. Finds your backend from an invite link or on this PC. | [launcher/README.md](launcher/README.md) |
| [`setup/`](setup/), `Install-SelfHost.bat` | **Auto installers** for Windows and Linux: everything on one machine in one go. | [Quick install](SELF-HOSTING.md#quick-install-one-machine) |
| [`server-kit/`](server-kit/) | Game servers on **Windows** (`Setup-Server.bat`) or **Linux** (`install.sh`, Docker/Podman + Wine), the supervisor that keeps them running, and `build-kit.mjs` that packs the kit. | [server-kit/README.md](server-kit/README.md) |
| [`box-agent/`](box-agent/) | Runs next to your game servers so the admin panel can start, stop and restart them and send them new settings. Included in the server kit. | [box-agent/README.md](box-agent/README.md) |
| [`RVGameClient/`](RVGameClient/) | `Client.dll` source: the game-side mod (menus, parties, servers tab, voice and text chat, weather, fixes). | [BUILDING.md](BUILDING.md) |
| [`RVServer/`](RVServer/) | `Server.dll` source: the dedicated-server mod (modes, bots, rings, match results). | [BUILDING.md](BUILDING.md), [bots](RVServer/SWEATYBOTS.md) |
| [`RVLoader/`](RVLoader/) | RVLoader (`dxgi.dll`): loads `Client.dll` / `Server.dll` into the game, with example `cnfg` (players) and `DList.ini` (servers). | [BUILDING.md](BUILDING.md) |
| [`RVTextChat/`](RVTextChat/), [`RVUpdateHelper/`](RVUpdateHelper/) | Text chat window, file updater. | [BUILDING.md](BUILDING.md) |
| [Releases](../../releases) | `rvclient-selfhost-server-*.zip`: the ready-built server kit (Server.dll, RVLoader, setups for both systems). `rVclient-SelfHost-*`: the ready-built launcher for players. `rvclient-selfhost-sdk-*.zip`: the game SDK, only for compiling (`tools/get-sdk` fetches it). | [server kit](server-kit/README.md), [launcher](launcher/README.md), [building](BUILDING.md) |
| [`tools/`](tools/) | `get-sdk.ps1` / `get-sdk.sh`: download the ready-to-build game SDK for compiling Client.dll / Server.dll. | [BUILDING.md](BUILDING.md#the-game-sdk) |
| [`AGENTS.md`](AGENTS.md) | Step-by-step instructions for an AI agent (Claude Code, Codex, ...) to set everything up for you. | the file itself |
| [`SELF-HOSTING.md`](SELF-HOSTING.md) | The whole path, end to end. | start here |
| [`NOT-INCLUDED.md`](NOT-INCLUDED.md) | What isn't in this repository and why. | |
| [`CREDITS.md`](CREDITS.md) | Everyone who made this possible, and the projects it is built with. | |

## How it fits together

```
  players' PCs                                    your machines
 ┌──────────────────────────────┐               ┌──────────────────────────────────────┐
 │ rVclient Self-Host launcher  │── WebSocket ─▶│  Backend: backend/ as it is, or your │
 │ (finds you by invite link)   │   (launcher   │  own (BACKEND-AGENT-GUIDE.md)        │
 │ Rumbleverse + Client.dll     │── HTTP +  ───▶│   - game API (HTTP + Socket.IO)      │
 │                              │   Socket.IO   │   - launcher service (WebSocket)     │
 └───────────────┬──────────────┘               │   - your game servers + admin panel  │
                 │ UDP (game)                   └───────────────▲──────────────────────┘
                 ▼                                              │ heartbeats, match results,
        ┌──────────────────────────────────┐                    │ box agent
        │ Game servers (Windows or Linux): │────────────────────┘
        │ your game copy + the server kit  │
        └──────────────────────────────────┘
```

## Getting started

### 1. Host a community (one machine)

The auto installer sets up the backend, game servers, firewall and start-at-boot, and asks only for your game folder
and your community's name. It adds as many game servers as the machine's memory holds (about 2.7 GB each).

- **Windows:** download this repository (Code > Download ZIP), unpack it and double-click **`Install-SelfHost.bat`**.
- **Linux** (Ubuntu, Debian, Fedora - a VPS works too):
  ```
  curl -fsSL https://raw.githubusercontent.com/techwhipped/rvclient-selfhost/main/setup/install-linux.sh -o install.sh
  sudo sh install.sh --game /path/to/Rumbleverse
  ```

At the end it shows your **admin page**, your **invite link** and the ports to open. Run it again any time to update:
your data, accounts and settings stay. More: [Quick install](SELF-HOSTING.md#quick-install-one-machine).

### 2. After installing

- **Admin page:** `http://127.0.0.1:7790` on that machine (from another PC: `ssh -L 7790:127.0.0.1:7790 you@server`).
  The first visit creates your admin login.
- **Invite players:** they install the **rVclient Self-Host** launcher ([Releases](../../releases)) and open your invite
  link, or type your address (for example `203.0.113.10:9977`).
- **Ports:** TCP 9977 and 7778 (backend) and UDP 7777-7999 (game servers), in your router or your provider's firewall.
  Friends on Tailscale, your home network or Hamachi / Radmin VPN are sent to the right address by themselves:
  [Friends can't connect](SELF-HOSTING.md#6-friends-cant-connect-tailscale-vps-home-network).
- **Voice and text chat:** paste your free ODIN access key on the admin page (Settings > Community).
  [How](SELF-HOSTING.md#voice-and-text-chat).
- **Console access (debug console + admin commands):** admin page, Players > a player > Give console access. Live,
  for you and people you trust only. [How](SELF-HOSTING.md#console-access-the-in-game-debug-console).

### 3. Let an AI agent set it up for you

Give your coding agent (Claude Code, Codex, ...) this repository and say: *"Set up an rVclient self-host community on
this machine by following AGENTS.md."* [`AGENTS.md`](AGENTS.md) tells it every step, what to ask you, and how to check
each one - including building from source with the game SDK if you want that.

### 4. Build it yourself (optional)

Only needed if you change the code. Get the game SDK with one command (`tools\get-sdk.ps1` on Windows,
`sh tools/get-sdk.sh` on Linux), then follow [`BUILDING.md`](BUILDING.md). To run your **own** backend instead of
`backend/`, have your agent build it with [`BACKEND-AGENT-GUIDE.md`](BACKEND-AGENT-GUIDE.md) and check it with
[`conformance/`](conformance/README.md).

You need your **own copy of the game**. No game files (executables, paks, art) are in this repository
or in any release, and nothing you build from it may include them.

## Honest limits

- The official rVclient backend stays private. `backend/` is a separate, simpler backend written for this repository;
  the guide tells you what any backend must answer, not how ours is built.
- Everything here can be examined like any program. Treat your backend as public facing: add your own account checks,
  rate limits and anti-abuse.
- Official rVclient launchers only connect to the official service. Your players use rVclient Self-Host, which never
  connects to it.

## Contributing

Anyone can open an issue or pull request, and anyone's pull request can be merged: it needs signed commits that show
**Verified** and are all by the person who opened it, passing checks and the owner's review. Nothing is merged automatically. See
[CONTRIBUTING.md](CONTRIBUTING.md). Using, building and self-hosting the project need none of this.

## License and credits

GPL-3.0 (see [`LICENSE`](LICENSE)). If you run a community with this, credit rVclient and keep your changes to this
code open under the same license.

Everyone who made this possible, and the projects it is built with, are in [`CREDITS.md`](CREDITS.md). Keep that file
when you fork, and add your own names to it.

Security problems: see [`SECURITY.md`](SECURITY.md). Behaviour: [`CODE_OF_CONDUCT.md`](CODE_OF_CONDUCT.md).
