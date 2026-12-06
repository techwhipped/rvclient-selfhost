# rVclient Self-Host launcher

The launcher for players of self-hosted rVclient communities. One app for Windows, Linux and macOS (Avalonia, .NET 8).
It only does what a player needs: connect to a community, make an account, find the game and play, plus the
community's servers, friends, custom matches, news and a voice chat switch.

## For players

1. Start `rVclient-SelfHost`. A community running on this PC is found by itself; otherwise type the address your host
   gave you, or open their `rvclient-selfhost://connect/...` invite link.
2. Pick a player name. The account is saved on this PC (no password).
3. Point it at your Rumbleverse (`RumbleverseClient.exe`), press **Play**, and queue inside the game.

**Custom match** (shown when your community runs them): create a private match and share its 6-digit code, or join one.
The game starts and joins by itself.

Linux / macOS: install the game with the regular rVclient setup first. The launcher starts it through that setup's Wine.

It never connects to the official rVclient service. It sends your backend no machine name or PC id.

## Your game folder

Before the game starts, the launcher puts its `Client.dll` in the game's `Win64` folder. It keeps the one that was
there as `Client.dll.official`, and `Client.dll.selfhost` marks the folder while its own is in place. When the game
closes, it puts the original back. So the official rVclient launcher can share the same game folder. The loader files
(`dxgi.dll`, `cnfg`, `odin*.dll`) are only added when missing.

## Build

```
dotnet build -c Release
dotnet publish -c Release -r win-x64 --self-contained    # or linux-x64, osx-arm64
```

`bundled/` holds the game files the launcher puts in place: `Client.dll` and `dxgi.dll` (build them from
`RVGameClient/` and `RVLoader/`, see [BUILDING.md](../BUILDING.md)), `cnfg` (from `RVLoader/`), and `odin.dll` +
`odin_crypto.dll` (the ODIN voice runtime, from the ODIN SDK). It is not in git: the `bundled` folder of a launcher
release has all five.

## What it talks to

- `GET <address>/selfhost.json`: finds the community (see BACKEND-AGENT-GUIDE.md, section 6b).
- The launcher service over WebSocket (protocol 2):
  - accounts: `register`, `login` with the saved token;
  - friends: `send_friend_request`, `accept_friend_request`, `decline_friend_request`, `remove_friend`;
  - `get_news`, `get_server_status`, `change_username`;
  - custom matches: `get_custom`, `custom_create` (see BACKEND-AGENT-GUIDE.md, section 7).
- The running game, over a local pipe (a local port on Linux / macOS), to join a custom match.
- The game is started with `-RVCozmoUrl=<gameApiUrl> -RVLauncherUrl=<launcherUrl>` and the account's token in
  `RVCLIENT_LOGIN_TOKEN`.

Settings and the log live in `%LOCALAPPDATA%\rVclient-SelfHost`, `~/.config/rvclient-selfhost` or
`~/Library/Application Support/rVclient-SelfHost`. On Windows the sign-in token is encrypted for your user account.
