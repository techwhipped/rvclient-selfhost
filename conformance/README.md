# Conformance kit

Plays the game (with `Client.dll`), the launcher and a game server (`Server.dll`) against **your** backend, and
reports in plain words everything that doesn't answer the way they expect. Node.js 20 or newer; nothing to install.

```
node conformance/run.mjs --game http://127.0.0.1:9977 --launcher ws://127.0.0.1:7778 --milestone A
node conformance/run.mjs --game http://127.0.0.1:9977 --launcher ws://127.0.0.1:7778 \
    --server-ip 127.0.0.1 --server-port 7777 --secret <that server's secret> --config <a config it serves>
```

| Milestone | Checks |
|---|---|
| A | sign-in bootstrap, guest sign-in, account basics, entitlements and store, player data, title storage, presence and stats, the Socket.IO channel and the solo party |
| B | friends and parties in the game, launcher register / login / friends, launcher and game linked as one player |
| C | matchmaking configs and regions, a ticket completing on your server, stop-matchmaking, launcher queue and server status |
| D | game-server heartbeats (accepted, unknown address and wrong secret refused), verify-player, verify-join, match results |

`--milestone X` runs every milestone up to X; `--only X` runs one. For C and D, put one test server on your server
list (any `ip:port` you like: no game server has to run) and pass its address, secret and config.

The kit creates a few throwaway accounts on each run (names starting with `rva`, `rvb`, `rvc`...). Run it against a
test instance, not your live player base.
