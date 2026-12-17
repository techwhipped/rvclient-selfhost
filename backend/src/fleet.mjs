// Your game servers: the list in settings.json, their heartbeats, the join checks and match results.
// Every call must name a server on the list (ip + port) and carry its secret.
import { createHash, timingSafeEqual } from 'node:crypto';
import { fail, ok } from './http.mjs';
import { text, isoNow } from './util.mjs';
import { optionsOf, isBattleRoyale, SPARE_OFFSET, WEATHER_LETTERS } from './server-options.mjs';
import { isCustomServer } from './custom.mjs';

const FRESH_MS = 15_000;          // a server is alive if it reported within this time
const HOLD_MS = 60_000;           // seats held for players just placed, until the server reports them
const MIN_LAUNCH_SEC = 30;        // don't send players to a barge launching sooner than this

const sha = v => createHash('sha256').update(String(v)).digest();
const secretMatches = (given, expected) => typeof given === 'string' && typeof expected === 'string' && expected.length > 0
    && timingSafeEqual(sha(given), sha(expected));

const TAB_MODES = { 'battleroyale-solo': 'Solos', 'battleroyale-duo': 'Duos', 'battleroyale-trio': 'Trios', 'battleroyale-quad': 'Squads', 'playground-playground': 'Playground' };

