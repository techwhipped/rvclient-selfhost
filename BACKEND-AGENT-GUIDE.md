# Backend agent guide

This guide describes everything a backend must do so that the Rumbleverse game (with `Client.dll`), the rVclient
launcher and the rVclient game-server kit work with it. It describes **contracts** (who calls what, with which
fields, expecting which answer), not an implementation: use any language and design you like.

`backend/` in this repository is a small working reference backend built from this guide. Read it, run it, or ignore
it and build your own. Either way, `conformance/` is the final word: run it after every milestone.

```
node conformance/run.mjs --game <game API url> --launcher <launcher ws url> --milestone <A|B|C|D> \
    [--server-ip <ip> --server-port <port> --secret <secret> --config <matchmaking config>]
```

## 0. What you build

| Part | Protocol | Used by |
|---|---|---|
| **Game API** | HTTP/1.1 JSON **and** Socket.IO (Engine.IO v3, WebSocket transport only) on the same port | the game + `Client.dll` |
| **Launcher service** | WebSocket, one JSON object per text frame (max 128 KB), protocol version 2 | the launcher |
| **Game-server API** | HTTP/1.1 POST, JSON, **plain http** (no TLS: keep it on a private network or a path you trust) | game servers (`Server.dll`) |

The game-server API can share the game API's port. You also need a **server list**: for each game server its
`ip`, `port`, `secret` (a long random string you generate), the matchmaking config(s) it serves and a region. A
static file is enough.

## 1. Point everything at it

- **Launcher:** build it with your addresses: `-p:RVBackendUrl=wss://your.host` (launcher service) and
  `-p:RVGameApiUrl=https://your.host` (game API). See `SELF-HOSTING.md`. The launcher starts the game with
  `-RVCozmoUrl=<game API URL>` and `-RVLauncherUrl=<launcher service URL>`.
