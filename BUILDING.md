# Building the game-side sources

This repository has the source of every native piece rVclient runs, stripped to the self-host build:

| Folder | Builds | Runs where |
|---|---|---|
| `RVGameClient/` | `Client.dll`: the game-client mod (menus, parties, servers tab, voice and text chat, weather, fixes) | players' game, `Binaries/Win64` |
| `RVServer/` | `Server.dll`: the dedicated-server mod (modes, matchmaking hand-off, bots, rings, match results) | your game servers |
| `RVLoader/` | `dxgi.dll`: RVLoader, which loads `Client.dll` (from `cnfg`) or `Server.dll` (from `DList.ini`) into the game | both |
| `RVTextChat/` | `RVTextChat.exe`: the text chat window | players' PCs |
| `RVUpdateHelper/` | `RVUpdateHelper.exe`: replaces the mod's own files after the game closes | players' PCs |

The self-host build never talks to the official rVclient service: backend addresses come from the launcher
(`-RVCozmoUrl`, `-RVLauncherUrl`) and default to `127.0.0.1`. None of the official service's protections are in it
(see [`NOT-INCLUDED.md`](NOT-INCLUDED.md)). Add your own checks to your backend.

## What you need

- Windows 10/11 with **Visual Studio 2022** (or the Build Tools) with the *Desktop development with C++* workload
  (toolset v143, C++20).
- **Your own copy of Rumbleverse.**
- **MinHook** 1.3.3 static library: download the release from <https://github.com/TsudaKageyu/minhook/releases> and put
  `libMinHook-x64-v141-mt.lib` into `RVGameClient/bin/` and `RVServer/bin/`. The header is already in `include/`.
  RVLoader and the two helper tools need nothing extra.
- **ODIN SDK** (voice, `Client.dll` only): download the native SDK from <https://www.4players.io/odin/> and put
  `odin.lib` and `odin_crypto.lib` into `RVGameClient/odin_sdk/` (the header `odin.h` is there). Create your own ODIN
  project for the access key; the official key is not in this repository.
- **The game SDK** (see below).

## The game SDK

`Client.dll` and `Server.dll` read the game's objects through C++ headers generated from the game itself (the "game
SDK"). It isn't in the repository, but you don't need any tools to get it.

**The easy way (no CheatGear needed):** from the repository folder run

```powershell
powershell -ExecutionPolicy Bypass -File tools\get-sdk.ps1     # Windows
sh tools/get-sdk.sh                                           # Linux (needs curl and unzip)
```

It downloads the ready-to-build SDK from this repository's [Releases](../../releases), checks it against the SHA-256
in `tools/sdk.sha256` (nothing is unpacked if it doesn't match) and puts it into `RVServer/SDK/` and
`RVGameClient/SDK/`, with our fixes already in. Then build. A build without the SDK stops with a message that says to
run this script.

**Generating it yourself instead:**

- Ours was generated with **CheatGear** (a UE4 SDK generator) from the game's shipping executable: namespace `CG`, one
  set of files per package (`*_Package.h`, `*_Classes.h`, `*_Structs.h`, `*_Params.h`, `*_Package.cpp`), included by
  `SDK.h`. The client and the server are the same executable, so one generated set serves both.
- Put the generated files into `RVGameClient/SDK/` and `RVServer/SDK/`. Both folders are in `.gitignore`: never commit
  them.
- Then apply our fixes to the generated files (TArray iterators, a safe weak-pointer `Set`, a faster object lookup,
  the default-object index and a few signatures). From each project folder:

  ```powershell
  cd RVGameClient; git apply --ignore-whitespace sdk-fixes.patch
  cd ..\RVServer; git apply --ignore-whitespace sdk-fixes.patch
  ```

  The patches are made against CheatGear's own output, so they apply to a freshly generated SDK. If a hunk doesn't
  apply, your generator's output differs from ours there: apply that change by hand.
- A different generator (Dumper-7 and similar) produces different names and layouts. The code would need adapting.

## Build

From a *Developer PowerShell for VS 2022*, in the repository folder:

```powershell
msbuild RVGameClient\RVGameClientPatch.vcxproj /p:Configuration=Release /p:Platform=x64 /m   # -> RVGameClient\x64\Patch\Client.dll
msbuild RVServer\Rumbleverse.vcxproj            /p:Configuration=Release /p:Platform=x64 /m   # -> RVServer\x64\Release\Server.dll
msbuild RVLoader\RVLoader.vcxproj               /p:Configuration=Release /p:Platform=x64 /m   # -> RVLoader\bin\dxgi.dll
msbuild RVTextChat\RVTextChat.vcxproj           /p:Configuration=Release /p:Platform=x64 /m
msbuild RVUpdateHelper\RVUpdateHelper.vcxproj   /p:Configuration=Release /p:Platform=x64 /m
```

The project files already build the self-host edition (`RV_SELFHOST` is always defined).

## Install what you built

- **Players:** `dxgi.dll` (RVLoader), `cnfg` (from `RVLoader/`) and `Client.dll` go into the game's
  `Rumbleverse/Binaries/Win64/`. The rVclient Self-Host launcher does this for you and passes your backend's address.
- **Game servers:** `dxgi.dll`, `DList.ini` (from `RVLoader/`) and `Server.dll` go into the server's `Binaries/Win64/`,
  next to a `Config.<mode>.ini` that points `BackendUrl` at your backend (see [`SELF-HOSTING.md`](SELF-HOSTING.md)).
  Easier: pack your build into a server kit with `node server-kit/build-kit.mjs` and run its Windows or Linux setup
  (see [`server-kit/README.md`](server-kit/README.md)).

Do not ship game files with anything you build, and do not ship the SDK.

## Licence

GPL-3.0, like the rest of this repository: if you hand out builds of your changes, publish the changed source too.
Keep [`CREDITS.md`](CREDITS.md).
