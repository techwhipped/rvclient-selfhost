# SweatyBots

Better bots for the Battle Royale modes. The code is `SweatyBots.cpp`; `dllmain.cpp`
only calls into it from its hooks.

With SweatyBots on, bots:

- wait on the barge deck with the players and ride the cannon, which throws each one
  at a loot place inside the ring (rare boxes count most, tower tops included);
- have a walk mesh to move on, on the buildings, roads, rocks and roofs as well as the
  ground (runtime navigation, the ring's mesh built during the barge countdown);
- loot by the game's own trees, then hunt once they have two special moves and two
  drinks, and keep a fight going up and down buildings; when the one they are after is close and
  on their own level with something low between them (a fence), they jump it with the stick
  pointed at it, and take the climb if it turns out to be climbable, instead of walking the long
  way round;
- climb walls, work round ledges that jut out, and go up a building on purpose for
  the rare boxes on its roof or after the one they are fighting, in stages from ledge to
  ledge when it is too tall for one stamina bar, resting on the way by holding block;
  a climb is taken whenever the game offers one: any climbable surface the bot is facing, standing,
  running or in the air (a jump, a fall, a bounce), at any speed;
- open the rare box on a roof they have just climbed onto;
- use springboards: up to high places, across the river, after a target that bounced,
  and for an elbow drop on the one they are fighting;
- never stay bouncing in one place: a bot that launches upward three times from within 4 m of one
  point - a springboard throwing it straight back onto itself, the jumping its tree does when it is
  trapped on a bush, a prop or a wall, or a bot jumping again and again at something it cannot
  reach, such as a player across a car - is held at full movement input until it has got 5 m, in
  the direction it faces or the nearest turn of it. A bot in a fight gets twice the rope (six
  launches from one point), because a knock-up and a jump at a target are both launches, and is
  pushed at the sixth. The way the direction is picked is checked first: land beyond it, and
  nothing solid in it (the ground 4 m ahead is tested, and so is a chest-height trace). A direction
  with land but something solid in it is used only when no clear one has land; with no land any way
  round, nothing is pushed);
- roll away after a blocked or missed attack, now and then;
- never drown because of where they were put or walked (the walk mesh stops where the water
  kills, and water shallower than that is safe and walkable), are never rung out for
  standing still, and are brought back before the storm kills them.

A bot is never moved while a real player is within 50 m of it. A bot a player has pushed out
of the ring walks back on its own or is rung out by the game, and a stuck bot nearby is left
where it is until the player moves away. Only the sea rescue is exempt, because the
alternative there is a drowned bot.

## Switches

All keys go in `Config.<mode>.ini` (`[Game Settings]`). Every one has a default, so
none has to be set.

