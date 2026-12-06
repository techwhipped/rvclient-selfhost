# Instructions for AI agents

Start with [`README.md`](README.md) (what is where) and [`SELF-HOSTING.md`](SELF-HOSTING.md) (the whole path).

## Building a backend for a self-hosted community

1. Read [`BACKEND-AGENT-GUIDE.md`](BACKEND-AGENT-GUIDE.md) fully before writing code. `backend/` is a working
   reference you may read; the guide is the contract.
2. Build in the user's own folder or repository - not inside this one.
3. Work milestone by milestone (A, B, C, D). After each, run the conformance kit
   ([`conformance/README.md`](conformance/README.md)):
   `node conformance/run.mjs --game <your game API url> --launcher <your launcher ws url> --milestone <X>`
   and fix what it reports before moving on. Do not edit the conformance kit to make it pass.
4. Never add game files or game-derived data to any repository or package. Read them at runtime from the user's own
   game copy if needed.
5. Generate fresh secrets for the user; never hard-code or commit them.
6. Anything the guide marks *optional* is optional: get A-D working first.

## Setting up game servers

Follow [`server-kit/README.md`](server-kit/README.md): `windows\Setup-Server.bat` on Windows, `linux/install.sh` on
Linux. Ask the user for their game folder; never download game files.

## Changing the code

| Part | Where | Check with |
|---|---|---|
| Reference backend | `backend/` | `node conformance/run.mjs ... --milestone D` against it |
| Server supervisor | `server-kit/RVSupervisor/` | `node --test server-kit/RVSupervisor/rv-supervisor.test.mjs` |
| Box agent | `box-agent/` | a box in the admin panel shows *Connected* |
| Launcher | `launcher/` | `dotnet build launcher -c Release` |
| Client.dll, Server.dll, RVLoader, helpers | `RVGameClient/`, `RVServer/`, `RVLoader/`, `RVTextChat/`, `RVUpdateHelper/` | [`BUILDING.md`](BUILDING.md) |

Nothing here may connect to the official rVclient service. Don't add anything that reports players or their PCs
anywhere but the user's own backend.
