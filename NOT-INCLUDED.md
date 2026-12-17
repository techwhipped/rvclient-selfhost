# Not included

| What | Why | What to do instead |
|---|---|---|
| The official rVclient backend | It runs the official service; publishing it would hand out a map of its protections. | Build your own with [`BACKEND-AGENT-GUIDE.md`](BACKEND-AGENT-GUIDE.md) and check it with `conformance/`. |
| The official builds' protections and staff tools, and the official server-management tools | They protect the official servers; publishing them would make them useless. `RVServer/` and `RVGameClient/` are the self-host build with all of it compiled out. | Add your own checks; run your servers with the self-host kit and the box agent. |
| Anti-cheat code | Publishing it makes it useless. It is not in the sources here, not even as a stub. | Add your own server-side checks. |
| Game files (executables, paks, art) and prebuilt libraries (MinHook, ODIN) | They belong to the game's owner / their makers. | Use **your own copy** of the game, and download the libraries (see `BUILDING.md`). Never commit or ship them. |
| The game SDK (headers generated from the game, needed only to compile) | Generated output, kept out of git. | `tools/get-sdk.ps1` / `get-sdk.sh` download it from Releases, or generate it yourself (`BUILDING.md`). |
| Keys and secrets (voice, presence, signing) | They're ours. | Use your own: create your own voice-service project, your own signing certificate, your own server secret. |
| The official update channel | Updates for official launchers come from the official release repository. | Point your launcher build at your own releases (see `SELF-HOSTING.md`). |