- **Game API URL rules (Client.dll):** at most **35 characters**; `https://` anywhere, or `http://` only to a
  private address (LAN, loopback, CGNAT 100.64/10) or the configured game-server host; no user, password, query or
  path. A URL that breaks a rule is ignored (the game can't reach any backend).
- **Game servers:** each `Config.<mode>.ini` has `BackendUrl` (your game-server API, `http://` only), `PublicIp`
  (the address players connect to), `Port`, and `BackendSecret` (the server's secret from your list).

## 2. Conventions

**Game API (HTTP)**
- Routes are `POST` with a JSON body unless marked `GET`. The game adds a **trailing slash**
  (`/accounts/authenticate-guest/`): treat `/x` and `/x/` the same.
- After sign-in the game sends `Authorization: Token <token>`. Refuse signed-in routes without a valid token.
- Replies are JSON objects with `"success": true, "error": ""`; on failure `"success": false` and a readable
  `"error"`. The game also calls optional services (telemetry, purchases, leaderboards, touch); answering a route
  you don't implement with `{"success":true,"error":""}` is the safe default.

**Game-server API:** Server.dll searches the raw reply text for `"success":true`, `"allowed":true` and
`"allowed":false` **with no space after the colon**. Send compact JSON (e.g. `JSON.stringify` without indentation).
Every request carries `ip`, `port` and `secret`.

**Launcher service:** `{"type": "...", ...}` objects. Answer a message type you don't support with
`{"type":"error","error":"Unavailable"}`; never close the connection for it.

## 3. Milestone A: sign in and reach the main menu

**Done when:** `--milestone A` passes and a player starting the game through your launcher lands in the main menu.

### 3.1 Login bootstrap (before sign-in, no token)

`POST /login/get-preauth-info`

| Reply field | Value |
|---|---|
| `allow` | `true` (false = maintenance: the game shows `message`) |
| `message` | `""` or your maintenance text |
| `restapi_url`, `messageapi_url` | your game API base URL: the game uses these for **every** later call |
| `public_ip` | the caller's address as you see it |
| `seconds` | server clock, Unix seconds. **Use `1665792000`**: the client's season logic is keyed to it |
| `api_key`, `data_encryption_key`, `dedicated_server_key` | any string / `""` |
| `iso` | a country code, e.g. `"US"` |
| `encryption_enabled`, `use_redirect` | `false` |

`POST /login/get-login-ticket` -> `{ ticket_index: 1, serving_index: 1, polling_interval: 1 }`
(`serving_index >= ticket_index` = no queue).

### 3.2 Sign-in

`POST /accounts/authenticate-guest`, body `{ guest_name, guest_id }`.

`guest_name` is `<name>` optionally followed by `#`-separated tags that Client.dll adds:
- `#rvt:<token>`: the launcher token your launcher service issued at `register`/`login`. **Use it to sign the
  player in as that launcher account** (same name, same friends, same party). This is how the launcher and the game
  become one player.
- `#rvk:<key>`: a per-PC key. Use it however you like (or ignore it).

Strip the tags before using the name. Design **your own** rules for claiming and protecting names. Reply:

| Field | Value |
|---|---|
| `cozmo_id` | your stable player id (string) |
| `token` | session token; comes back as `Authorization: Token <token>` |
| `username` | display name |
| `login_session_id` | any id for this session |
| `dev_name`, `eas_name`, `psn_name`, `xbl_name`, `nn_name` | the display name again (the game builds its profile from these) |
| `last_login` | ISO timestamp |
| `enable_telemetry`, `enable_heartbeat` | `true` |
| `telemetry_filter_list` | `[]` |
| `allow` | `true`; `is_redirected` `false`; `message` `""` |

`POST /accounts/authenticate-platform-token` (token in the header): same reply, for resuming a session.

### 3.3 Account basics

| Route | Reply |
|---|---|
| `/accounts/get-required-legal-docs` | `{ legal_docs: [] }` (empty = nothing to accept) |
| `/accounts/accept-legal-doc`, `/accounts/clear-accepted-legal-docs` | success |
| `/accounts/get-account-info` | `{ account: { id, username, dev_name, eas_name, ... } }` |
| `/accounts/get-accounts-info` (body `{ player_ids }`) | `{ accounts: [ ... ] }` |
| `/accounts/get-blocked-players`, `/accounts/block-player`, `/accounts/unblock-player` | your block list (`{ blocked_players: [] }` works) |
| `/version/version` | `{ version: "1.59.1" }` |
| `GET /health` | `200` |

### 3.4 What the player owns

- `/entitlements/query-entitlements` -> `{ entitlements: [ { id, name, item_id, name_space, status, consumable,
  consumed_count, remaining_count, start_date, end_date, player_id, source_id, source_type, is_exclusive } ] }`.
  Returning every cosmetic as owned ("unlock all") is the simplest choice. Item ids come from **your own** game's data.
- `/store/query-categories` -> `{ categories: [ { category_name, enabled, description } ] }`. `description` is a
  **JSON string** holding `Type: "Store"` plus exactly `Num_Slots`, `Expiration_Date`, `Ui_Treatment`,
  `Release_Date`, `Notification_Id`, `Ui_Order`. Dates look like `2025.12.31-00.00.00`. An empty list works.
- `/entitlements/get-coin-balance` (body `{platform}`) -> `{ count, itemized_coin_info: { debt, complimentary, earned, platforms: [] } }`.
  `/store/query-offers-by-filter`, `/store/query-offers-by-id`, `/purchase/*`: success with empty lists if you have no store.

### 3.5 Player data

- `/playerdata/list-types` -> `{ types: [...] }`, including at least `LocalStorage`, `RemoteStorage`,
  `CharacterProfile`, `SeenItems`, `TitleCardLoadoutIds`, plus any type the player uploaded.
- `/playerdata/download-player-data`, body `{ items: [ { type, id } ] }` -> `{ items: [ { id, type, data,
  last_update, nested } ] }`, one per requested item. **Keys must be lowercase** (PascalCase reads as empty and signs
  the player out). `data` is a **JSON string**: return what the player last uploaded, or a starting document.
  The game asks for `playerData`, `characterProfile`, `characterSavedLoadouts`, `recentPlayers`, `seenItems`, `repsTracking`,
  `titleCardLoadout`, then `repsTracking` again with the player's id. **`repsTracking` must list the challenges**
  (`VERSION,1|<rep>,<stat>,0,0|...`): an empty list stops the menu loading right there (no owned items, no character).
  Working starting documents: `backend/defaults/player-data.json`; a host overrides any type with
  `<data folder>/player-data-defaults.json`.
- `/playerdata/upload-player-data`, body `{ items: [ { type, id, data, nested } ] }`: store per player and type;
  reply success.

### 3.6 Title storage (news tiles, notices)

- `/titlestorage/list-files` -> `{ files: [ { filename, filehash, size, storage: "remote" } ] }`. `filehash` = MD5
  hex of the bytes.
- `/titlestorage/get-file-url`, body `{ filename }` -> `{ url, size }` (`size` as a string). **No `filehash`** here.
- `GET <url>` returns the bytes and supports `Range` (`206 Partial Content`).
- The files are yours (art you made, or content from **your own** game copy). An empty list works.

### 3.7 Presence and stats

- `/playerpresence/set-presence`, body `{ presence: { state, game_session_id, game_data, has_voice_support,
  is_joinable } }` -> success. Tell the player's friends with `presence_updated` on `/friends`.
- `/playerpresence/get-presence`, body `{ player_ids }` -> `{ player_presence_list: [ { player_id, last_update,
  presence } ] }` (`state` `"OFFLINE"` for unknown players). `/playerpresence/touch-presence` -> success.
- `/stats/get-stats`, body `{ stat_names, stat_fields, player_ids, default_value }` -> `{ stat_names, stat_fields,
  stat_items }`. `stat_items` is a **JSON string** of rows `[player_id, [value per field] per stat name]`.
  `default_value` everywhere works.
- `/stats/update-stats`, `/telemetry/post-events`, `/touch/touch`, `/test/ping`: success.

### 3.8 Socket.IO (the game's live channel)

The game opens `GET /socket.io/?EIO=3&transport=websocket` with its `Authorization` header and joins `/party`,
`/friends`, `/matchmaking` and `/messages`.

| Frame | Meaning |
|---|---|
| `0{"sid":"...","upgrades":[],"pingInterval":25000,"pingTimeout":60000}` | you send it first |
| `2` -> `3` | ping -> pong |
| `40/party` -> `40/party` | namespace connect and your answer (also accept `40/party,`) |
| `42/party,7["invite_player","{\"invite_player_id\":\"...\"}"]` | an event with ack id 7. **The payload is JSON inside a string** |
| `43/party,7["{\"success\":true,...}"]` | your ack: again JSON inside a string |
| `42/party,["leader_changed","{...}"]` | a push from you |

**On `/party` connect:** if the player has no party, create a solo party (`max_players` 4) and push
`leader_changed {party_id, player_id: <them>}`. If they have one, replay it (`player_joined` for each other member,
then `leader_changed`). Without this the Play button never works.

## 4. Milestone B: friends and parties

### 4.1 Friends in the game (HTTP, target = `player_id`)

| Route | Reply |
|---|---|
| `/friends/get-friends` | `{ friends: [account], sent_requests: [account], received_requests: [account] }` |
| `/friends/get-friend-requests`, `/friends/get-outgoing-friend-requests` | a **bare JSON array** of accounts (not an object) |
| `/friends/send-request` `{player_id}` | success; the target gets `friend_request_received` on `/friends` |
| `/friends/accept-request` `{player_id}` | success; both get `friends_list_updated` |
| `/friends/decline-request`, `/friends/remove-friend` `{player_id}` | success; both get `friends_list_updated` / `friend_removed` |

Accept the older names `send-friend-request` / `accept-friend-request` / `decline-friend-request` too. An *account*
is `{ id, username, dev_name, eas_name, ... }` as in `get-account-info`. Push `friends_list_updated {}` on
`/friends` when a player connects there, and again a few seconds later (the game may not be listening yet).

### 4.2 Parties in the game (Socket.IO `/party`)

A party: `{ party_id, leader_id, max_players, members: [member] }`; a member: `{ party_id, player_id, slot,
player_metadata (string), player_data (object) }`.

| Event (player -> you) | Ack | Pushes |
|---|---|---|
| `create_party {max_players: 1-4}` | the party | `leader_changed` |
| `invite_player {invite_player_id}` | success | the target: `player_invited {party_id, from_player_id, ...}` |
| `join_party {party_id, player_metadata?, player_data?}` | the party (only with a pending invite, else `success:false`) | others: `player_joined <member>`; newcomer: `leader_changed` + `player_joined` per member |
| `leave_party {}` | success | others: `player_left <member>`; a new leader if needed |
| `kick_player {kick_player_id}` (leader) | success | `player_kicked`, `leader_changed` |
| `change_leader {player_id}` (leader) | success | everyone: `leader_changed {party_id, player_id}` |
| `update_member_data {player_metadata?, player_data?, to_player_id?}` | success | `member_data_updated <member>` |
| `send_party_message {content}` | success | `broadcast_message {party_id, from_player_id, content}` |
| `game_session_connection_info {connection_info}` (leader) | success | `game_session_connection_info {party_id, from_player_id, connection_info}` |
| `matchmaking_started {matchmaking_config, ticket_id, restricted_game_code}` / `matchmaking_stopped` (leader) | success | the same event to the members |
| `request_join_party {party_id}` | success | the leader: `join_requested` |

`/messages`: `send_player_message {to_player_id, message}` -> success, and the target gets `message_received`.
Re-push a pending `player_invited` a few times over the first minute (the target's game may still be loading).
Invites expire (two minutes is fine).

### 4.3 The launcher service

On connect send `{"type":"hello","protocol":2}`. Then:

| Launcher -> you | You -> launcher |
|---|---|
| `register {username, pc, machine, version}` | `register_ok {id, username, token}` (or `register_error {error}`), then `server_catalog {servers}` |
| `login {username, token, pc, machine, version}` | `login_ok {id, username}` (or `login_unknown {username}` / `auth_error {error}`), then `server_catalog`, friends and party |
| `change_username {username}` | `username_changed {username}` or `username_change_error {error}` |
| `send_friend_request {username}` | `friend_request_sent`; the target gets `pending_requests {requests: [{id, username}]}` |
| `accept_friend_request {id}` / `decline_friend_request {id}` / `remove_friend {id}` | `friend_accepted` / ... and `friends_list {friends: [{id, username, online}]}` to both |
| `get_friends`, `get_online_friends` | `friends_list`; `friend_status {id, username, online}` when a friend comes or goes |
| `get_news` | `news {items: [{id, title, message, color, priority, start, updated}]}`; `priority` is `ESNP_High`, `ESNP_Medium` or `ESNP_Low`, `start` an ISO date |
| (you, any time) | `force_disconnect {reason}` |

- **Launcher account ids are integers** (the launcher reads them as 32-bit ints). The game-side `cozmo_id` is a
  separate string id for the same player.
- Fields the launcher requires (a missing one breaks the message): `register_ok`/`login_ok` `{id, username}` (+
  `token` on `register_ok`); `friends_list.friends[]`, `pending_requests.requests[]` and `online_users.users[]`
  `{id, username}` (+ `online` in `friends_list` and `friend_status`); `friend_accepted {id, username}`;
  `friend_removed {id}`; every error-type message `{error}`; `force_disconnect {reason}`.
- `server_catalog.servers`: `[{ id (string), address ("ip:port"), mode, region, team_size (int) }]`, your servers
  as players should see them.
- The token is a long random secret per account: store only a hash of it.
- **Parties live in the game** (Socket.IO `/party`, 4.2); the launcher keeps no party state. A launcher account
  signed in to the game through `#rvt` (3.2) is one player: same name, same friends.

## 5. Milestone C: matchmaking

| Route | Reply |
|---|---|
| `GET /gamelift/list-matchmaking-configurations` | `{ Configurations: [ { ConfigName, DisplayName, ConfigType, GameProperties: [ {Key:'GameMode',Value}, {Key:'Map',Value}, {Key:'teams',Value}, {Key:'match_config_type',Value} ], DisplayOrder, Enabled, MaxPlayers, MinPlayers, Restricted, TeamSize, Timeout, BackfillToleranceScale, MinStandardDeviation, ClusterBandwidth, CheckNewPlacementsRetriesMax } ] }`: see the mode table below |
| `GET /gamelift/get-regions` | `{ regions: [ { name, display_name, description, enabled } ] }` |
| `/matchmaking/get-region`, `/matchmaking/set-region {region}` | `{ region, regions: [{key, name}] }` |
| `/gamelift/start-matchmaking` | body: `ConfigurationName` (or `MatchConfig`), **`TicketId` (the game makes up its own id)**, `MatchVersion`, `HotfixVersion`, `AllowCrossPlay`, `ClosedPlayersList`, `Players`. Reply `{ TicketId, ticket_id, ticket, MatchmakingTicket }` (ticket and MatchmakingTicket = the same ticket). **Use the game's TicketId verbatim** - it ignores updates for any other id. One ticket for the leader's whole party |
| `/gamelift/describe-matchmaking {ticket_id}` | `{ TicketList: [ticket], ticketList: [ticket] }`: the player's own tickets only |
| `/gamelift/stop-matchmaking {ticket_id}` | success for the player's own ticket (it becomes `CANCELLED`); `success:false` for anyone else's |

Also accept the config name as `match_config`, `configuration_name` or `MatchConfig`.

**The game's modes:**

| ConfigName | Display | Type | GameMode | Map | teams | TeamSize |
|---|---|---|---|---|---|---|
| `battleroyale-solo` / `-duo` / `-trio` / `-quad` | Solo / Duos / Trios / Quads | BattleRoyale | `SheikGameModeBR_BP_C` | `Island_P_2` | solo / duos / trios / quads | 1-4 |
| `battleroyale-solo-restricted` ... `-quad-restricted` (custom matches: `Restricted: true`, `match_config_type: default`) | Solos ... Squads | BattleRoyale | `SheikGameModeBR_BP_C` | `Island_P_2` | as above | 1-4 |
| `playground-playground` (+ GameProperty `mode: playground`, `Timeout: 600`) | Playground | Playground | `SheikGameModePlayground_BP_C` | `Playground_P` | any | 4 |

Public modes use `match_config_type: excluded`. A Playground server has no barge (`launchIn` 0, `flow` 0).

A **ticket** (AWS GameLift shape, PascalCase):

```
{ TicketId, ConfigurationName, Status, StatusReason, StatusMessage, StartTime, EndTime, EstimatedWaitTime,
  Players: [ { PlayerId, PlayerAttributes: {}, LatencyInMs: {}, DtlsKey: "" } ],
  GameSessionConnectionInfo: { GameSessionArn, DnsName, IpAddress, Port, EstimatedWaitTime,
                               MatchedPlayerSessions: [ { PlayerId, PlayerSessionId } ] } }
```

- **Every field, every time, with the right type** - the game reads them with no null checks; a missing key or a
  bad date fails with `MM-10-1`. Echo `MatchVersion`, `HotfixVersion`, `AllowCrossPlay`, `ClosedPlayersList` from the
  request; `EndTime` is `1970-01-01T00:00:00Z` until the ticket ends; `EstimatedWaitTime` a number (5000 works).
- **Status:** `QUEUED` -> `SEARCHING` -> `COMPLETED` (or `FAILED` / `CANCELLED` / `TIMED_OUT`).
- Complete a ticket on a server that serves its config, is fresh (heartbeat in the last ~15 s), joinable, and has
  room for the whole party. Fill `GameSessionConnectionInfo` with that server's `PublicIp` and `Port`, and one
  `PlayerSessionId` per player.
- Push `matchmaking_updated <ticket>` on `/matchmaking` to every player on the ticket whenever it changes.
- Changing a party's members cancels its pending tickets.
- **Launcher:** `get_queue_status` -> `queue_status {...}` (players waiting per mode is enough);
  `get_server_status` -> `server_status {servers: [...]}`, one row per server: `{ name, label, status ("online" |
  "offline" | "off"), ip, port, configs: [config names], region, region_name, players, in_match, lobby_open,
  direct_join (true only for Playground), hosted: "official", flex: false, team_size: null, launch_in }`.

## 6. Milestone D: your game servers

All are plain-http POSTs with `ip`, `port`, `secret`; refuse anything not on your list or with the wrong secret.

| Route | Request | Reply (compact JSON) |
|---|---|---|
| `/dedicatedserver/heartbeat` (every few s) | `players, gameMode, mode, joinable, flow, launchIn, instance, slots, maxPlayers, joinsOpen, matchId`, ... | `{"success":true}`, or `{"success":false,"error":"..."}` when refused |
| `/dedicatedserver/verify-player` (player joining) | `name, clientIp` | `{"allowed":true}` or `{"allowed":false,"reason":"..."}` |
| `/dedicatedserver/verify-join` (party joining) | `partyId` | `{"allowed":true}` / `{"allowed":false}` |
| `/dedicatedserver/match-stats` (match end) | `humans, bots, match: {key, ended}, players: [{name, placement, left, team, stats}], events: [...]` | any 2xx |

- `flow`: 0 free roam, 1 waiting for players, 2 lobby counting down to launch, 3 match in progress, 4 ending.
  `launchIn`: seconds until the barge launches. Place new tickets on a server that is `joinable` with `flow` 0-2,
  and skip one whose `launchIn` is under ~30 s (players would land on a launching barge).
- Optional heartbeat reply fields, read by exact spelling: `lowPopBots` (bots for a low-population match, 0-40),
  `matchTarget` (players per match, people + bots, used when the server's own `MatchTarget` is 0), `weatherCycle`
  (0/1), `weatherForce` (`""` for the cycle, or one letter: `D` day, `A` sunrise, `T` sunset, `N` night, `R` rain,
  `S` snow, `B`/`C` sunrise with rain/snow, `E`/`F` sunset with rain/snow, `G`/`M` night with rain/snow),
  `weatherRain` (0 random, 1 light, 2 normal, 3 downpour), and while a lobby waits (`flow` 1-2)
  `bargeDemand: {waiting, placed}` (players queued for its mode and players just sent to it - the barge doesn't
  launch on a stall while people are on their way). Leave them out for the server's defaults.
- **Warm spares:** the server kit's supervisor starts a second server of each Battle Royale mode on port + 100 with
  the same Config file (turn off with `WarmSpare=false`). It heartbeats from that port with the same secret, so
  accept `port + 100` as a seat of the same server and place tickets on whichever seat has an open lobby - fill the
  fullest first, so the spare stays empty until its main server is busy with a match.
- **Everything else a server does** (bots, barge countdown, late joins, smarter bots, cannon and loading timers,
  next match without restarting, memory saving, weather) is read from its `Config.<mode>.ini` under
  `[Game Settings]`. `backend/src/server-options.mjs` lists every key with its range and default.
- If your backend can't be reached, `verify-player` lets the player in: don't rely on it as your only check.

## 6b. The rVclient Self-Host launcher finds you

Players on the ready-made **rVclient Self-Host** launcher type your address (or open
`rvclient-selfhost://connect/<address>`). The launcher then fetches `GET <address>/selfhost.json`. It tries https://<address>
first; with no port given it also tries http://<address>:9977. Answer on your game API port:

```json
{ "app": "rvclient-selfhost", "name": "My Community", "launcherUrl": "wss://play.example.com:7778", "gameApiUrl": "https://play.example.com" }
```

- `app` must be exactly `rvclient-selfhost`.
- `launcherUrl` is ws:// or wss://. The launcher accepts plain ws:// only on private / loopback addresses or on the same host
  as the game API.
- `gameApiUrl` is http(s)://, at most 35 characters (the game's limit).
- Addresses on rvclient.com are refused.
- The launcher sends the PC id and device key as HMAC-SHA256(value, <gameApiUrl host:port, lower case>), hex. The
  self-host Client.dll's `#rvk:` tag uses the same derivation, so the two match.

## 7. Optional features

Everything here can come later; the launcher hides what you don't answer (send `{"type":"error","error":"Unavailable"}`).

- **News** (`get_news`) and **server list details** (`server_status`).
- **Profiles and stats in the launcher:** `get_player_stats`, `get_stats_leaderboard`, `search_players`,
  `get_profile_options`, `set_profile_look`.
- **Match history:** `get_matches`, `get_match` (from `match-stats`).
- **Region preferences:** `get_region`, `set_region`, `region_pings`, `server_pings`.
- **Auto-queue:** `auto_queue`, `auto_queue_cancel`.
- **Custom matches** (private matches with a 6-digit code). Leave these out and the launcher hides its Custom match page.
  - Launcher: `get_custom` -> `custom {state: none|off|offline|busy|ready, modes: [{id, label, teamSize}], defaults:
    {maxPlayers, bots}, mine: null or {code, mode, label, state: preparing|lobby|inmatch|offline, players, maxPlayers,
    bots}}` (only the asking player's own match: never anyone else's code). `custom_create {mode, code ('' = pick one),
    maxPlayers, bots, countdown}` -> `custom_created {code, mode}` or `custom_error {error}`, then `custom`.
  - Game: `start-matchmaking` with `CreateRestrictedGameSession: true` + `RestrictedSessionGameCode` creates;
    the code alone joins.
  - Game server (started with `-RVCustomMatch`): its heartbeat carries `custom`, `lobbyTeamSize` and `customCode` (the code
    its lobby is ready for). Answer with `customMatch {code, teamSize, bots, maxPlayers, countdown, launchWhenFull}` while
    it is reserved, send players only once `customCode` matches, and refuse everyone else in verify-player.
    `endCustom: <code>` in the answer ends that match early: its players go back to the menu and the server restarts.
    Only let admins do that.
- **The game's Servers tab** signs in to the launcher service with `login {..., machine: 'rvclient-dll'}`:
  - `get_region` -> `region_info {region: 'auto' | 'preferred' | a key, regions: [{key, name, hosted: 'official'}],
    communityServers: [], privateServers: [], officialOnly: false, requireUpdated: false, hiddenServers: [keys],
    favoriteRegions: [keys], leader: null}`; `set_region {region}`, `set_favorite_order {keys}` and `set_server_hidden
    {key, hidden}` change it and answer with a fresh `region_info`.
  - `get_server_status` on that connection: give each server the tab's own mode name as `name` and `label` (`Solos`,
    `Duos`, `Trios`, `Squads`, `Playground`) and a region key as `region`; leave custom-match servers out.
  - `get_private_servers` -> `private_servers {servers: []}`. `server_pings` / `region_pings` need no answer.
- **Private servers:** the `private_*` messages.
- **Support tickets:** `support_ticket`, `bug_ticket`, `get_tickets`, `report_player`.

## 8. Rules for agents (and humans)

- Never put game files or game-derived data in your repository or packages; read them at runtime from the user's own
  game copy if you need them.
- Generate fresh secrets (server secrets, token-signing keys) for each installation; keep them out of git.
- Store launcher tokens and session tokens hashed; compare them in constant time.
- Limit everything a player can repeat (sign-ins, registrations, friend requests, invites, messages, matchmaking)
  per account and per address, and cap the size of every request body and frame.
- Validate every field: types, lengths, ids that exist, and that the player may act on them (own ticket, own party,
  leader-only actions).
- Run `conformance/` after each milestone; don't change it to make it pass.
- This project is GPL-3.0: keep your changes to this repository's code open, and credit rVclient.
