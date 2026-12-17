# Instructions for AI agents

You are helping someone run their own Rumbleverse community with this repository. Work through the parts below that
match what they want, **check each step before going on**, and tell them in plain words what you did and what is left
for them. [`README.md`](README.md) says what is where; [`SELF-HOSTING.md`](SELF-HOSTING.md) is the full human guide.

## Rules (always)

1. **Never download, copy from the internet, commit or package game files** (executables, paks, art). The user must
   point you at **their own** game folder. If they have none, stop and tell them.
2. **Never commit secrets** (`settings.json`, `admin-login.json`, box keys, server secrets, the ODIN key). Generate
   fresh ones for the user; show them where they are kept instead of printing them in full.
3. **Ask before changing the system** (installing packages, services, firewall rules, opening router ports). The
   installers do these things; say so before you run one.
4. Nothing here may connect to the official rVclient service, and nothing may report players or their PCs anywhere but
   the user's own backend. Don't add code that does.
5. **Never commit the game SDK** (`RVServer/SDK/`, `RVGameClient/SDK/` are in `.gitignore`).
6. Don't edit the conformance kit or the tests to make them pass. Fix the code.

## 0. Ask first

- What do they want? **(a)** host a community (most people), **(b)** also build `Client.dll` / `Server.dll` from
  source, **(c)** write their own backend.
- Which machine: Windows or Linux? Same machine for backend and game servers? Home PC or a VPS?
- The path to **their own** Rumbleverse folder (it contains `RumbleverseClient.exe`, or is a zip of it).
- A name for the community.
- How friends will join: over the internet, Tailscale, the same home network, Hamachi / Radmin VPN?

## 1. Host a community on one machine

**Windows** (PowerShell, from the unpacked repository; it asks for an administrator prompt for the firewall rule):

```powershell
powershell -ExecutionPolicy Bypass -File setup\install-windows.ps1 -Game "D:\Games\Rumbleverse" -Name "Their Community"
```

(Double-clicking `Install-SelfHost.bat` does the same and asks the questions itself.)

**Linux** (Ubuntu, Debian, Fedora; needs `sudo`):

```sh
curl -fsSL https://raw.githubusercontent.com/techwhipped/rvclient-selfhost/main/setup/install-linux.sh -o install.sh
sudo sh install.sh --game /path/to/Rumbleverse --name "Their Community"
```

Optional flags: `--address IP` (the address players use; found by itself when missing), `--modes solo,playground,custom`.
Run from a clone instead of the download: `sudo sh setup/install-linux.sh --source . --game ...`.

**Check it worked** (all must pass before you go on):

| Check | How | Expect |
|---|---|---|
| Backend up | `curl http://127.0.0.1:9977/health` | `{"success":true,...,"status":"ok"}` |
| Backend service (Linux) | `systemctl is-active rvbackend` | `active` |
| Game servers (Linux) | `docker logs --tail 20 rvserver` | `[solo-7777] started on port 7777` (and the other modes) |
| Game servers (Windows) | the "rVclient servers" windows, or `Get-Process RumbleverseClient-Win64-Shipping` | one process per server |
| Players' address | the installer's last lines ("Players connect to ...") | the machine's public address on a VPS, or the one the user chose - never a VPN (`25.x`, `26.x`, `100.64-127.x`) or VirtualBox (`192.168.56.x`) address |
| From outside | from another network: `curl http://<address>:9977/health` | the same health answer |

If the backend is not reachable from outside, the ports are closed: **TCP 9977, TCP 7778, UDP 7777-7999** must be
open in the router / provider firewall (and `ufw` / Windows Firewall). Explain this to the user; you can't open a
router for them.

## 2. Finish the setup with the user

- **Admin page:** `http://127.0.0.1:7790` on that machine; from elsewhere tunnel it:
  `ssh -L 7790:127.0.0.1:7790 user@server`. The first visit creates the admin login (the user picks the password).
- **Invite players:** admin page > Settings > Invite players (a `rvclient-selfhost://connect/...` link). Players install
  the **rVclient Self-Host** launcher from this repository's Releases.