| key | default | what it does |
|---|---|---|
| `SweatyBots` | `true` | The whole module. `false` = the kit exactly as it is without it. |
| `SweatyBotsNavJobs` | `2` | Navigation tile build jobs during the match (the engine's own value). Raise last, lower first. |
| `SweatyBotsNavJobsBuild` | `4` | Tile build jobs until the ring's mesh is first built (the barge countdown). |
| `SweatyBotsNavGeom` | `true` | The map's static meshes (buildings, roads, rocks, props) in the walk mesh. `false` = terrain only. |
| `SweatyBotsNavGeomBudgetUs` | `1000` | Its time a frame while it sets that up, in microseconds. |
| `SweatyBotsNavGeomInstanced` | `true` | Instanced mesh components too (cliffs, rows of rocks). |
| `SweatyBotsNavLinks` | `true` | Drop links off roofs and tower tops onto the ground below, kept in `SweatyBotsLinks.txt`. |
| `SweatyBotsNavNoWater` | `true` | No walk mesh below the water line (with `SweatyBotsNavLinks`). |
| `SweatyBotsRingNavMaxM` | `350` | The ring's mesh is the first ring plus 15 m, at most this many metres. |
| `SweatyBotsOwnInvoker` | `true` | A bot outside the ring's mesh builds mesh around itself (30 m). |
| `SweatyBotsClimb` | `true` | Climbing: the climb switches, the climb drive, the climb press at a wall. |
| `SweatyBotsClimbPatienceSec` | `20` | How long a climbing bot may make no progress before the game lets it go (shipped: 0.2 s). |
| `SweatyBotsClimbStopPath` | `false` | Stop a climbing bot's path following. Off: with buildings in the walk mesh it is not needed, and the stop left the bot's move task with no move (it was then marked trapped). |
| `SweatyBotsClimbTrace` | `false` | Log the first climbs of a match every quarter second (diagnostics). |
| `SweatyBotsErrands` | `true` | Go up a building for rare boxes or after a fight, and back into the ring. |
| `SweatyBotsRotation` | `true` | Walk to a personal point near the next ring before the storm leaves the bot outside it. |
| `SweatyBotsErrandMax` | `6` | Most bots on an errand up a building at once. |
| `SweatyBotsSafety` | `true` | Water guard and water rescue. |
| `SweatyBotsRescue` | `true` | Move a stuck bot, or one the storm is about to kill. Never while a real player is within 50 m of it, unless the bot itself is off the walk mesh: then it is moved anyway, because it cannot be found where it is. A stuck bot is moved even when other bots are near it; only a real player within 30 m holds that rule. The destination is at least 50 m from every player when such a place exists; otherwise it is the spot farthest from a player inside the ring. Every destination is on the walk mesh. |
| `SweatyBotsLaunchAim` | `true` | Throw bots at loot places from the cannon. |
| `SweatyBotsMaxPerPlace` | `3` | Most bots the cannon sends to one loot place. `0` = no cap. |
| `SweatyBotsFight` | `true` | Hunting once ready, and keeping fights going. Bots skip their own team. Each human is scored by distance plus a penalty for each bot already chasing them, and the lowest score is the candidate. A bot within `SweatyBotsCloseBotM` competes with that human, and the lower of the two wins. With no human in the ring, the nearest bot. A closer target replaces the current one. A target with no path is approached at the closest point near it that the bot can reach. |
| `SweatyBotsFightMoves` | `2` | Special moves a bot needs before it hunts. |
| `SweatyBotsFightDrinks` | `2` | The least drinks a bot may need before it hunts. Each bot takes a random number from this to `SweatyBotsFightDrinksMax`. |
| `SweatyBotsFightDrinksMax` | `10` | The most drinks a bot may need. |
| `SweatyBotsFightDrinkWaitSec` | `240` | With the moves but not the drinks, hunt anyway this long after landing. |
| `SweatyBotsFightWhenFewLeft` | `6` | With this few left in the match, every bot hunts. |
| `SweatyBotsChaseLoseM` | `150` | A fight ends when the other is this far away for 8 s. |
| `SweatyBotsChaseRangeM` | `0` | Farthest a ready bot chases a target, in metres. `0` = no limit. |
| `SweatyBotsChaserPenaltyM` | `150` | Score distance a human gains for each bot already chasing them. `0` = no penalty, nearest human wins. |
| `SweatyBotsCloseBotM` | `50` | A bot this close competes with the best-scoring human. |
| `SweatyBotsDodgeChance` | `20` | Percent of blocked or missed attacks followed by a dodge roll in a random direction. |
| `SweatyBotsBouncers` | `true` | Springboards: bouncing up, crossing the water, chasing, elbow drops. |
| `SweatyBotsBounceUnstick` | `true` | Push a bot that keeps going up and coming back down in one place (three upward launches from within 4 m of one point; six while it is in a fight). |
| `SweatyBotsProbe` | `true` | Evidence lines for checking the bots (cheap). |
| `SweatyBotsTestMatch` | `false` | Test rigs only: a match runs with nobody connected. Never on a public server. |
| `SweatyBotsMeshCheck` | `false` | Test rigs only: once the ring's mesh is built, log the mesh levels at fixed points and ledge-top coverage. |
| `SweatyBotsMeshMapM` | `0` | Test rigs only: look for standable surfaces the walk mesh lacks, over a square of this many metres either side of (`SweatyBotsMeshMapX`, `SweatyBotsMeshMapY`), on a 10 m grid. `0` = off. |
| `SweatyBotsBounceTest` | `false` | Test rigs only: bounce errands as often as they can start. |
| `SweatyBotsPadProbe` | `false` | Test rigs only: drop an idle bot onto an unmeasured tilted springboard every 6 s. |

## The log

Every line of the module starts with `[SWEATYBOTS]` in `crash_trace_<instance>.log`.

At start, once: `resolver:` (classes, functions and fields found), `navigation:`,
`navigation geometry:` (mesh assets and components set up, the time it took, the slowest
component), `navigation: the ring's mesh finished building ...`, `links:` (links loaded from the
file and placed before the build; after it, the mesh walked and new links found and placed),
`climbing:`, `map:` (props found, prop classes), `launch:` (loot places and how many
passed the land check), `fight:`.

Every 30 s, a block:

- `30 s: our time ...` - the module's own frame time, average and highest, and the slowest
  single step of the window.
- `bots ... (free, climbing, errand, ...)` - bots by state.
- `climbs:` started, topped, let go, side moves, presses, and how many of the give-ups let go of
  the wall on purpose instead of hanging on it.
- `safety:` water guard stops, sea saves, moves (stuck, storm), rescues held back because a
  player was near, teleports, and bots removed for doing nothing all match (4 min on the island,
  no loot, not hit since landing or for 3 min, moved 3+ times by the safety rules; never a bot on
  a team with a player). Each removal also gets its own `removed a bot that did nothing all match`
  line.
- `errands:` started, done, ended early.
- `deaths:` by cause (sea, fight, storm, other).
- `launch:` aimed, and where bots landed.
- `fight:` ready bots, hunts, fights going, chases over 10 m of height, drinks; blocked or
  missed attacks and dodge rolls. With any used, `shortcuts:` the hops at what was between a bot
  and its target, and how many of them got through.
- `errands ...:` how each kind of errand ended; climb stages and rests.
- `bouncers:` the throw table, crossings known, bounces up, crossings, elbow drops, air dodges.
- `bounce unstick:` bots pushed that kept launching from one place without getting anywhere, how
  many got somewhere and how many did not, how many pushes were turned or dropped because the way
  ahead was water or something solid, and how many bots in a fight reached the first count and were
  given the longer rope.
- `probe:` bots by height (idle, fighting, climbing, loot taken), blocked episodes; standing
  bots the game can place on the walk mesh, by height; how often bots were marked trapped by
  their tree, by height; and the reason the tree gave each time (off the mesh, stuck walking,
  stuck climbing, no valid option, path failed) for bots on their feet, with reports from bots
  in the air (the cannon's flight, falls) counted apart; how many times a bot asked for a move
  and did not move at all (frozen in place), each of those logged as `frozen:` with what is
  nearest to it and its last 3 s. A bot's last 3 s of movement is kept while the probe is on,
  which is what the frozen count and the trap reasons are read from, so those figures read true
  on a live server and not only on a rig. With `SweatyBotsMeshCheck`, each trapped report on the
  feet is logged the same way.

Every 30 s, a block: the counts in it are this match's, and the event lines below are capped per
match, not for the life of the server, so a quiet match and a match whose log is used up cannot be
read as the same thing.

Events: `climb top:`, `climb ended without a top:`, `errand:`, `moved a bot (why)`,
`rescue held (why)`, `landing:`, `death:`, `fight: a chase over N m of height`,
`probe: a bot took loot on top of what it climbed`, `top loot: a bot opened the rare box
on top`, `bounce:`, `bounce unstick:` (three launches from one place, six in a fight, and then either it
got somewhere, it could not, it is being given the longer rope in a fight, or there was no land any
way round it), plus the near misses: a bot that launched from one place twice and then launched from
somewhere else, `mesh map:` (test rigs, with `SweatyBotsMeshMapM`).

Once per map: `high areas:` lists the highest places on the map (ledge tops grouped into
50 m areas), `bouncers: crossing from ...` the springboards that cross the water, and
`water:` where the kill planes lie and the water collider's fields (kill on contact, the
forced fall, the shore bounce). The walk mesh stops at that line, so water whose bed is
above it is safe, keeps its mesh, and bots wade in it. A map where no plane was found falls
back to the fixed lines (mesh below -1050, land above -1000, sea rescue below -900).

Healthy: `deaths:` shows no sea and no storm deaths, `probe:` shows no idle bots, and
`our time` stays well under 1 ms on average.

## The springboard throw table

Tilted springboards are learned, not computed: every bounce off one that is not yet known
is added to `SweatyBotsPads.txt` next to the game exe, and the file is read at the start of
every match. Crossings over the water are found from it, once, and kept in
`SweatyBotsCrossings.txt` next to the game, so later matches load them instead of scanning
(delete it to scan again, for example after the throw table has grown). Copying both files
from a test rig to a live server gives the bots the throws and crossings the rig found.

## Testing without players

On a private test copy only, set `SweatyBotsTestMatch=true`. The server's own pawn
stands in for a player, the bots spawn, and the barge launches with nobody connected.
`-RVStormBeacon=N` on the command line keeps the ring in the same place from run to
run, so two builds can be compared on the same ground.

## The walk mesh on buildings

The engine puts a static mesh into the navigation build only when its asset carries a
`NavCollision` object, and this client cook ships none, so without help the walk mesh covers
the terrain and nothing else: a bot on a roof, a road deck or a rock had no mesh, was marked
trapped by its tree and jumped about. During the barge countdown, before the ring's mesh is
built, every mesh asset used in the ring's part of the map is given the same empty
`NavCollision` object (one object for all of them: creating thousands of objects in the lobby
raced the kit's own server thread over the engine's object tables and crashed the game)
(the engine then gathers the asset's own collision, as a full cook would have), and each of
its components has its collision switched off and back on in the same frame so the engine
re-checks it for navigation. Nothing is added to the world. The ring's mesh is built after
that, with more tile jobs until it is done.

## Drop links off roofs

With buildings in the walk mesh, every roof and tower top is a piece of mesh with nothing joining
it to the ground, so the bots' searches for a place to go (they keep only places they can walk to)
found nothing up there and the bot was marked trapped. The game's own link generator is empty in
this build, so the links are found here: once the ring's mesh is built, its edges are walked, and
where the way past an edge is open at knee and chest height (not a crash barrier or a fence) and
the ground 80 cm past it is 0.6 to 100 m lower and has walk mesh on it, a one-way drop
link (the game's Fall area) goes from just inside the edge to that ground. The links are held by
`NavLinkProxy` actors (navigation data only) and written to `SweatyBotsLinks.txt` next to the game;
at the next map start the ring's links are placed from the file before the ring's mesh is built,
so it is built once with them. Copy the file to a server with the DLL; delete it to find the links
again.

## No walk mesh in the water

The sea floor and the river bed are terrain, so the walk mesh used to run on under the water and a
path could lead a bot into it. At map start, before the ring's mesh is built, one actor with a
navigation modifier of the engine's Null area is placed over the whole island below Z -1050 (land
is ground above -1000, the water's surface is at -1200), so no mesh is made there. The water guard
(a walking bot that heads at water is stopped) now only acts on a bot that is not following its
path on the mesh: a path cannot lead into the water any more, and stopping a bot that was crossing
a deck toward a drop link left it stuck.

## Launch places that are cut off

A place the cannon can reach is not always joined to the rest of the map: a top in the sea, a
tower with no way down. Once the ring's mesh is built and this match's drop links are in, each
launch place is checked for a path to the ring's centre (one place a frame; the centre is taken
as the nearest mesh within 40 m, since it can lie over water), and the result is kept in
`SweatyBotsPlaces.txt` next to the game, by 10 m cell. Places known to be cut off are not aimed
at from the next match on, and are checked again each match, since new links can join them (the
check cannot run in time for the match it is made in: the bots are launched before the ring's
mesh is finished). Copy the file to a server with the DLL.
