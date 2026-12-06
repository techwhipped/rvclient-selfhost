# Box agent

Lets the reference backend's admin panel **start, stop and restart** the game servers on a machine, and **send them
their Config files** when you change their settings, without you logging in to that machine.

It runs next to the server kit's supervisor (`RVSupervisor`) and uses its local control API. It connects **out** to your
backend every few seconds; it opens no port and accepts nothing from anywhere else. It can do four things only:
start, stop or restart a server, and write that server's `Config.<mode>.ini` (the old one is kept as `.bak`). It also
follows the **Matchmaking** page's mode switches: a mode switched off stops its servers on this box (after their match
when someone is playing), switched on starts them. With `"modesFile"` in `ds-instances.json` it writes that file and the
supervisor does the rest; without one it starts and stops those servers itself.

## Set up

1. Admin panel > **Hosts > Add a host**. Copy the command it shows (it has the box key; the key is shown once).
2. On the game-server machine, put this folder next to `RVSupervisor` (in the server's `Binaries/Win64`) and run that
   command once. It saves `box-agent.json`.
3. Start it with `Start-BoxAgent.bat` (or `node box-agent.mjs`). Keep it running, like the supervisor.
4. In the panel, open each server's **Settings** and pick this box under **Runs on**.

The box shows **Connected** and each server card gets Start / Stop / Restart. Saving a server's settings sends the new
Config file to the box, which restarts that server once nobody is playing on it.

## Notes

- Node.js 20+ (the supervisor already needs it). No packages.
- Servers are matched by **port**: the backend's server list and the supervisor's `ds-instances.json` must use the same
  ports.
- The box key goes to your backend with every call. If the backend is on another network, reach it over https
  (a reverse proxy in front of the game port) so the key isn't sent in the clear.
- `box-agent.json` holds the key: keep it private. A new key (panel > Hosts > New key) stops the old one at once.