- **Voice and text chat (optional):** the user creates a free project in the 4Players ODIN console
  (<https://app.4players.io>) and pastes its access key on the admin page: Settings > Community > Voice and text chat.
  Without a key, players get no chat box or voice controls - that is expected.
- **Console access (optional):** admin page > Players > the user's own account > **Give console access**. Their in-game
  debug console (`~`) and admin commands work within seconds; only for people the user trusts.
- **Friends can't join?** Follow [SELF-HOSTING.md section 6](SELF-HOSTING.md#6-friends-cant-connect-tailscale-vps-home-network).
  Tailscale / home-network / Hamachi / Radmin players get the host's address on their own network automatically when
  the servers were added on a connected host.

Final check with the user: they open the launcher, connect to the community, press Play and get into a match.

## 3. Build Client.dll / Server.dll from source (optional)

Windows only (Visual Studio 2022 or its Build Tools, *Desktop development with C++*). Linux users can read and edit
the code (with the SDK below) but compile on Windows.

1. **Game SDK** (one command, no CheatGear needed; it checks the download's SHA-256 before unpacking):
   ```powershell
   powershell -ExecutionPolicy Bypass -File tools\get-sdk.ps1
   ```
   (`sh tools/get-sdk.sh` on Linux.) It fills `RVServer/SDK/` and `RVGameClient/SDK/`.
2. **Libraries** (download, never commit): MinHook 1.3.3 `libMinHook-x64-v141-mt.lib` into `RVServer/bin/` and
   `RVGameClient/bin/`; ODIN SDK `odin.lib` + `odin_crypto.lib` into `RVGameClient/odin_sdk/`. See
   [`BUILDING.md`](BUILDING.md).
3. **Build:**
   ```powershell
   msbuild RVServer\Rumbleverse.vcxproj /p:Configuration=Release /p:Platform=x64 /m            # RVServer\x64\Release\Server.dll
   msbuild RVGameClient\RVGameClientPatch.vcxproj /p:Configuration=Release /p:Platform=x64 /m   # RVGameClient\x64\Patch\Client.dll
   ```
   A build that stops with "The game SDK is missing" means step 1 wasn't run.
4. **Use the builds:** pack game servers with `node server-kit/build-kit.mjs --version <v> --server-dll <Server.dll> --dxgi <dxgi.dll>`
   and install that kit (`--kit` for the Linux installer); put `Client.dll` into `launcher/bundled/` and build the
   launcher (`dotnet publish launcher -c Release -r win-x64 --self-contained`, see [`launcher/README.md`](launcher/README.md)).

## 4. Writing your own backend (advanced)

1. Read [`BACKEND-AGENT-GUIDE.md`](BACKEND-AGENT-GUIDE.md) fully before writing code. `backend/` is a working
   reference you may read; the guide is the contract.
2. Build in the user's own folder or repository - not inside this one.
3. Work milestone by milestone (A, B, C, D). After each, run the conformance kit
   ([`conformance/README.md`](conformance/README.md)):
   `node conformance/run.mjs --game <your game API url> --launcher <your launcher ws url> --milestone <X>`
   and fix what it reports before moving on.
4. Anything the guide marks *optional* is optional: get A-D working first.

## Changing the code in this repository

| Part | Where | Check with |
|---|---|---|
| Reference backend | `backend/` | `node --test backend/test/*.test.mjs`, then `node conformance/run.mjs ... --milestone D` against it |
| Server supervisor | `server-kit/RVSupervisor/` | `node --test server-kit/RVSupervisor/rv-supervisor.test.mjs` |
| Box agent | `box-agent/` | a host on the admin page shows *Connected* |
| Launcher | `launcher/` | `dotnet build launcher -c Release` |
| Client.dll, Server.dll, RVLoader, helpers | `RVGameClient/`, `RVServer/`, `RVLoader/`, `RVTextChat/`, `RVUpdateHelper/` | [`BUILDING.md`](BUILDING.md) |
| Workflows, contributor check | `.github/` | owner only (see [`CONTRIBUTING.md`](CONTRIBUTING.md)) |
