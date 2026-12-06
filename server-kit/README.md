# rVclient self-host server kit

Runs Rumbleverse game servers for **your** backend, on **Windows** or **Linux**. The kit has the server mod
(`Server.dll`), the loader (`dxgi.dll`), a small supervisor that keeps the servers running, and the box agent that lets
your admin panel start, stop and configure them. You bring **your own copy of the game**: the setup copies it into a
server folder. Nothing from the game is in the kit.

| | Windows | Linux |
|---|---|---|
| Runs on | Windows 10/11, Windows Server 2019+ (64-bit) | Any 64-bit Linux with Docker or Podman |
| How | The game's server runs directly | The game's server runs under Wine, in a container |
| Memory | about 2 GB per server | about 2.7 GB per server |
| Disk | about 15 GB (a copy of the game) | about 15 GB (a copy of the game) |
| Also needs | Node.js 20+ (the setup offers to install it) | `unzip` if you give it a game zip |

## Before you start: your admin panel

On the reference backend's admin page: **Hosts > Add a host** (this machine). It shows the Linux command and what the
Windows setup asks for: the backend address, host id and key. When the host is **Connected**, add game servers on the
**Matchmaking** page; they start here by themselves. Without a host you start and stop servers by hand and copy each
server's Config file into `configs/` yourself.

## Windows

1. Unpack the kit anywhere and double-click **`windows\Setup-Server.bat`**.
2. Answer the questions:
   - the server folder (default `C:\RVServer`): your game is copied there. Keep it separate from the game you play:
     a game folder with `Server.dll` in it starts as a server;
   - your game folder;
   - the modes and whether each Battle Royale mode gets a warm spare;
   - the backend address, host id and key the panel showed;
   - start with Windows (optional).
3. Accept the administrator prompt: it opens the servers' UDP ports in Windows Firewall.
4. Start the servers with **`Start-Servers.bat`** in the server folder (one window for the supervisor, one for the box
   agent). **`Stop-Servers.bat`** stops them. Closing the supervisor's window with Ctrl+C also stops its servers.

Non-interactive:

```powershell
powershell -ExecutionPolicy Bypass -File windows\Setup-Server.ps1 -Game "D:\Rumbleverse" -Target "D:\RVServer" `
  -Modes solo,duos,playground -Spares yes -Backend http://192.168.1.20:9977 -Box home-pc -Key <box key> -AutoStart no -Yes
```

New kit: unpack it and run `windows\Setup-Server.ps1 -Target <server folder> -Update`.

## Linux

```sh
unzip rvclient-selfhost-server-<version>.zip && cd rvclient-selfhost-server-<version>
sudo sh linux/install.sh
```

Install Docker first if needed (`sudo apt install docker.io unzip`). It asks for your game folder or a zip of it and the
host details the panel showed. Then it copies the game
into `/opt/rvserver`, builds a small image (Alpine 3.24.4 with Wine 11 and Node 24) and starts the container
**`rvserver`** with host networking. The container starts again after a reboot or a crash. With `ufw` active it also
opens the UDP ports; otherwise open them in your firewall.

```sh
sudo sh linux/install.sh --game /home/me/Rumbleverse.zip \
     --backend http://192.168.1.20:9977 --box vps-1 --key <host key> --yes     # non-interactive
docker logs -f rvserver                       # supervisor + box agent output
docker restart rvserver                       # restart everything
sudo sh linux/install.sh update               # after unpacking a newer kit (keeps your game and settings)
sudo sh linux/install.sh uninstall [--purge]  # stop and remove (--purge also deletes /opt/rvserver)
```

Podman works the same (`podman logs -f rvserver`). To start it at boot with Podman, use
`podman generate systemd --new --name rvserver` or a Quadlet file.

## What runs

- **Supervisor** (`RVSupervisor/rv-supervisor.mjs`, settings in `ds-instances.json`): starts every server a few
  seconds apart, starts a server again when it stops on its own, and follows the panel's mode switches (a mode switched
  off stops its servers once nobody is playing on them). Before each start it writes the engine settings a server
  needs into its own config folder (`Rumbleverse/UserServer/Saved/Config/WindowsClient`): start on the island, Battle
  Royale game mode, the whole island kept loaded. No mod pak is needed. It answers a control API on `127.0.0.1` only.
- **Box agent** (`RVBoxAgent/box-agent.mjs`, settings in `box-agent.json`): connects out to your backend every few
  seconds, and only starts, stops or restarts servers and writes their Config files when the panel asks. It opens no port.
- **Game servers**: the game's own executable with `Server.dll` loaded by `dxgi.dll` (RVLoader, from `DList.ini`).
  Once a server is up, `Server.dll` also switches off the game's original online-service module (it has no service to
  talk to); `FreeCozmo=false` in the Config file leaves it on.
  Each reads its `Config.<mode>.ini` next to it. Logs: `Rumbleverse/UserServer/Saved/Logs/`, plus `crash_trace_<id>.log`
  in `Binaries/Win64`.

## Problems

- **The panel shows a server offline:** check the Config file's `BackendUrl` (the address in step 1, reachable from
  this machine), `PublicIp` and `BackendSecret` (copy the file from the panel again), and that the ports match.
- **Players can't join:** the UDP ports must be open in the firewall and in your router / provider firewall.
- **A server keeps restarting:** read its `crash_trace_<id>.log` and the supervisor output.
- **Linux, "port in use" after a crash:** the supervisor closes leftover Wine processes holding a server's port before
  starting it again; check the container log for "was still held by process".
