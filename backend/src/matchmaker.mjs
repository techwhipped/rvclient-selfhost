// Matchmaking tickets in the AWS GameLift shape the game expects. A party queues as one ticket; a ticket completes
// when a server for its mode has room for the whole party.
import { newId, isoNow, text } from './util.mjs';
import { fail, ok } from './http.mjs';
import { join } from 'node:path';
import { loadState, makeSaver } from './persist.mjs';
import { CUSTOM_MODES, cleanCode, codeOk } from './custom.mjs';

const GIVE_UP_MS = 10 * 60_000;
// The game parses every ticket field with no null checks (a missing key or a bad date = MM-10-1): always send them all.
const EPOCH = '1970-01-01T00:00:00Z';
const OPEN = new Set(['QUEUED', 'SEARCHING']);

export function makeMatchmaker({ settings, fleet, groups, realtime, limits, log, events = { add() {} }, dataDir = null, custom = null, nameOf = () => '', prefsOf = () => null, joinAddress = (pid, ip) => ip }) {
    const tickets = new Map();   // TicketId -> ticket
    // Kept in <data>/tickets.json: a backend restart (an update, or the OS restarting services) keeps everyone's search -
    // the same ticket id, still searching, its 10 minutes counted from when they pressed Play.
    const KEEP = ['TicketId', 'ConfigurationName', 'Status', 'StatusReason', 'StatusMessage', 'StartTime', 'EndTime', 'players', 'owner', 'connection',
        'created', 'matchVersion', 'hotfix', 'crossPlay', 'closedList', 'placedOn', 'custom'];
    const saver = dataDir ? makeSaver(join(dataDir, 'tickets.json'), () => [...tickets.values()]
        .filter(t => OPEN.has(t.Status) || Date.now() - t.created < GIVE_UP_MS)
        .map(t => Object.fromEntries(KEEP.filter(k => t[k] !== undefined).map(k => [k, t[k]])))) : { touch() {}, flush() {} };
    let restored = 0;
    for (const t of (dataDir && loadState(join(dataDir, 'tickets.json'), log)) || []) {
        if (!t || typeof t.TicketId !== 'string' || !Array.isArray(t.players) || !t.players.length || tickets.has(t.TicketId)) continue;
        tickets.set(t.TicketId, { ...t, players: t.players.filter(p => typeof p === 'string') });
        if (OPEN.has(t.Status)) restored++;
    }
    if (restored) log('info', `kept ${restored} matchmaking ticket(s) from before the restart`);

    // A finished ticket's server address, for this player (join-address.mjs: their own network's address of that host).
    const connFor = (t, pid) => !t.connection ? { GameSessionArn: '', DnsName: '', IpAddress: '', Port: 0, EstimatedWaitTime: 0, MatchedPlayerSessions: [] }
        : pid ? { ...t.connection, IpAddress: joinAddress(pid, t.connection.IpAddress, t.connection.Port) || t.connection.IpAddress } : t.connection;
    const view = (t, pid = null) => ({
        TicketId: t.TicketId, ConfigurationName: t.ConfigurationName, MatchVersion: t.matchVersion, Status: t.Status,
        StatusReason: t.StatusReason, StatusMessage: t.StatusMessage, StartTime: t.StartTime, EndTime: t.EndTime ?? EPOCH,
        EstimatedWaitTime: 5000, Players: t.players.map(PlayerId => ({ PlayerId, PlayerAttributes: {}, LatencyInMs: {}, DtlsKey: '' })),
        GameSessionConnectionInfo: connFor(t, pid),
        ClosedPlayersList: t.closedList, AllowCrossPlay: t.crossPlay, HotfixVersion: t.hotfix, CreateRestrictedGameSession: t.custom?.create === true,
        RestrictedSessionGameCode: t.custom?.code ?? '', RequestorId: t.owner, TimeToRestrictGameSession: t.custom?.minutes ?? 0, RestrictedSessionOpenToPublic: t.custom?.open === true, Spectator: false,
    });
    const tell = t => { for (const pid of t.players) realtime.push(pid, '/matchmaking', 'matchmaking_updated', view(t, pid)); };
    const close = (t, status, why = '') => { t.Status = status; t.StatusReason = why; t.StatusMessage = why; t.EndTime = isoNow(); tell(t); saver.touch();
        if (status !== 'COMPLETED' && t.custom?.create && !t.replacedBySame) custom?.dropIfUnused(t.custom.code, t.owner); };
    const openTicketOf = pid => [...tickets.values()].find(t => OPEN.has(t.Status) && t.players.includes(pid)) ?? null;

    function start(pid, body) {
        let mode = text(body.MatchConfig ?? body.match_config ?? body['match-config'] ?? body.configuration_name ?? body.ConfigurationName, 128);
        // Custom match (Settings > Social in the game): creating sends the code and the mode, joining only the code.
        const yes = v => v === true || v === 1 || v === 'true';
        const creating = yes(body.CreateRestrictedGameSession ?? body.bCreateRestrictedGameSession);
        const code = cleanCode(body.RestrictedSessionGameCode);
        let cust = null;
        if (custom && (creating || code)) {
            if (!codeOk(code)) return fail('That code is not valid - it is 6 digits.');
            if (creating) { const r = mode && !/-restricted$/.test(mode) ? mode + '-restricted' : mode; mode = CUSTOM_MODES[r] ? r : 'battleroyale-solo-restricted'; }
            else { const m = custom.get(code); if (!m) return fail('No custom match is running with that code.'); mode = m.mode; }
            // The game's join timer: 1-10 is minutes, above that it already is seconds.
            const raw = Math.max(0, Number(body.TimeToRestrictGameSession ?? body.timeToRestrictGameSession) || 0), sec = raw <= 10 ? raw * 60 : Math.min(raw, 3600);
            cust = { create: creating, code, seconds: sec, minutes: Math.ceil(sec / 60), open: yes(body.RestrictedSessionOpenToPublic ?? body.bRestrictedSessionOpenToPublic) };
        } else if (/-restricted$/.test(mode ?? '')) return fail('Create or join a custom match with its code (Settings > Social).');
        const cfg = settings.modes.find(m => m.name === mode && m.enabled);
        if (!cfg) return fail('Unknown or disabled matchmaking configuration');
        // The game makes up its own ticket id and only listens for updates to that id: use it verbatim.
        const askedId = text(body.TicketId ?? body.ticket_id, 64);
        const clientId = askedId && /^[A-Za-z0-9_-]{8,64}$/.test(askedId) ? askedId : null;
        const taken = clientId ? tickets.get(clientId) : null;
        if (taken && !taken.players.includes(pid)) return fail('Invalid ticket id');
        const existing = openTicketOf(pid);
        if (existing && (!clientId || existing.TicketId === clientId)) return answer(existing, pid);
        if (existing) { existing.replacedBySame = !!cust?.create && existing.custom?.code === cust.code; close(existing, 'CANCELLED', 'Replaced by a new ticket'); }
        if (!limits.take('matchmaking', pid)) return fail('Slow down');
        const g = groups.groupOf(pid);
        const members = g ? groups.members(g) : [pid];
        if (g && members.length > 1 && g.leader !== pid) return fail('Only the party leader can start matchmaking');
        if (members.length > (cfg.teamSize ?? 4) && !mode.startsWith('playground')) return fail('Your party is too big for this mode');
        for (const m of members) { const other = openTicketOf(m); if (other) close(other, 'CANCELLED', 'Replaced by a new ticket'); }
        if (cust?.create) {
            const made = custom.create({ code: cust.code, mode, owner: pid, host: nameOf(pid), holdMs: cust.seconds * 1000 + 120_000,
                asked: { bots: body.CustomBots, maxPlayers: body.CustomMaxPlayers, countdown: body.CustomCountdown ?? (cust.seconds || undefined), launchWhenFull: body.CustomLaunchWhenFull } });
            if (made.error) return fail(made.error);
        }
        const t = { ...(cust ? { custom: cust } : {}), TicketId: clientId ?? newId('tk'), ConfigurationName: mode, Status: 'QUEUED', StatusReason: '', StatusMessage: '',
            StartTime: isoNow(), EndTime: null, players: members, owner: pid, connection: null, created: Date.now(),
            matchVersion: text(body.MatchVersion, 32) ?? '', hotfix: text(body.HotfixVersion, 32) ?? '',
            crossPlay: body.AllowCrossPlay === true, closedList: body.ClosedPlayersList === true };
        tickets.set(t.TicketId, t);
        saver.touch();
        setImmediate(() => tell(t));
        return answer(t, pid);
    }

    const answer = (t, pid = null) => { const v = view(t, pid); return ok({ TicketId: t.TicketId, ticket_id: t.TicketId, ticket: v, MatchmakingTicket: v }); };

    function describe(pid, body) {
        const ids = [body.ticket_id, body.TicketId, ...(Array.isArray(body.ticket_ids) ? body.ticket_ids : []),
            ...(Array.isArray(body.TicketIdList) ? body.TicketIdList : [])].filter(v => typeof v === 'string');
        const list = [...tickets.values()].filter(t => t.players.includes(pid) && (!ids.length || ids.includes(t.TicketId))).map(t => view(t, pid));
        return ok({ TicketList: list, ticketList: list });
    }

    function stop(pid, body) {
        const t = tickets.get(text(body.ticket_id ?? body.TicketId) ?? '');
        if (!t || !t.players.includes(pid)) return fail('Matchmaking ticket not owned by player');
        if (OPEN.has(t.Status)) close(t, 'CANCELLED', 'Cancelled by player');
        return ok({ ticket_id: t.TicketId, TicketId: t.TicketId });
    }

    // Placement: once a second, every open ticket looks for a server.
    const tick = setInterval(() => {
        const now = Date.now();
        for (const t of tickets.values()) {
            if (!OPEN.has(t.Status)) { if (now - t.created > 3600_000) { tickets.delete(t.TicketId); saver.touch(); } continue; }
            if (now - t.created > GIVE_UP_MS) { close(t, 'TIMED_OUT', 'No server was free'); events.add('warn', 'matchmaking', `A ${t.players.length}-player ticket for ${t.ConfigurationName} gave up after 10 min: no server was free`, { dedupe: 'timeout:' + t.ConfigurationName, everyMs: 60_000 }); continue; }
            if (t.Status === 'QUEUED') { t.Status = 'SEARCHING'; tell(t); saver.touch(); }
            if (t.custom && !custom?.get(t.custom.code)) { close(t, 'FAILED', 'That custom match is over'); continue; }
            const server = t.custom ? custom.place(t.custom.code, t.players.length) : fleet.pick(t.ConfigurationName, t.players.length, prefsOf(t.owner));
            if (!server) continue;
            t.connection = { GameSessionArn: `arn:local:gamesession/${server.id}`, DnsName: '', IpAddress: server.ip, Port: server.port, EstimatedWaitTime: 0,
                MatchedPlayerSessions: t.players.map(PlayerId => ({ PlayerId, PlayerSessionId: newId('ps') })) };
            close(t, 'COMPLETED', '');
            log('info', 'ticket placed', { ticket: t.TicketId, server: server.id, players: t.players.length });
            t.placedOn = server.id;
        }
    }, 1000);
    tick.unref?.();

    // Party changes cancel that party's waiting tickets.
    groups.onChange(g => { for (const pid of groups.members(g)) { const t = openTicketOf(pid); if (t) close(t, 'CANCELLED', 'Party changed'); } });

    return {
        start, describe, stop,
        // Did matchmaking send this player to that server (in the last hours)?
        placedAt: (pid, ip, port) => [...tickets.values()].some(t => t.Status === 'COMPLETED' && t.players.includes(pid) && t.connection?.IpAddress === ip && Number(t.connection.Port) === Number(port)),
        // A game that (re)connects to /matchmaking gets its open ticket again - or the one that completed while it was away.
        resend(pid) {
            const t = [...tickets.values()].filter(x => x.players.includes(pid) && (OPEN.has(x.Status) || (x.Status === 'COMPLETED' && Date.now() - Date.parse(x.EndTime) < 60_000)))
                .sort((a, b) => b.created - a.created)[0];
            if (t) realtime.push(pid, '/matchmaking', 'matchmaking_updated', view(t, pid));
        },
        flush: () => saver.flush(),
        // Tickets for the admin panel: open ones, then the last finished ones.
        tickets: () => [...tickets.values()].sort((a, b) => b.created - a.created).slice(0, 60).map(t => ({ id: t.TicketId, mode: t.ConfigurationName,
            status: t.Status, reason: t.StatusReason, players: [...t.players], owner: t.owner, ageSec: Math.round((Date.now() - t.created) / 1000),
            placedOn: t.placedOn ?? null })),
        queuedPids: () => new Set([...tickets.values()].filter(t => OPEN.has(t.Status)).flatMap(t => t.players)),
        waiting: () => { const by = {}; for (const t of tickets.values()) if (OPEN.has(t.Status)) by[t.ConfigurationName] = (by[t.ConfigurationName] ?? 0) + t.players.length; return by; },
        configurations: () => settings.modes.map(m => ({ ConfigName: m.name, DisplayName: m.display ?? m.name, ConfigType: m.type ?? 'BattleRoyale',
            GameProperties: [{ Key: 'GameMode', Value: m.gameMode ?? 'SheikGameModeBR_BP_C' }, { Key: 'Map', Value: m.map ?? 'Island_P_2' },
                { Key: 'teams', Value: m.teams ?? 'solo' }, { Key: 'match_config_type', Value: m.restricted ? 'default' : 'excluded' },
                ...(m.type === 'Playground' ? [{ Key: 'mode', Value: 'playground' }] : [])],
            DisplayOrder: m.order ?? 0, Enabled: !!m.enabled, MaxPlayers: m.maxPlayers ?? 40, MinPlayers: 1, Restricted: !!m.restricted,
            TeamSize: m.teamSize ?? 1, Timeout: m.timeout ?? 1500, BackfillToleranceScale: 1, MinStandardDeviation: 0.1, ClusterBandwidth: 1,
            CheckNewPlacementsRetriesMax: 3 })),
        stopTimer: () => clearInterval(tick),
    };
}
