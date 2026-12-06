// Game-server options: what each of your servers does in a match. Server.dll reads them from its Config.<mode>.ini
// ([Game Settings]); the admin panel stores them per server in settings.json and writes the whole Config file for you.
// A server and its warm spare share one Config file, so they always share these options.
//
// Every option: key (the ini key Server.dll reads), group, label, kind ('number' | 'switch' | 'pick'), default,
// optional min/max (numbers), options (picks), battleRoyale (only shown for Battle Royale servers), about (help text).

export const OPTION_GROUPS = [
    { id: 'custom', title: 'Custom matches', about: 'What a match gets unless its host chose otherwise.' },
    { id: 'bots', title: 'Bots', about: 'Whether matches have bots, how many, and how they play.' },
    { id: 'match', title: 'Match', about: 'How a match fills and when the barge leaves.' },
    { id: 'late', title: 'Joining a running match', about: 'Players who join after launch take over a bot.' },
    { id: 'players', title: 'Player safety', about: 'Removing broken, crashed or stuck players.' },
    { id: 'speed', title: 'Speed and memory', about: 'Shorter waits between matches, less RAM.' },
    { id: 'weather', title: 'Weather', about: 'Day, night, rain and snow during a match.' },
];

const n = (key, group, label, def, min, max, about, battleRoyale = true) => ({ key, group, label, kind: 'number', def, min, max, about, battleRoyale });
const sw = (key, group, label, def, about, battleRoyale = true) => ({ key, group, label, kind: 'switch', def, about, battleRoyale });

