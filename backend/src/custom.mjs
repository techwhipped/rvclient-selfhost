// Custom matches: Settings > Social > Create / Join a Restricted Match in the game, with a 6-digit code.
//
// A community runs them on its own custom-match server(s) - a game server listed with only the "-restricted" modes
// (Matchmaking > Custom matches > Add server; the host starts it with -RVCustomMatch). Nobody is matched there by the
// normal queue. Creating a match reserves one for the code; its heartbeat reply carries the match ("customMatch"), and
// Server.dll starts its lobby in that team size with those settings. Players are sent there once the server says its
// lobby is ready for that very code. The code ends with the match, or when nobody comes.
import { join } from 'node:path';
import { loadState, makeSaver } from './persist.mjs';
import { optionsOf } from './server-options.mjs';

export const CUSTOM_MODES = { 'battleroyale-solo-restricted': 1, 'battleroyale-duo-restricted': 2, 'battleroyale-trio-restricted': 3, 'battleroyale-quad-restricted': 4 };
export const isCustomServer = sv => !!sv?.modes?.length && sv.modes.every(m => /-restricted$/.test(m));
export const cleanCode = v => String(v ?? '').replace(/[^0-9]/g, '').slice(0, 6);
export const codeOk = c => /^\d{6}$/.test(c);

const IDLE_MS = 15 * 60_000;         // nobody ever came: the server is given back
const MAX_MS = 4 * 3600_000;
const SETTLE_MS = 20_000;            // after a played match, before the next host gets the server
const HOLD_MS = 45_000;
const LEFT_MS = Number(process.env.RV_CUSTOM_LEFT_MS) || 30_000;   // its players all left the lobby: the code ends
const int = (v, lo, hi, dflt) => Number.isFinite(Number(v)) && v !== '' && v !== null && v !== undefined ? Math.min(hi, Math.max(lo, Math.round(Number(v)))) : dflt;