export function makeFleet({ settings, store, limits, log, events = { add() {} }, waitingFor = () => 0, hostKeys = null }) {
    const live = new Map();   // "ip:port" -> { at, players, joinable, flow, maxPlayers, holds: [{ until, count }] }
    const key = s => `${s.ip}:${s.port}`;
    // A server's seats: itself, and its warm spare on port + 100 when that option is on (the spare reads the same
    // Config file, so it reports with the same secret). Each seat heartbeats and is matched into on its own.
    const spareOn = s => isBattleRoyale(s.modes?.[0]) && !isCustomServer(s) && optionsOf(s).WarmSpare === true;
    const seatsOf = s => [{ sv: s, port: Number(s.port), spare: false },
        ...(spareOn(s) ? [{ sv: s, port: Number(s.port) + SPARE_OFFSET, spare: true }] : [])];
    const allSeats = () => settings.servers.flatMap(seatsOf);
    const seatKey = seat => `${seat.sv.ip}:${seat.port}`;
    const find = (ip, port) => allSeats().find(t => t.sv.ip === ip && t.port === Number(port)) ?? null;
    const seatName = seat => `${seat.sv.name ?? seat.sv.id}${seat.spare ? ' (warm spare)' : ''}`;
    // Who joined which server (from verify-player): name key -> { seatKey, name, at }. Cleared at match end / server loss.
    const joined = new Map();
    let custom = null, placedHere = () => true;    // custom matches (custom.mjs); did matchmaking send this player there?
    const nameKey = n => String(n).trim().toLowerCase();

    // Servers that stop reporting: noticed here, not at their next heartbeat (which may never come).
    // A server that goes quiet (12-06: a planned restart read as a crash): planned - its match just ended, or the host asked
    // for a restart - says so and only becomes a problem if it isn't back in 5 minutes; its machine going away is one
    // message about the machine (boxes.mjs), not one per server; anything else is a real alarm.
    let hostOnline = () => true;                   // set by server.mjs: is the machine (box) that runs a server connected?
    const expected = new Map();                    // "ip:port" -> a restart the panel asked for is expected until this time
    const PLANNED_MS = 5 * 60_000;
    const sweep = setInterval(() => {
        const now = Date.now();
        for (const seat of allSeats()) {
            const k = seatKey(seat), st = live.get(k);
            if (!st) continue;
            if (!st.lost && now - st.at >= FRESH_MS) {
                st.lost = true; st.lostAt = now;
                st.planned = st.flow === 4 || now < (expected.get(k) ?? 0);
                expected.delete(k);
                if (st.planned) events.add('info', 'server', `${seatName(seat)} is restarting${st.flow === 4 ? ' for the next match' : ''}`, { server: seat.sv.id });
                else if (!hostOnline(seat.sv.box)) { /* the machine itself is gone: boxes.mjs says so once */ }
                else events.add(st.players > 0 ? 'error' : 'warn', 'server', `${seatName(seat)} stopped reporting${st.players > 0 ? ` with ${st.players} player(s) on` : ''}`, { server: seat.sv.id });
                for (const [jk, j] of joined) if (j.seatKey === k) joined.delete(jk);
            } else if (st.lost && st.planned && !st.late && now - st.lostAt > PLANNED_MS && hostOnline(seat.sv.box)) {
                st.late = true;
                events.add('error', 'server', `${seatName(seat)} has not come back after its restart`, { server: seat.sv.id });
            }
        }
    }, 5000);
    sweep.unref?.();

    // Checks a game-server call; returns the server or a refusal.
    function identify(body) {
        const seat = find(text(body.ip, 64), body.port);
        const at = `${text(body.ip, 64) ?? '?'}:${Number(body.port) || '?'}`;
        if (!seat) { events.add('warn', 'security', `Refused a game server at ${at}: not on your server list`, { dedupe: 'unknown:' + at }); return { error: 'Unknown server endpoint' }; }
        if (!secretMatches(body.secret, seat.sv.secret)) { events.add('error', 'security', `Refused ${seatName(seat)} (${at}): wrong server secret`, { dedupe: 'secret:' + at, server: seat.sv.id }); return { error: 'Wrong server secret' }; }
        if (!limits.take('serverCall', seatKey(seat))) return { error: 'Too many calls' };
        return { sv: seat.sv, seat };
    }

    // What the heartbeat reply tells the server besides success (Server.dll reads these keys as they are spelt here).
    function replyFor(seat, state) {
        const out = { success: true, error: '' };
        const w = settings.weather ?? {};
        out.weatherCycle = w.cycle ? 1 : 0;
        out.weatherForce = WEATHER_LETTERS[w.show] ?? '';
        out.weatherRain = Number.isInteger(w.rain) && w.rain >= 0 && w.rain <= 3 ? w.rain : 0;
        out.matchTarget = Math.max(0, Math.min(40, Number(settings.matchTarget) || 0));
        // While its lobby waits, how many players are on their way: the barge doesn't launch on a stall while people come.
        if (state.flow >= 1 && state.flow <= 2) {
            const waiting = (seat.sv.modes ?? []).reduce((a, m) => a + waitingFor(m), 0);
            out.bargeDemand = { waiting, placed: heldSeats(state, Date.now()) };
        }
        return out;
    }

    function heldSeats(state, now) {
        state.holds = state.holds.filter(h => h.until > now);
        return state.holds.reduce((n, h) => n + h.count, 0);
    }

    const regionOf = sv => sv.region ?? settings.regionName;
    const inTab = sv => !!TAB_MODES[sv.modes?.[0]] && settings.modes.some(m => m.enabled && sv.modes.includes(m.name));
    // 0 = first choice, higher = later, -1 = not wanted.
    function regionRank(prefs) {
        const choice = prefs?.region ?? 'auto', hidden = prefs?.hidden ?? [], fav = prefs?.favorites ?? [];
        if (choice === 'preferred' && fav.length) return r => hidden.includes(r) ? -1 : fav.indexOf(r) >= 0 ? fav.indexOf(r) : fav.length;
        if (choice !== 'auto' && choice !== 'preferred') return r => (r === choice ? 0 : -1);
        return r => (hidden.includes(r) ? -1 : 0);
    }

    const routes = {
        '/dedicatedserver/heartbeat'(body) {
            const { sv, seat, error } = identify(body);
            if (error) return fail(error);
            const prev = live.get(seatKey(seat));
            const players = Math.max(0, Math.min(200, Number(body.players) || 0));
            const state = { at: Date.now(), players, joinable: body.joinable !== false, flow: Number(body.flow) || 0,
                maxPlayers: Math.max(1, Math.min(200, Number(body.maxPlayers) || Number(sv.maxPlayers) || 40)),
                mode: text(body.mode, 32) ?? '', holds: prev?.holds ?? [],
                launchIn: Number.isFinite(Number(body.launchIn)) ? Number(body.launchIn) : null,
                // A custom-match server: the team size its lobby runs, and the code it is ready for (custom.mjs).
                lobbyTeamSize: Number.isInteger(body.lobbyTeamSize) ? body.lobbyTeamSize : null, customCode: Number.isInteger(body.customCode) ? body.customCode : null };
            // Players who arrived replace the seats held for them.
            if (prev && players > prev.players) {
                let arrived = players - prev.players;
                for (const h of state.holds) { const use = Math.min(h.count, arrived); h.count -= use; arrived -= use; }
                state.holds = state.holds.filter(h => h.count > 0);
            }
            state.since = prev && !prev.lost ? prev.since : Date.now();   // reporting without a gap since
            state.flowSince = prev && !prev.lost && prev.flow === state.flow ? prev.flowSince : Date.now();
            if (!prev || prev.lost) events.add('info', 'server', `${seatName(seat)} is ${prev?.planned ? 'back after its restart' : 'online'}`, { server: sv.id });
            else if (prev.flow !== 3 && state.flow === 3) events.add('info', 'match', `Match started on ${seatName(seat)} with ${players} player(s)`, { server: sv.id });
            live.set(seatKey(seat), state);
            const reply = replyFor(seat, state);
            const cm = custom && isCustomServer(sv) ? custom.beat(sv, state) : null;
            if (cm) reply.customMatch = cm;
            const stop = custom && isCustomServer(sv) ? custom.stopCode(sv, state) : 0;
            if (stop) { reply.endCustom = stop; for (const t of seatsOf(sv)) expected.set(seatKey(t), Date.now() + PLANNED_MS); }
            return reply;
        },
        '/dedicatedserver/verify-player'(body) {
            const { error } = identify(body);
            if (error) return { allowed: false, reason: 'Unknown server' };
            const p = store.byName(text(body.name, 64) ?? '');
            if (p?.blocked) { events.add('warn', 'player', `Kept blocked player ${p.name} out of a server`, { dedupe: 'blockedjoin:' + p.name }); return { allowed: false, reason: 'This account is blocked on this community' }; }
            const seat = find(text(body.ip, 64), body.port);
            // A custom match is for the people its code brought there.
            if (seat && isCustomServer(seat.sv) && !(p && placedHere(p.pid, seat.sv.ip, seat.port))) return { allowed: false, reason: 'Join this custom match with its code' };
            if (p && seat) joined.set(nameKey(p.name), { name: p.name, seatKey: seatKey(seat), serverId: seat.sv.id, server: seatName(seat), at: Date.now() });
            return { allowed: true };
        },
        // A player's game sent its host key (host-keys.mjs): is it one of this community's hosts? Asked by the game server,
        // which then allows that one connection the debug commands.
        '/dedicatedserver/verify-host'(body) {
            const { error } = identify(body);
            if (error) return { host: false };
            const pid = hostKeys?.check(body.key) ?? null;
            const p = pid ? store.player(pid) : null;
            if (!p || !p.host || p.blocked) {
                events.add('warn', 'security', 'A player sent a host key that is not valid (old, or not a host)', { dedupe: 'badhostkey', everyMs: 60_000 });
                return { host: false };
            }
            log('info', 'host tools on in game', { player: p.name });
            return { host: true, name: p.name };
        },
        '/dedicatedserver/verify-join'(body) {
            const { error } = identify(body);
            return error ? { allowed: false } : { allowed: true };
        },
        '/dedicatedserver/match-stats'(body) {
            const { sv, seat, error } = identify(body);
            if (error) return fail(error);
            const players = Array.isArray(body.players) ? body.players.slice(0, 100) : [];
            store.addResult({ at: isoNow(), server: sv.name ?? sv.id ?? key(sv), seat: seat.spare ? 'warm spare' : 'main', mode: sv.modes?.[0] ?? '',
                key: text(body.match?.key, 128) ?? '', humans: Number(body.humans) || 0, bots: Number(body.bots) || 0,
                players: players.map(p => ({ name: text(p?.name, 64) ?? '', placement: Number(p?.placement) || 0, team: Number(p?.team) || 0,
                    knockouts: Number(p?.stats?.knockouts ?? p?.stats?.eliminations) || 0 })) });
            const winner = players.find(p => Number(p?.placement) === 1);
            events.add('info', 'match', `Match finished on ${seatName(seat)}: ${Number(body.humans) || 0} player(s), ${Number(body.bots) || 0} bot(s)${winner ? `, won by ${text(winner.name, 64) ?? '?'}` : ''}`, { server: sv.id });
            for (const p of players) joined.delete(nameKey(p?.name ?? ''));
            return ok();
        },
    };

    // One seat as the admin page and the server list see it.
    function seatView(seat, now) {
        const st = live.get(seatKey(seat));
        const fresh = !!st && now - st.at < FRESH_MS;
        return { port: seat.port, spare: seat.spare, online: fresh, players: fresh ? st.players : 0, flow: fresh ? st.flow : null,
            joinable: fresh && !!st.joinable, launchIn: fresh ? st.launchIn : null, maxPlayers: st?.maxPlayers ?? (Number(seat.sv.maxPlayers) || 40),
            lastSeenSec: st ? Math.round((now - st.at) / 1000) : null,
            reportingSec: fresh && st.since ? Math.round((now - st.since) / 1000) : null,   // reporting without a gap (not process uptime)
            stageSec: fresh && st.flowSince ? Math.round((now - st.flowSince) / 1000) : null };
    }

    return {
        routes,
        setCustom(c, placed) { custom = c; placedHere = placed; },
        // A server's latest report while it is fresh, else null.
        liveAt(ip, port) { const st = live.get(`${ip}:${port}`); return st && Date.now() - st.at < FRESH_MS ? st : null; },
        setHostOnline(fn) { hostOnline = boxId => !boxId || fn(boxId); },
        // The panel asked this server (and its warm spare) to restart: its next silence is planned.
        // "once empty" can be hours away, so that one is expected for 6 hours.
        expectRestart(sv, whenEmpty = false) { const until = Date.now() + (whenEmpty ? 6 * 3600_000 : PLANNED_MS); for (const t of seatsOf(sv)) expected.set(seatKey(t), until); },
        // Players on each game port of the servers that run on a box ({ "7777": 12, "7877": 0 }), from their heartbeats.
        // The box's supervisor gets them through the box agent, so "restart once empty" knows when a server is empty.
        playersByPort(boxId) {
            const now = Date.now(), out = {};
            for (const s of settings.servers.filter(x => x.box === boxId))
                for (const t of seatsOf(s)) out[t.port] = seatView(t, now).players;
            return out;
        },
        // A seat that can take `count` more players for `mode` now (fresh, joinable, waiting for players, room left).
        // The fullest lobby fills first, so a warm spare stays empty until its main server is busy with a match.
        // prefs: what the player chose in the game's Servers tab (a region, their preferred ones, or auto). A choice with
        // no server for this mode is ignored - better a match elsewhere than none.
        pick(mode, count, prefs = null) {
            const now = Date.now();
            const rank = regionRank(prefs);
            const runs = allSeats().filter(t => (t.sv.modes ?? []).includes(mode));
            const wanted = runs.some(t => rank(regionOf(t.sv)) >= 0) ? runs.filter(t => rank(regionOf(t.sv)) >= 0) : runs;
            const fits = wanted
                .map(t => ({ t, st: live.get(seatKey(t)) }))
                // Joinable lobby: flow 0 free roam, 1 waiting for players, 2 counting down - but not a barge about to launch.
                .filter(({ st }) => st && now - st.at < FRESH_MS && st.joinable && st.flow >= 0 && st.flow <= 2
                    && !(st.flow === 2 && st.launchIn !== null && st.launchIn >= 0 && st.launchIn < MIN_LAUNCH_SEC))   // only a counting-down barge (Playground has none)
                .filter(({ st }) => st.players + heldSeats(st, now) + count <= st.maxPlayers)
                .sort((a, b) => rank(regionOf(a.t.sv)) - rank(regionOf(b.t.sv)) || (b.st.players + heldSeats(b.st, now)) - (a.st.players + heldSeats(a.st, now)) || Number(a.t.spare) - Number(b.t.spare));
            if (!fits.length) return null;
            const { t, st } = fits[0];
            st.holds.push({ until: now + HOLD_MS, count });
            return { ip: t.sv.ip, port: t.port, id: (t.sv.id ?? key(t.sv)) + (t.spare ? '-spare' : '') };
        },
        // The game's Servers tab: the regions of this community's servers, and its servers by mode (the tab knows these
        // modes by name; custom-match servers are joined with a code, not from there).
        regions() { return [...new Set(settings.servers.filter(inTab).map(regionOf))]; },
        gameStatus() {
            const tab = new Set(settings.servers.filter(inTab).map(s => s.id ?? key(s)));
            return this.status().filter(s => tab.has(s.id)).map(s => ({ ...s, name: TAB_MODES[s.configs[0]], label: TAB_MODES[s.configs[0]] }));
        },
        // The launcher's server list: one row per server. A warm spare is part of its server - its players, lobby and
        // match count for that server, and it never shows as a server of its own.
        status() {
            const now = Date.now();
            return settings.servers.map(s => {
                const seats = seatsOf(s).map(t => seatView(t, now)).filter(v => v.online);
                const lobby = seats.find(v => v.flow !== null && v.flow <= 2 && v.joinable);
                const name = s.name ?? s.id ?? key(s);
                return { id: s.id ?? key(s), name, label: name, status: seats.length ? 'online' : 'offline',
                    ip: s.ip, port: Number(s.port), configs: s.modes ?? [], region: s.region ?? settings.regionName, region_name: s.region ?? settings.regionName,
                    players: seats.reduce((a, v) => a + v.players, 0), in_match: seats.some(v => v.flow === 3), lobby_open: !!lobby,
                    direct_join: (s.modes ?? []).every(m => m.startsWith('playground')), hosted: 'official', flex: false, team_size: null,
                    launch_in: lobby && lobby.flow === 2 && lobby.launchIn !== null && lobby.launchIn >= 0 ? lobby.launchIn : null };
            });
        },
        // Admin view: each listed server with its seats (main, then warm spare) and when each last reported.
        health() {
            const now = Date.now();
            return settings.servers.map(s => {
                const seats = seatsOf(s).map(t => seatView(t, now));
                const main = seats[0];
                return { id: s.id ?? key(s), name: s.name ?? s.id ?? key(s), ip: s.ip, port: Number(s.port), modes: s.modes ?? [],
                    region: s.region ?? settings.regionName, ...main, online: seats.some(x => x.online),
                    players: seats.reduce((a, x) => a + x.players, 0), seats };
            });
        },
        catalog() {
            return settings.servers.map(s => ({ id: String(s.id ?? key(s)), name: s.name ?? String(s.id ?? key(s)),
                address: key(s), mode: (s.modes ?? [])[0] ?? '', region: s.region ?? settings.regionName,
                team_size: settings.modes.find(m => m.name === (s.modes ?? [])[0])?.teamSize ?? 1 }));
        },
        // The server a player joined (verify-player), while that server still reports; null when not known.
        whereIs(name) {
            const j = joined.get(nameKey(name));
            if (!j) return null;
            const st = live.get(j.seatKey);
            if (!st || Date.now() - st.at >= FRESH_MS || Date.now() - j.at > 3 * 3600_000) return null;
            return { serverId: j.serverId, server: j.server, sinceSec: Math.round((Date.now() - j.at) / 1000), inMatch: st.flow === 3 };
        },
        // Players a server let in since a time (verify-player).
        joinedSince(serverId, since) { return [...joined.values()].filter(j => j.serverId === serverId && j.at >= since).map(j => j.name).filter(Boolean); },
        stop: () => clearInterval(sweep),
        // Ports a server and its spare take (to refuse a new server on a port that's already in use).
        portsOf: s => seatsOf(s).map(t => t.port),
        log,
    };
}