export const SERVER_OPTIONS = [
    // ---- match ----
    // One choice for bots (12-06: "Bots per match" 0 still filled matches, because filling was a second switch that won).
    // The two ini keys Server.dll reads for it, SpawnBot and DynamicBots, are written from this one (botLines).
    { key: 'BotMode', group: 'bots', label: 'Bots in a match', kind: 'pick', def: 1, battleRoyale: false, options: ['No bots', 'Fill the match with bots', 'A fixed number of bots'],
      about: 'No bots: real players only - a match then needs at least two players (two teams in team modes), or it ends as soon as it starts. Fill: bots make up the numbers and step aside for real players (Battle Royale).' },
    { ...n('MatchTarget', 'bots', 'Fill up to (people + bots)', 0, 0, 40, '0 = the community-wide number on the Settings page.'), showIf: ['BotMode', 1] },
    { ...n('SpawnBot', 'bots', 'How many bots', 10, 0, 60, 'Every match gets this many, whoever joins.', false), showIf: ['BotMode', 2] },
    sw('BotTeams', 'bots', 'Bots join teams', true, 'In Duos, Trios and Squads bots form teams, so one real party still gets a match.'),
    n('WaitingCountdown', 'match', 'Barge countdown (seconds)', 120, 30, 600, 'How long the barge waits for players before launching.'),
    sw('LaunchWhenFull', 'match', 'Launch early when full', true, 'A full lobby (bots included) launches 10 seconds later instead of waiting out the countdown.'),
    n('EmptyMatchRestartSec', 'match', 'Restart an empty match after (seconds)', 45, 0, 600, 'When every real player has left, the server restarts for a fresh lobby after this long. 0 = never.'),

    // ---- custom-match servers only (kept here, never in the ini: the match itself carries them) ----
    { ...n('CustomMaxPlayers', 'custom', 'Players per custom match', 40, 2, 40, 'Real players allowed in.'), custom: true },
    { ...n('CustomBots', 'custom', 'Bots per custom match', 0, 0, 38, 'On top of the players. Players and bots together never pass 40.'), custom: true },

    // ---- late joins ----
    sw('JoinTakeover', 'late', 'Late joiners take over a bot', true, 'Someone joining a match in progress becomes one of its living bots. Off = a started match takes nobody new.'),
    n('JoinTakeoverMaxPlayers', 'late', 'Stop late joins at this many people', 0, 0, 40, '0 = no limit besides the free bots.'),
    n('JoinTakeoverMaxRing', 'late', 'Stop late joins at ring', 7, 0, 16, '0 = late joins stay open all match.'),

    // ---- bots ----
    sw('SweatyBots', 'bots', 'Smarter bots', true, 'Bots ride the barge, loot, use the roads and springboards, stay out of water and the storm. Never moved near a real player.'),
    sw('SweatyBotsFight', 'bots', 'Smarter bots hunt players', true, 'Once geared up, bots look for fights. Off = they loot and roam only.'),
    n('SweatyBotsChaseRangeM', 'bots', 'Chase range (metres)', 0, 0, 5000, 'How far a bot follows a target. 0 = no limit.'),
    n('SweatyBotsDodgeChance', 'bots', 'Dodge chance (%)', 20, 0, 100, 'How often a bot rolls away after a blocked or missed attack.'),
    sw('SweatyBotsClimb', 'bots', 'Bots climb', true, 'Bots climb walls and buildings.'),

    // ---- player safety ----
    sw('OutfitCheck', 'players', 'Remove invisible players', true, 'A player whose character never got a body is removed, with the reason shown to them.', false),
    n('OutfitGraceSec', 'players', 'Invisible player grace (seconds)', 30, 5, 300, 'Time to load properly before that check removes someone.', false),
    sw('KickNoClothing', 'players', 'Remove players with no clothing', false, 'Leave off: brand-new accounts wear nothing yet and are still visible.', false),
    n('DeadConnectionSec', 'players', 'Remove frozen players after (seconds)', 30, 0, 600, 'A game that sent nothing for this long is removed with its character. 0 = never.', false),
    n('LoadingGraceSec', 'players', 'Loading time allowed (seconds)', 180, 0, 600, 'Slow PCs still loading into the match get this long instead. 0 = same as above.', false),
    n('LoadingHoldSec', 'players', 'Barge waits for a loading player (seconds)', 60, 0, 300, 'The barge holds its launch while someone who just joined is loading, up to this long.'),
    sw('CannonWatchdog', 'players', 'Unstick the barge cannon', true, 'A player stuck in the cannon because their launcher left or crashed gets control, then is launched.'),
    n('CannonWaitSec', 'players', 'Launch a stuck player after (seconds)', 12, 5, 120, ''),
    n('CannonMaxSec', 'players', 'Launch anyone left in the cannon after (seconds)', 60, 20, 600, 'Counted from the barge launch.'),

    // ---- speed and memory ----
    sw('WarmSpare', 'speed', 'Warm spare server', true, 'A second server of this mode waits ready on port + 100. When a match ends, players go straight into it while this one restarts. About 2 GB more RAM.'),
    sw('Continuity', 'speed', 'Next match without restarting', false, 'The next match starts in the same server process: the lobby opens sooner and nothing reloads. Falls back to a normal restart if a step fails.'),
    n('ContinuityTriggerSec', 'speed', 'Results screen (seconds)', 8, 1, 60, 'With the option above: how long the results stay before the next match loads.'),
    sw('SlimMemory', 'speed', 'Memory saving', true, 'Frees graphics and sound data a server never uses (about 2 GB less per server).', false),
    n('KeepMemoryWarmSec', 'speed', 'Keep memory warm (seconds)', 120, 0, 3600, 'While empty, the server touches its memory this often so the first join does not wait on the disk. 0 = off.', false),
    sw('FastObjectScan', 'speed', 'Fast object searches', true, 'Skips unchanged objects in the server\'s regular sweeps (stops short freezes on slower machines).', false),
    sw('AsyncJoinChecks', 'speed', 'Join checks in the background', true, 'Checks for a joining player run without pausing the match.', false),

    // ---- weather ----
    sw('WeatherZones', 'weather', 'Weather cycle', false, 'Day to night over a match, a rain or snow front in most matches, lamps on at night. On here, or for every server in Settings.'),
    { key: 'WeatherShow', group: 'weather', label: 'Weather to show', kind: 'pick', def: 0, battleRoyale: true, about: 'The normal cycle, or one weather all match long.',
      options: ['Normal cycle', 'Day', 'Sunrise', 'Sunset', 'Night', 'Rain', 'Snow', 'Sunrise with rain', 'Sunrise with snow', 'Sunset with rain', 'Sunset with snow', 'Night with rain', 'Night with snow'] },
    { key: 'WeatherRain', group: 'weather', label: 'Rain and snow strength', kind: 'pick', def: 0, battleRoyale: true, about: '',
      options: ['Random each match', 'Light', 'Normal', 'Downpour'] },
];

const BY_KEY = new Map(SERVER_OPTIONS.map(o => [o.key, o]));
// Letters Server.dll takes for "one weather" in the heartbeat reply, by WeatherShow number (0 = the cycle).
export const WEATHER_LETTERS = ['', 'D', 'A', 'T', 'N', 'R', 'S', 'B', 'C', 'E', 'F', 'G', 'M'];

/** One value checked against its option; undefined = not valid (the caller refuses it). */
export function checkOption(key, value) {
    const o = BY_KEY.get(key);
    if (key === 'DynamicBots') return typeof value === 'boolean' ? value : undefined;   // older name for the bot choice
    if (!o) return undefined;
    if (o.kind === 'switch') return typeof value === 'boolean' ? value : undefined;
    const v = Number(value);
    if (!Number.isInteger(v)) return undefined;
    if (o.kind === 'pick') return v >= 0 && v < o.options.length ? v : undefined;
    return v >= o.min && v <= o.max ? v : undefined;
}

