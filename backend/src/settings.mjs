// settings.json: ports, your game servers and their secrets, matchmaking modes, news, admin key.
// Created on first start with fresh random secrets; edit it (or use manage.mjs) and restart, or let the admin API
// change it live.
import { readFileSync, writeFileSync, renameSync, existsSync, mkdirSync } from 'node:fs';
import { dirname } from 'node:path';
import { newSecret } from './util.mjs';

// The game's own matchmaking configs (names, team sizes, game mode classes and maps are what the game expects).
// "restricted" = custom matches (Create / Join a match with a code).
const br = (name, display, team, order, restricted = false) => ({ name, display, type: 'BattleRoyale', teamSize: team, order, restricted,
    gameMode: 'SheikGameModeBR_BP_C', map: 'Island_P_2', teams: ['solo', 'duos', 'trios', 'quads'][team - 1], enabled: true });
export const DEFAULT_MODES = [
    br('battleroyale-solo', 'Solo', 1, 0), br('battleroyale-duo', 'Duos', 2, 1), br('battleroyale-trio', 'Trios', 3, 2), br('battleroyale-quad', 'Quads', 4, 3),
    br('battleroyale-solo-restricted', 'Solos', 1, 0, true), br('battleroyale-duo-restricted', 'Duos', 2, 1, true),
    br('battleroyale-trio-restricted', 'Trios', 3, 2, true), br('battleroyale-quad-restricted', 'Squads', 4, 3, true),
    { name: 'playground-playground', display: 'Playground', type: 'Playground', teamSize: 4, order: 4, restricted: false,
      gameMode: 'SheikGameModePlayground_BP_C', map: 'Playground_P', teams: 'any', enabled: true, timeout: 600 },
    // The extra modes the official servers run, ready to switch on (Matchmaking page) - off until the host wants them.
    // Deathmatch / Possession: a Solos match with Server.dll's Deathmatch=1 / Possession=1 (respawns; a dead player
    // comes back as someone else). Snowball Fight: the game's own snowball mode on the island (Server.dll GameMode 5).
    { ...br('deathmatch-solo', 'Deathmatch', 1, 5), enabled: false },
    { ...br('possession-solo', 'Possession', 1, 6), enabled: false },
    { name: 'snowballfight-solo', display: 'Snowball Fight', type: 'SnowballFight', teamSize: 1, order: 7, restricted: false,
      gameMode: 'SheikGameModeSnowballFight_BP_C', map: 'Island_P_2', teams: 'solo', enabled: false, timeout: 300 },
];

export function loadSettings(file) {
    let s = {};
    const fresh = !existsSync(file);
    if (!fresh) s = JSON.parse(readFileSync(file, 'utf8'));
    const out = {
        gamePort: 9977,                 // game API + game-server API (HTTP and Socket.IO)
        launcherPort: 7778,             // launcher service (WebSocket)
        adminPort: 7790,                // admin API, 127.0.0.1 only
        adminKeyRequired: 'when-live',  // 'when-live': the panel needs adminKey once other machines can reach the backend; 'always'
        bind: '0.0.0.0',
        publicGameUrl: '',              // set when players reach the game API through a proxy (https://...)
        publicLauncherUrl: '',          // the same for the launcher service (wss://...); empty = ws://<address players used>:launcherPort
        trustProxy: false,              // true only behind your own reverse proxy (X-Forwarded-For / -Proto)
        allowGameOnlyGuests: true,      // players without a launcher account may sign in from the game (name not taken)
        regionName: 'Home',
        matchTarget: 30,                // players per match (people + bots) for servers whose own MatchTarget is 0
        weather: { cycle: false, show: 0, rain: 0 },   // live for every server: cycle on, one weather (0 = cycle), rain strength
        modes: DEFAULT_MODES,
        servers: [],                    // { id, name, ip, port, secret, modes: [...], region, maxPlayers, options: { WarmSpare, SpawnBot, ... } }
        news: [],                       // { id, title, message, priority, start }
        entitlements: [],               // item ids every player owns (from YOUR game's data)
        storeCategories: [],
        ...s,
    };
    // Modes added in a newer version join an older settings.json (switched off where the default is off).
    const known = new Set((out.modes ?? []).map(m => m.name));
    const added = DEFAULT_MODES.filter(m => !known.has(m.name));
    if (added.length) out.modes = [...out.modes, ...added.map(m => ({ ...m }))];
    out.adminKey ||= newSecret();
    for (const sv of out.servers) sv.secret ||= newSecret();
    if (fresh || added.length || out.adminKey !== s.adminKey || out.servers.some((sv, i) => sv.secret !== s.servers?.[i]?.secret)) saveSettings(file, out);
    return out;
}

export function saveSettings(file, settings) {
    mkdirSync(dirname(file), { recursive: true });
    writeFileSync(file + '.tmp', JSON.stringify(settings, null, 2));
    renameSync(file + '.tmp', file);
}
