# Credits

rVclient stands on work that came before it and on people who gave their time to keep Rumbleverse alive. Everyone
below is part of how this project exists. If you build on this repository, keep this file (add your own names to it).

## Where it started

**Iron Galaxy Studios**: the developers of Rumbleverse.
Iron Galaxy made Rumbleverse: the island, the characters, the moves and the brawls everyone still comes back for.
Without them there would be no game to keep alive. rVclient is a fan project and is not affiliated with or endorsed by
Iron Galaxy or Epic Games. <https://www.irongalaxystudios.com>

**gwog**: made the first ProjectKO release with multiplayer, owner of the original ProjectKO source code, community lead.
ProjectKO is where the Rumbleverse revival began. gwog helped Aeyth at the start of ProjectKO and made its first release
with multiplayer, and the ProjectKO source code is the foundation rVclient's server side (`RVServer/`) is built on.
Beyond the code, gwog brought players together when the game had no home and kept the community going.

**Aeyth** ([@Aeyth8](https://github.com/Aeyth8)): part of the start of ProjectKO.
Aeyth was there at the start of ProjectKO, where the Rumbleverse revival began. Thank you for being part of that first step.

We have built on that foundation and improved it to get rVclient where it is today.

## Development

**rfoster** ([@techwhipped](https://github.com/techwhipped)): creator and lead developer of rVclient. The launcher, the game client (`Client.dll`), voice and text chat,
the backend and the server network behind matchmaking.

**MCha** ([@cmspam](https://github.com/cmspam)): developer: matchmaking, servers, the Linux server and the in-game Servers tab.
Built the matchmaking that puts players waiting at the same time into one match, measured pings to every server, late
joining by taking over a bot, warm spares and several servers per box, many server stability fixes, the in-game Servers
tab and the Vulkan graphics option. Also tracked down the server freezes on slower machines, and brought the rVclient
server to Linux: the container setup and the one-click VPS installer that rVclient has since built on.

**CyberK3y** ([@CyberWu1f](https://github.com/CyberWu1f)): developer: technical help and testing.
For the technical help, the testing and the honest feedback behind the scenes.

## Special thanks

**Rumbleverse Warrior** (#BringBackRumbleverse, @RumbleverseWar on X, TikTok and Instagram): for the non-stop posting
that keeps the community up to date, for rallying votes on the GOG Dreamlist and support behind the push to bring
Rumbleverse back in its full, original form, and for inviting players back into the game.
<https://www.gog.com/dreamlist/game/rumbleverse-2022>

**Karm11_04**: the very first person to try rVclient on a Mac. Thanks to you, rVclient runs on macOS too.

## Community contributors

**Alex**: found the cause of the black screen some players got at startup and shared the fix with everyone.

**Early testers**: unc pots, AgentL212, elpepegee, iMHR, Misfit, SoyErKai, TBTMenace_, Chungus, DeViouS_GQ.
You ran the first, very rough builds, reported what broke and told us what needed fixing.

Everyone who sent a pull request to the rVclient contributor repository, and everyone who reported a bug: thank you.

Contributors with a GitHub account are linked next to their name. Missing yours? Open an issue or a pull request.

## Built with

| Project | By | Used for | License |
|---|---|---|---|
| RVLoader (`RVLoader/`) | rVclient | Our own DLL loader (`dxgi.dll`): starts `Client.dll` in the game and `Server.dll` on game servers. | GPL-3.0 |
| [Wine](https://www.winehq.org) | The Wine project | Runs the game server on Linux (server kit). | LGPL 2.1 |
| [Alpine Linux](https://alpinelinux.org), [tini](https://github.com/krallin/tini) | Alpine Linux developers; Thomas Orozco | The Linux server container. | various open source; MIT |
| [MinHook](https://github.com/TsudaKageyu/minhook) | Tsuda Kageyu | Function hooking in `Client.dll` and `Server.dll`. | BSD 2-Clause |
| [ODIN Voice SDK](https://www.4players.io/odin/) | 4Players | Proximity voice chat and text chat in `Client.dll`. | ODIN SDK licence |
| [Avalonia UI](https://avaloniaui.net) | AvaloniaUI OÜ and contributors | The rVclient Self-Host launcher (`launcher/`). | MIT |
| [Inter](https://rsms.me/inter/) | Rasmus Andersson | The launcher's typeface (Avalonia.Fonts.Inter). | SIL OFL 1.1 |
| [.NET 8](https://dot.net) | Microsoft and the .NET Foundation | The launcher's runtime. | MIT |
| [Node.js](https://nodejs.org) | OpenJS Foundation | The reference backend, box agent, server supervisor and conformance kit (no other packages). | MIT |
| Discord Rich Presence | Discord | Your status on Discord, through Discord's local connection (no SDK). | n/a |

The official rVclient launcher also uses [DXVK](https://github.com/doitsujin/dxvk) (Philip Rebohle and contributors,
zlib) for its Vulkan option, [miniz](https://github.com/richgel999/miniz) (Rich Geldreich and contributors, MIT) and
[flag-icons](https://github.com/lipis/flag-icons) (Panayiotis Lipiridis, MIT).

## The community

To everyone who still plays, hosts servers, reports bugs and brings friends back: you are the reason this game is still
alive. Thank you.