/** Validates a whole { key: value } object. Returns { values } or { error }. Unknown keys are an error. */
export function checkOptions(input) {
    if (!input || typeof input !== 'object' || Array.isArray(input)) return { error: 'options must be an object' };
    const values = {};
    for (const [k, v] of Object.entries(input)) {
        const c = checkOption(k, v);
        if (c === undefined) return { error: `Bad value for ${k}` };
        values[k] = c;
    }
    return { values };
}

/** A server's effective options: its saved values over the defaults. */
export const optionsOf = sv => ({ ...Object.fromEntries(SERVER_OPTIONS.map(o => [o.key, sv.options?.[o.key] ?? o.def])), BotMode: botModeOf(sv) });
// Settings saved before the one bot choice: filling on = fill; off = the fixed number, or none.
const botModeOf = ({ options: o, modes }) => o?.BotMode ?? (o?.DynamicBots === false || !isBattleRoyale(modes?.[0]) ? (o?.SpawnBot > 0 ? 2 : 0) : 1);
const botLines = (o, br) => [`SpawnBot=${o.BotMode === 2 ? o.SpawnBot : 0}`, ...(br ? [`DynamicBots=${o.BotMode === 1}`, `MatchTarget=${o.BotMode === 1 ? o.MatchTarget : 0}`] : [])];

// The game's mode number for a matchmaking config (what Server.dll's GameMode= means).
const GAME_MODE = { 'battleroyale-solo': 1, 'battleroyale-duo': 2, 'battleroyale-trio': 3, 'battleroyale-quad': 4, 'playground-playground': 0,
    'deathmatch-solo': 1, 'possession-solo': 1, 'snowballfight-solo': 5 };
export const gameModeOf = mode => GAME_MODE[String(mode).replace(/-restricted$/, '')] ?? 1;
// The file name the server kit's supervisor looks for, per mode.
const FILE = { 'battleroyale-solo': 'solo', 'battleroyale-duo': 'duos', 'battleroyale-trio': 'trios', 'battleroyale-quad': 'squads', 'playground-playground': 'playground',
    'deathmatch-solo': 'deathmatch', 'possession-solo': 'possession', 'snowballfight-solo': 'snowball' };
// The box's supervisor names its servers <key>-<n>; the key is also what the Matchmaking switches turn on and off.
export const modeKey = mode => /-restricted$/.test(String(mode)) ? 'custom' : FILE[String(mode).replace(/-restricted$/, '')] ?? 'solo';
// Where a new server for a mode goes by default (warm spares are +100): the official ports, then the next free one.
export const DEFAULT_PORT = { solo: 7777, playground: 7778, duos: 7779, trios: 7780, squads: 7781, deathmatch: 7782, possession: 7783, snowball: 7784, custom: 7785 };
export const configFileName = mode => `Config.${modeKey(mode)}.ini`;
// Battle-royale style: a barge, a match, then the server restarts for the next one (Deathmatch / Possession / Snowball too).
export const isBattleRoyale = mode => /^(battleroyale|deathmatch|possession|snowballfight)-/.test(String(mode));
export const SPARE_OFFSET = 100;   // the server kit's supervisor starts a warm spare on port + 100

/** The complete Config.<mode>.ini for one server (and its warm spare). backendUrl as players' servers reach it. */
export function configFile(sv, backendUrl) {
    const mode = sv.modes?.[0] ?? 'battleroyale-solo';
    const br = isBattleRoyale(mode);
    const o = optionsOf(sv);
    const lines = [
        `; ${sv.name} - written by the admin panel. Edit the options in the panel and copy this file again,`,
        '; or edit it here (the panel does not read it back).',
        '[Server Settings]',
        `Name=${sv.id}`,
        `Port=${sv.port}`,
        `Auto Restarts=${br ? 'true' : 'false'}`,
        `BackendUrl=${backendUrl}`,
        `PublicIp=${sv.ip}`,
        `BackendSecret=${sv.secret}`,
        '',
        '[Game Settings]',
        `GameMode=${gameModeOf(mode)}`,
        `MaxMatchPlayers=${sv.maxPlayers ?? 40}`,
        'PlaygroundTeamSize=0',
        ...(mode === 'deathmatch-solo' ? ['Deathmatch=1'] : []),
        ...(mode === 'possession-solo' ? ['Possession=1'] : []),
    ];
    lines.push(...botLines(o, br));
    for (const opt of SERVER_OPTIONS) {
        if (opt.custom || ['BotMode', 'SpawnBot', 'MatchTarget'].includes(opt.key)) continue;
        if (opt.battleRoyale && !br) continue;
        if (opt.key === 'WaitingCountdown' && !br) continue;
        const v = o[opt.key];
        lines.push(`${opt.key}=${typeof v === 'boolean' ? (v ? 'true' : 'false') : v}`);
    }
    if (!br) lines.push('WaitingCountdown=600');
    return lines.join('\r\n') + '\r\n';
}