export function makeCustom({ settings, fleet, dataDir = null, events = { add() {} }, log = () => {} }) {
    const matches = new Map();       // code -> { code, mode, ip, port, server, owner, host, settings, created, lastBusy, holdMs, launched }
    const recent = [];               // the last ones that ended, newest first (admin page; since the backend started)
    const released = new Map();      // "ip:port" -> when its last played match ended
    const file = dataDir && join(dataDir, 'custom-matches.json');
    const saver = file ? makeSaver(file, () => [...matches.values()]) : { touch() {}, flush() {} };
    for (const m of (file && loadState(file, log)) || []) if (m && codeOk(m.code) && CUSTOM_MODES[m.mode]) matches.set(m.code, m);

    const modeOn = sv => settings.modes.some(m => m.enabled && sv.modes.includes(m.name));
    const servers = () => settings.servers.filter(isCustomServer);
    const at = sv => [...matches.values()].find(m => m.ip === sv.ip && Number(m.port) === Number(sv.port)) ?? null;
    const keyOf = x => `${x.ip}:${x.port}`;
    const stopping = new Map();      // "ip:port" -> { code, at, forced }: a match ended early, its server still winding down
    let restartServer = () => {};
    const isFree = sv => { const st = fleet.liveAt(sv.ip, sv.port); return !!st && !at(sv) && !stopping.has(keyOf(sv)) && st.players === 0 && st.flow <= 2 && Date.now() - (released.get(`${sv.ip}:${sv.port}`) ?? 0) > SETTLE_MS; };
    const label = mode => settings.modes.find(m => m.name === mode)?.display ?? mode;

    function end(code, why, now = false) {
        const m = matches.get(code);
        if (!m) return false;
        matches.delete(code);
        recent.unshift({ code, label: label(m.mode), host: m.host || 'admin page', server: m.server, why, endedAt: Date.now(), lastedSec: Math.round((Date.now() - m.created) / 1000), played: !!m.launched });
        recent.length = Math.min(recent.length, 20);
        // Ended early with players on it: its server sends them back to the menu and restarts (stopCode below).
        const st = now ? fleet.liveAt(m.ip, m.port) : null;
        if (st && (st.players > 0 || st.flow >= 2) && (st.customCode === null || st.customCode === Number(code))) stopping.set(keyOf(m), { code, at: Date.now(), forced: false });
        if (m.launched || stopping.has(keyOf(m))) released.set(`${m.ip}:${m.port}`, Date.now());
        saver.touch();
        events.add('info', 'match', `Custom match ${code} ended: ${why}`);
        return true;
    }

    // What the creator may choose; the rest comes from the custom server's own settings.
    function cleanSettings(sv, mode, asked = {}) {
        const o = optionsOf(sv);
        const maxPlayers = int(asked.maxPlayers, 2, 40, o.CustomMaxPlayers ?? 40);
        return { teamSize: CUSTOM_MODES[mode], maxPlayers,
            bots: Math.min(int(asked.bots, 0, 38, o.CustomBots ?? 0), 40 - maxPlayers),   // players + bots are never over 40
            countdown: int(asked.countdown, 10, 600, 120), launchWhenFull: asked.launchWhenFull !== false };
    }

    // Reserves a free custom server for a code. { match } or { error }.
    function create({ code, mode, owner, host, asked = {}, holdMs = IDLE_MS }) {
        if (!codeOk(code)) return { error: 'The code must be 6 digits.' };
        if (!CUSTOM_MODES[mode]) return { error: 'Custom matches run Solos, Duos, Trios and Squads.' };
        if (!settings.modes.some(m => m.name === mode && m.enabled)) return { error: `Custom ${label(mode)} is switched off on this community.` };
        const same = matches.get(code);
        if (same && same.owner !== owner) return { error: 'That code is already in use - pick another one.' };
        if (same && same.mode === mode) return { match: same };           // the game asking again
        if (same) end(code, 'created again in another mode');
        for (const m of [...matches.values()]) if (m.owner === owner && owner) {
            if (busy(m)) return { error: 'You already have a custom match running.' };
            end(m.code, 'its host created another one');
        }
        const all = servers().filter(modeOn);
        if (!all.length) return { error: 'This community has no custom-match server yet.' };
        const up = all.map(sv => ({ sv, st: fleet.liveAt(sv.ip, sv.port) })).filter(x => x.st);
        if (!up.length) return { error: 'The custom-match server is not running right now.' };
        const free = up.find(({ sv }) => sv.modes.includes(mode) && isFree(sv));
        if (!free) return { error: 'Every custom-match server is busy right now - try again in a few minutes.' };
        const m = { code, mode, ip: free.sv.ip, port: Number(free.sv.port), server: free.sv.name, owner, host, settings: cleanSettings(free.sv, mode, asked),
            created: Date.now(), lastBusy: Date.now(), holdMs: Math.max(IDLE_MS, holdMs), launched: false };
        matches.set(code, m);
        saver.touch();
        events.add('info', 'match', `Custom match ${code} (${label(mode)}) created by ${host || 'the admin page'}`);
        return { match: m };
    }

    const stateOf = m => fleet.liveAt(m.ip, m.port);
    const busy = m => { const st = stateOf(m); return !!st && (st.players > 0 || st.flow >= 3) && st.at > m.created; };

    // A custom server's heartbeat: notes how its match goes, and answers with the match reserved on it (or nothing).
    function beat(sv, st) {
        const m = at(sv);
        if (!m) return null;
        if (st.players > 0 || st.flow >= 3) m.lastBusy = Date.now();
        // Only its own lobby counts: a server still ending the previous match is not this one's.
        const mine = st.customCode === null || st.customCode === Number(m.code);
        // Everyone who had joined left before it started.
        const waiting = st.holds.some(h => h.until > Date.now() && h.count > 0);
        if (st.players > 0 && mine) { m.joined = true; m.emptySince = 0; }
        else if (m.joined && !m.launched && st.flow <= 2 && st.players === 0 && !waiting) {
            m.emptySince ||= Date.now();
            if (Date.now() - m.emptySince >= LEFT_MS) { end(m.code, 'everyone left the lobby'); return null; }
        } else m.emptySince = 0;
        if (st.flow === 3 && mine && !m.launched) { m.launched = true; saver.touch(); }
        else if (m.launched && st.flow !== 3) { end(m.code, 'the match is over'); return null; }
        return { code: m.code, ...m.settings };
    }

    // Where a ticket with this code goes now: { ip, port, id }, or null (the lobby isn't ready, or is full).
    function place(code, count) {
        const m = matches.get(code), st = m && stateOf(m);
        if (!st || !st.joinable || st.flow < 0 || st.flow > 2) return null;
        if (st.flow === 2 && st.launchIn !== null && st.launchIn >= 0 && st.launchIn < 8) return null;
        if (st.lobbyTeamSize !== null && st.lobbyTeamSize !== m.settings.teamSize) return null;   // restarting into that size
        if (st.customCode !== null && st.customCode !== Number(m.code)) return null;              // not ready for this code yet
        const now = Date.now();
        st.holds = st.holds.filter(h => h.until > now);
        if (st.players + st.holds.reduce((a, h) => a + h.count, 0) + count > m.settings.maxPlayers) return null;
        st.holds.push({ until: now + HOLD_MS, count });
        m.lastBusy = now;
        return { ip: m.ip, port: m.port, id: servers().find(s => s.ip === m.ip && Number(s.port) === m.port)?.id ?? `custom-${m.port}` };
    }

    const sweep = setInterval(() => {
        const now = Date.now();
        for (const m of [...matches.values()]) {
            if (!servers().some(s => s.ip === m.ip && Number(s.port) === m.port)) end(m.code, 'its server was removed');
            else if (now - m.created > MAX_MS) end(m.code, 'it ran out of time');
            else if (!busy(m) && now - m.lastBusy > m.holdMs) end(m.code, 'nobody came');
        }
    }, 10_000);
    sweep.unref?.();

    // One match as its own host sees it.
    const show = m => { const st = stateOf(m);
        return { code: m.code, mode: m.mode, label: label(m.mode), server: m.server, ...m.settings, ageSec: Math.round((Date.now() - m.created) / 1000),
            players: st?.players ?? 0, state: !st ? 'offline' : st.flow === 3 && m.launched ? 'inmatch' : st.customCode !== null && st.customCode !== Number(m.code) ? 'preparing' : 'lobby' }; };

    // What the launcher's Custom match page shows one player: whether this community runs them, the modes, and their
    // own match. Never anyone else's code.
    function forPlayer(pid) {
        const modes = settings.modes.filter(m => m.enabled && CUSTOM_MODES[m.name]).map(m => ({ id: m.name, label: label(m.name), teamSize: CUSTOM_MODES[m.name] }));
        const all = servers().filter(modeOn), up = all.filter(sv => fleet.liveAt(sv.ip, sv.port)), free = up.filter(isFree);
        const mine = [...matches.values()].find(m => m.owner === pid);
        const o = all[0] ? optionsOf(all[0]) : {};
        return { state: !servers().length ? 'none' : !all.length || !modes.length ? 'off' : !up.length ? 'offline' : !free.length ? 'busy' : 'ready',
            servers: all.length, free: free.length, modes: modes.filter(m => all.some(sv => sv.modes.includes(m.id))),
            defaults: { maxPlayers: o.CustomMaxPlayers ?? 40, bots: o.CustomBots ?? 0 }, mine: mine ? show(mine) : null };
    }

    return {
        create, end, beat, place, forPlayer,
        // What a custom server's heartbeat is told while its match is being ended early: the code to end, or 0.
        stopCode(sv, st) {
            const s = stopping.get(keyOf(sv));
            if (!s) return 0;
            const over = st.customCode !== Number(s.code) && st.players === 0 && st.flow <= 2;
            if (over || Date.now() - s.at > 5 * 60_000) { stopping.delete(keyOf(sv)); return 0; }
            // An older server that doesn't know the order, or one that hangs: its host restarts it.
            if (!s.forced && Date.now() - s.at > 60_000) { s.forced = true; restartServer(sv); }
            return Number(s.code);
        },
        onRestart(fn) { restartServer = fn; },
        get: code => matches.get(code) ?? null,
        // The creator stopped matchmaking before anyone was on it: the code is free again.
        dropIfUnused(code, owner) { const m = matches.get(code); if (m && m.owner === owner && !m.launched && !busy(m)) end(code, 'its host left'); },
        newCode() { let c; do c = String(100000 + Math.floor(Math.random() * 900000)); while (matches.has(c)); return c; },
        view: () => ({
            servers: servers().map(sv => { const st = fleet.liveAt(sv.ip, sv.port), key = keyOf(sv);
                return { id: sv.id, name: sv.name, address: key, on: modeOn(sv), online: !!st, busy: !!at(sv), free: isFree(sv), stopping: stopping.has(key), restarting: !isFree(sv) && !at(sv) && Date.now() - (released.get(key) ?? 0) < 150_000, code: at(sv)?.code ?? null, players: st?.players ?? 0 }; }),
            recent: recent.map(r => ({ ...r, agoSec: Math.round((Date.now() - r.endedAt) / 1000) })),
            matches: [...matches.values()].map(m => { const st = stateOf(m), sv = servers().find(s => s.ip === m.ip && Number(s.port) === m.port);
                return { ...show(m), host: m.host || 'admin page', address: keyOf(m), launchIn: st?.flow === 2 ? st.launchIn : null, names: sv && st?.players ? fleet.joinedSince(sv.id, m.created) : [] }; }) }),
        flush: () => saver.flush(),
    };
}
