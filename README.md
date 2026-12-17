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
| [`SELF-HOSTING.md`](SELF-HOSTING.md) | The whole path in detail, incl. backend and game servers on different machines. | after the [Setup guide](#setup-guide) below |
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

## Setup guide

### What you need

| To... | You need |
|---|---|
| **Host a community** | Your **own copy of Rumbleverse**. A Windows 10/11 PC, or a Linux machine / VPS (Ubuntu, Debian, Fedora) with `sudo`. About **2.7 GB of memory per game server** (8 GB = 2 servers). Ports: **TCP 9977 and 7778**, **UDP 7777-7999**. |
| **Play** | Your own copy of Rumbleverse and the **rVclient Self-Host** launcher ([Releases](../../releases)) on Windows or Linux. |
| **Build from source** (optional) | Windows 10/11 with **Visual Studio 2022** or its Build Tools (*Desktop development with C++*), **.NET 8 SDK** (launcher), **Node.js 24** (backend, tests), **Git**. The game SDK and two libraries, all explained below. |

No game files (executables, paks, art) are in this repository or in any release, and nothing you build from it may
include them.

### 1. Host a community (one machine, auto installer)

The installer sets up the backend, the game servers, start-at-boot and (on Windows) the firewall. It asks only for
your game folder and your community's name, and adds as many game servers as the machine's memory holds.

**Windows:** download this repository (**Code > Download ZIP**), unpack it and double-click **`Install-SelfHost.bat`**.

**Linux** (your game copy already on the machine):

```sh
curl -fsSL https://raw.githubusercontent.com/techwhipped/rvclient-selfhost/main/setup/install-linux.sh -o install.sh
sudo sh install.sh --game /path/to/Rumbleverse --name "My Community"
```

At the end it prints your **admin page**, your **invite link** and the **ports to open**. Backend and game servers on
different machines, or step by step by hand: [`SELF-HOSTING.md`](SELF-HOSTING.md).

### 2. Finish the setup

- **Admin page:** `http://127.0.0.1:7790` on that machine. From another PC, tunnel it:
  `ssh -L 7790:127.0.0.1:7790 you@your-server`, then open the same address. The first visit creates your admin login.
- **Ports:** open **TCP 9977, TCP 7778 and UDP 7777-7999** in your router (home) or your provider's firewall (VPS).
  Friends on **Tailscale**, your **home network** or **Hamachi / Radmin VPN** need no router change: they are sent to
  your address on their own network by themselves. Trouble:
  [Friends can't connect](SELF-HOSTING.md#6-friends-cant-connect-tailscale-vps-home-network).
- **Voice and text chat** (optional): create a free project in the [4Players ODIN console](https://app.4players.io),
  copy its **access key** and paste it on the admin page: **Settings > Community > Voice and text chat**. Every
  player's launcher picks it up. Without a key, players see no chat box or voice controls.
- **Console access** (optional): **Players > a player > Give console access** gives the in-game debug console (`~`)
  and admin commands (spawn items, health, teleport, restart a match). It works within seconds; **Remove console
  access** takes it away just as fast. Give it only to yourself and people you trust.
- **Updating later:** run the installer again. It updates the backend and the server kit and keeps your data,
  accounts and settings.

### 3. Your players

1. They download the **rVclient Self-Host** launcher from [Releases](../../releases) (`rVclient-SelfHost-windows-x64.zip`
   or `rVclient-SelfHost-linux-x64.tar.gz`), unpack it and start `rVclient-SelfHost`.
2. They open your **invite link** (admin page > Settings > Invite players), or type your address, for example
   `203.0.113.10:9977`.
3. They pick a name, point the launcher at their Rumbleverse folder and press **Play**.

The launcher puts the self-host `Client.dll` into their game when they play and puts the previous one back when the
game closes, so the same game folder still works with other launchers. Linux players install the game with the
regular rVclient setup first. Windows may ask once (SmartScreen: *More info > Run anyway*): the launcher isn't
code-signed.

### 4. Build from source (optional)

Only needed if you change `Client.dll`, `Server.dll` or the launcher. Building the native parts needs Windows; on
Linux you can still get the SDK and edit the code.

1. **Get the code:** `git clone https://github.com/techwhipped/rvclient-selfhost.git` and open the folder.
2. **Get the game SDK** (headers generated from the game; no CheatGear needed, the download is checked against
   `tools/sdk.sha256`):
   ```powershell
   powershell -ExecutionPolicy Bypass -File tools\get-sdk.ps1     # Windows
   sh tools/get-sdk.sh                                           # Linux (needs curl and unzip)
   ```
   It fills `RVServer/SDK/` and `RVGameClient/SDK/`. To generate it yourself instead:
   [BUILDING.md, The game SDK](BUILDING.md#the-game-sdk).
3. **Get two libraries** (never commit them):
   - **MinHook 1.3.3** ([releases](https://github.com/TsudaKageyu/minhook/releases), the *lib* download): copy
     `libMinHook-x64-v141-mt.lib` into `RVServer/bin/` **and** `RVGameClient/bin/`.
   - **ODIN SDK** for voice ([4players.io/odin](https://www.4players.io/odin/), the native C SDK for Windows x64):
     copy `odin.lib` and `odin_crypto.lib` into `RVGameClient/odin_sdk/`.
4. **Build** from a *Developer PowerShell for VS 2022* in the repository folder:
   ```powershell
   msbuild RVServer\Rumbleverse.vcxproj          /p:Configuration=Release /p:Platform=x64 /m   # RVServer\x64\Release\Server.dll
   msbuild RVGameClient\RVGameClientPatch.vcxproj /p:Configuration=Release /p:Platform=x64 /m   # RVGameClient\x64\Patch\Client.dll
   msbuild RVLoader\RVLoader.vcxproj             /p:Configuration=Release /p:Platform=x64 /m   # RVLoader\bin\dxgi.dll
   ```
   A build that stops with *"The game SDK is missing"* means step 2 wasn't run.
5. **Use what you built:**
   - **Game servers:** pack a server kit with your `Server.dll` and install it (Windows `windows\Setup-Server.bat`, Linux
     `sudo sh install.sh --kit <your kit zip> ...`):
     ```sh
     node server-kit/build-kit.mjs --version 1.0-mine --server-dll RVServer/x64/Release/Server.dll --dxgi RVLoader/bin/dxgi.dll
     ```
   - **Players:** put your `Client.dll` and `dxgi.dll` into `launcher/bundled/` (with `cnfg` from `RVLoader/` and the
     ODIN runtime `odin.dll` + `odin_crypto.dll` - or copy the `bundled` folder of a launcher release and replace
     `Client.dll`), then build the launcher:
     ```sh
     dotnet publish launcher -c Release -r win-x64 --self-contained     # or linux-x64
     ```
   - **Backend:** no build step - `node backend/server.mjs`. Test with `node --test backend/test/*.test.mjs`.

More detail for every step: [`BUILDING.md`](BUILDING.md), [`launcher/README.md`](launcher/README.md),
[`server-kit/README.md`](server-kit/README.md).

### 5. Your own backend (advanced)

`backend/` works as it is. To write your own, have your coding agent follow
[`BACKEND-AGENT-GUIDE.md`](BACKEND-AGENT-GUIDE.md) milestone by milestone and check each one with
[`conformance/`](conformance/README.md).

### Let an AI agent do it

Give your coding agent (Claude Code, Codex, ...) this repository and say: *"Set up an rVclient self-host community on
this machine by following AGENTS.md."* [`AGENTS.md`](AGENTS.md) tells it every step above, what to ask you, how to
check each step, and the rules it must keep (never download game files, never commit keys or the SDK).

### Troubleshooting

| Problem | Fix |
|---|---|
| Friends can't join / black screen after Play | Ports closed, or the wrong address: [Friends can't connect](SELF-HOSTING.md#6-friends-cant-connect-tailscale-vps-home-network). |
| No chat box or voice in game | No ODIN key yet: admin page > Settings > Community > Voice and text chat. |
| `~` does nothing | Console access is off for that player: admin page > Players > Give console access. |
| Build error *"Cannot open include file 'SDK/...'"* or *"The game SDK is missing"* | Run `tools\get-sdk.ps1` (or `sh tools/get-sdk.sh`). |
| Build error about `libMinHook` or `odin.lib` | Step 4.3: the two libraries. |
| A server isn't added: *"no memory left"* | Each game server needs about 2.7 GB; turn a mode off or use a bigger machine. |
| Something else | The admin page's overview, `journalctl -u rvbackend -f` / `docker logs -f rvserver` (Linux), the launcher's log (`%LOCALAPPDATA%\rVclient-SelfHost`), then open an issue. |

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
