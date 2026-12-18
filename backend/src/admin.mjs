// Admin API for manage.mjs: listens on 127.0.0.1 only and needs the adminKey from settings.json
// (header "x-admin-key"). Servers, players and news.
import http from 'node:http';
import { networkInterfaces } from 'node:os';
import { readFileSync } from 'node:fs';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { createHash, timingSafeEqual } from 'node:crypto';
import { readJson, sendJson, ok, fail } from './http.mjs';
import { newSecret, cleanName, text } from './util.mjs';
import { saveSettings } from './settings.mjs';
import { makeAdminLogin } from './admin-login.mjs';
import { VIRTUAL_ADAPTER, bestAddress } from './net-address.mjs';
import { CUSTOM_MODES, cleanCode, isCustomServer } from './custom.mjs';
import { memoryFor, memoryProblem, memoryTips, whyNotRunning } from './server-trouble.mjs';
import { OPTION_GROUPS, SERVER_OPTIONS, checkOptions, configFile, configFileName, optionsOf, SPARE_OFFSET, modeKey, gameModeOf, DEFAULT_PORT } from './server-options.mjs';

const sha = v => createHash('sha256').update(String(v)).digest();
// The address game servers use to reach this backend (Server.dll speaks plain http only).
const SERVER_URL_RE = /^http:\/\/[A-Za-z0-9.-]{1,253}(:\d{1,5})?$/;
const PAGE = join(dirname(fileURLToPath(import.meta.url)), '..', 'admin', 'index.html');

export function startAdmin({ settings, settingsFile, store, fleet, boxes, events = { add() {}, list: () => [], counts: () => ({}) }, realtime, launcher, matchmaker, log, ingameNews = null, custom = null, hostKeys = null }) {
    const login = makeAdminLogin({ dataDir: dirname(settingsFile), log });
    const isOnline = p => realtime.online(p.pid) || launcher.online(p.pid);
    // This machine's own address, used whenever the owner hasn't set one: 127.0.0.1 when the backend only listens
    // locally; its public address when it has one (a VPS, which may have a private network too); otherwise its address on the
    // home network. Container, VM and VPN networks (Radmin, Hamachi, Tailscale...) are never picked (net-address.mjs).
    const defaultHost = () => {
        if (/^127\.|^localhost$/.test(settings.bind)) return '127.0.0.1';
        if (settings.bind && settings.bind !== '0.0.0.0') return settings.bind;
        const v4 = Object.entries(networkInterfaces()).filter(([n]) => !VIRTUAL_ADAPTER.test(n)).flatMap(([, l]) => l).filter(a => a && a.family === 'IPv4' && !a.internal).map(a => a.address);
        return bestAddress(v4) || '127.0.0.1';
    };
    // What players type in the rVclient Self-Host launcher, and the link that fills it in for them.
    const invite = () => {
        const address = settings.publicGameUrl ? settings.publicGameUrl.replace(/\/+$/, '') : `${settings.inviteAddress || defaultHost()}:${settings.gamePort}`;
        return { inviteAddress: address, inviteLink: 'rvclient-selfhost://connect/' + (address.includes('://') ? encodeURIComponent(address) : address) };
    };
    const serverUrl = () => settings.serverBackendUrl || `http://${defaultHost()}:${settings.gamePort}`;
    // System health for the overview: each check { label, level: ok|warn|error, detail }.
    // A seat that isn't reporting: is it meant to be? 'modeoff' / 'stopped' / 'notadded' = yes (nothing is wrong);
    // 'adding' / 'starting' / 'restarting' = on its way; 'offline' = it should be up and isn't.
    function idleState(sv, seat) {
        if (!modeOn(sv)) return 'modeoff';
        if (!sv.box || !boxes.isOnline(sv.box)) return 'offline';
        const p = boxes.instanceAt(sv.box, seat.port);
        if (!p) return seat.spare ? 'notadded' : 'adding';
        if (p.held) return 'stopped';
        if (p.running) return p.uptimeSec > 180 ? 'offline' : 'starting';
        return p.relaunchPending ? 'restarting' : 'stopped';
    }
    const RESTING = new Set(['modeoff', 'stopped', 'notadded']);
    const withStates = health => health.map(h => { const sv = settings.servers.find(x => x.id === h.id); return sv ? { ...h, seats: h.seats.map(t => t.online ? t : { ...t, state: idleState(sv, t) }) } : h; });
    function healthChecks(health, bx) {
        const out = [];
        const all = health.flatMap(s => s.seats), seats = all.filter(x => x.online || !RESTING.has(x.state));
        out.push({ label: 'Backend', level: 'ok', detail: `running for ${Math.round(process.uptime() / 60)} min` });
        if (!health.length) out.push({ label: 'Game servers', level: 'warn', detail: 'no servers on the list yet' });
        else {
            const down = seats.filter(x => x.state === 'offline').length, coming = seats.filter(x => !x.online).length - down;
            out.push({ label: 'Game servers', level: down === 0 ? 'ok' : down === seats.length && down ? 'error' : 'warn',
                detail: !seats.length ? 'all switched off or stopped' : down ? `${down} of ${seats.length} not reporting` : coming ? `${seats.length - coming} running, ${coming} starting` : `all ${seats.length} running` });
        }
        const enabled = settings.modes.filter(m => m.enabled && !m.restricted);
        const noServer = enabled.filter(m => !settings.servers.some(s => (s.modes ?? []).includes(m.name)));
        out.push({ label: 'Modes', level: noServer.length ? 'warn' : 'ok', detail: noServer.length ? `on but no server runs: ${noServer.map(m => m.display ?? m.name).join(', ')}` : `${enabled.length} on, each has a server` });
        if (bx.length) {
            const off = bx.filter(b => !b.online);
            out.push({ label: 'Host machines', level: off.length ? 'warn' : 'ok', detail: off.length ? `${off.map(b => b.name).join(', ')} not connected` : `all ${bx.length} connected` });
        }
        const errors = events.counts(3600_000).error ?? 0;
        out.push({ label: 'Errors (last hour)', level: errors ? 'error' : 'ok', detail: errors ? `${errors} - see Recent problems` : 'none' });
        out.push({ label: 'Admin access', level: 'ok', detail: login.exists() ? `admin account ${login.user()} - sign-in required` : 'no admin account yet - the page asks to create one' });
        return out;
    }
    // Two servers on one address can't share a port; a warm spare takes port + 100 as well.
    const portClash = (sv, self) => {
        const mine = fleet.portsOf(sv);
        if (mine.some(p => p > 65535)) return `The warm spare's port ${mine[1]} is out of range - pick a lower port`;
        for (const o of settings.servers) {
            if (o === self || o.ip !== sv.ip) continue;
            const hit = fleet.portsOf(o).find(p => mine.includes(p));
            if (hit) return `Port ${hit} on ${sv.ip} is already used by ${o.name}${hit !== Number(o.port) ? ' (its warm spare)' : ''}`;
        }
        return null;
    };
    // A server as the panel shows it: its options, its spare's port and how it is controlled (box + what runs there).
    const audit = text => events.add('info', 'admin', text);
    // A player's live state: blocked, queued (open ticket), in a server (joined one that still reports), online, offline.
    const statusOf = (p, queued = matchmaker.queuedPids()) => {
        const where = fleet.whereIs(p.name);
        return { status: p.blocked ? 'blocked' : queued.has(p.pid) ? 'queued' : where ? 'in-game' : isOnline(p) ? 'online' : 'offline', where };
    };
    const nameOf = pid => store.player(pid)?.name ?? '(unknown)';
    // Without the secret: the panel never needs it outside the Config file view.
    const serverView = ({ secret, ...sv }) => ({ ...sv, options: optionsOf(sv), sparePort: fleet.portsOf(sv)[1] ?? null,
        control: sv.box ? { box: sv.box, online: boxes.isOnline(sv.box),
            seats: fleet.portsOf(sv).map(port => ({ port, instance: boxes.instanceAt(sv.box, port) })) } : null });
    // Sends the server's Config file to its box. restart: 'now' | 'empty' (once nobody is playing) | 'no'.
    // A box that doesn't run this server yet gets "add" (its supervisor adds and starts it - no reinstall); else "config".
    const pushConfig = (sv, restart) => boxes.enqueue(sv.box, { kind: boxes.instanceAt(sv.box, sv.port) ? 'config' : 'add', port: Number(sv.port), ports: fleet.portsOf(sv),
        mode: modeKey(sv.modes?.[0]), gameMode: gameModeOf(sv.modes?.[0]), content: configFile(sv, serverUrl()), restart, label: sv.name });
    // Is any of this server's modes switched on? (A server whose modes are all off doesn't run, so it takes no memory.)
    const modeOn = sv => settings.modes.some(m => m.enabled && sv.modes?.includes(m.name));
    // Room on a host for `need` more game servers (server-trouble.mjs). Null = fine; else a refusal the panel shows with
    // tips. Windows hosts get a "do it anyway" button (force: true): they have a page file. Linux hosts don't (final): the
    // system would kill a running game server - with its players - to make room (12-06).
    function noRoom(boxId, need, label, force = false, assumeOn = []) {
        const box = boxes.list().find(x => x.id === boxId);
        const on = settings.servers.filter(x => x.box === boxId && (modeOn(x) || assumeOn.includes(x)));
        const mem = memoryFor(box?.host, on.reduce((a, x) => a + fleet.portsOf(x).length, 0), need);
        if (!mem || mem.fitsAll) return null;
        const final = !/^win/i.test(box.host?.platform ?? '');
        if (force === true && !final) return null;
        return { ...fail(memoryProblem(mem, box.name, label)), final, short: `not enough memory on ${box.name}`, title: 'Not enough memory', code: 'memory', tips: tipsFor(boxId, mem) };
    }
    const tipsFor = (boxId, mem) => memoryTips(mem, {
        spares: settings.servers.filter(x => x.box === boxId && modeOn(x) && fleet.portsOf(x).length > 1).map(x => x.name),
        modesOn: [...new Set(settings.servers.filter(x => x.box === boxId && modeOn(x)).map(x => x.name))] });
    // Why a listed server isn't running, with what to do about it - null when it runs, or is meant to be off.
    function troubleOf(sv, health, list) {
        const box = list.find(x => x.id === sv.box) ?? null;
        const h = health.find(x => x.id === sv.id);
        const on = settings.servers.filter(x => x.box === sv.box && modeOn(x));
        const mem = memoryFor(box?.host, on.reduce((a, x) => a + fleet.portsOf(x).length, 0), 0);
        const t = whyNotRunning({ sv, box, modeOn: modeOn(sv), online: !!h?.seats?.[0]?.online, main: box ? boxes.instanceAt(sv.box, sv.port) : null,
            all: fleet.portsOf(sv).map(p => boxes.instanceAt(sv.box, p)).filter(Boolean), pending: !!box && boxes.pendingFor(sv.box, sv.port),
            lastResult: box?.results.find(r => Number(r.port) === Number(sv.port)) ?? null, backendUrl: serverUrl(),
            mem, memTips: mem ? tipsFor(sv.box, mem) : [] });
        return t && { id: sv.id, name: sv.name, host: box?.name ?? '', ...t };
    }
    const troubles = () => { const health = fleet.health(), list = boxes.list(); const all = settings.servers.map(sv => troubleOf(sv, health, list)).filter(Boolean);
        // Several servers with the same memory problem on one host: one notification, naming them all.
        const out = [];
        for (const t of all) {
            const same = t.code === 'memory' && out.find(o => o.code === 'memory' && o.host === t.host);
            if (!same) { out.push({ ...t, names: [t.name] }); continue; }
            same.names.push(t.name);
            same.title = `${same.names.slice(0, -1).join(', ')} and ${same.names.at(-1)} can't all run`;
        }
        return out; };
    // "Duos", then "Duos 2"... for a server added without a name.
    const defaultName = mode => { const n = CUSTOM_MODES[mode] ? 'Custom matches' : settings.modes.find(m => m.name === mode)?.display ?? mode; let name = n; for (let i = 2; settings.servers.some(x => x.name === name); i++) name = `${n} ${i}`; return name; };
    // Which host runs a server nobody picked one for: the one with that address, else the only one there is.
    const hostFor = ip => { const all = settings.boxes ?? []; return all.find(x => boxes.addressOf(x.id) === ip) ?? (all.length === 1 ? all[0] : null); };
    // A free game port on that address for a mode: its usual port (warm spare +100 free too), else the next free one.
    function freePort(ip, mode) {
        const used = new Set(settings.servers.filter(x => x.ip === ip).flatMap(x => fleet.portsOf(x).map(Number)));
        const ok2 = p => !used.has(p) && !used.has(p + SPARE_OFFSET);
        const want = DEFAULT_PORT[modeKey(mode)];
        if (want && ok2(want)) return want;
        for (let p = 7786; p < 7877; p++) if (ok2(p)) return p;
        return 0;
    }
    // A server its box runs that never reports here has no (or an old) Config file - found in the Linux test 12-06: a new
    // box started its servers with an empty BackendUrl, and nothing sent the file until someone pressed Send. Its box gets
    // the Config file once (applied when the server is empty); after that it is the host's call (Problems in the README).
    const autoSent = new Set(), addTried = new Map(), said = new Map();
    const configWatch = setInterval(() => {
        try {
            // Adding a server is enough: if its host (connected, supervisor up) doesn't have it - it was offline at the time,
            // or this backend restarted before it picked the command up - it is sent again, every 45 s at most.
            for (const sv of settings.servers) {
                const box = sv.box && boxes.list().find(x => x.id === sv.box);
                if (!box?.online || !box.supervisorUp || boxes.pendingFor(sv.box, sv.port)) continue;
                const main = boxes.instanceAt(sv.box, sv.port);
                if (main) {   // there - but its warm spare isn't: added too, when its mode is on and there is memory for it
                    const spare = fleet.portsOf(sv)[1];
                    if (!spare || boxes.instanceAt(sv.box, spare) || main.held || !modeOn(sv) || noRoom(sv.box, 0, '')) continue;
                    if (Date.now() - (addTried.get(sv.id + ':spare') ?? 0) < 600_000) continue;
                    addTried.set(sv.id + ':spare', Date.now());
                    pushConfig(sv, 'no');
                    continue;
                }
                if (Date.now() - (addTried.get(sv.id) ?? 0) < 45_000) continue;
                addTried.set(sv.id, Date.now());
                pushConfig(sv, 'empty');
            }
            // A server that doesn't start is said once on the Events list (the panel's notification stays while it lasts).
            const now = troubles();
            for (const t of now) if (said.get(t.id) !== t.code) { said.set(t.id, t.code); if (t.level !== 'info') events.add(t.level === 'crit' ? 'error' : 'warn', 'server', `${t.title}: ${t.why}`, { server: t.id }); }
            for (const id of said.keys()) if (!now.some(t => t.id === id)) said.delete(id);
            const health = new Map(fleet.health().map(h => [h.id, h]));
            for (const sv of settings.servers) {
                if (!sv.box || !boxes.isOnline(sv.box) || autoSent.has(sv.id)) continue;
                const inst = boxes.instanceAt(sv.box, sv.port);
                const h = health.get(sv.id ?? `${sv.ip}:${sv.port}`);
                if (!inst?.running || inst.uptimeSec < 120 || h?.online) continue;
                autoSent.add(sv.id);
                pushConfig(sv, 'empty');
                fleet.expectRestart(sv, true);
                events.add('warn', 'host', `${sv.name}: running on its box but not reporting here - sent it its Config file (applied once it is empty)`, { server: sv.id });
            }
        } catch (e) { log('warn', 'config watch', { error: e.message }); }
    }, 15_000);
    configWatch.unref?.();
    const routes = {
        'GET /status': () => ok({ players: store.allPlayers().length, servers: fleet.status() }),
        // Everything the overview page shows, in one call.
        'GET /overview': () => {
            const all = store.allPlayers(), health = withStates(fleet.health()), bx = boxes.list();
            const seats = health.flatMap(s => s.seats), queued = matchmaker.queuedPids();
            const inGame = all.filter(p => fleet.whereIs(p.name)).length;
            return ok({ registered: all.length, online: all.filter(isOnline).length, blocked: all.filter(p => p.blocked).length, inGame,
                custom: custom.view(), servers: health, waiting: matchmaker.waiting(), queued: queued.size, results: store.results().slice(-8).reverse(),
                seats: { total: seats.length, online: seats.filter(x => x.online).length, inMatch: seats.filter(x => x.online && x.flow === 3).length,
                    down: seats.filter(x => x.state === 'offline').length, resting: seats.filter(x => RESTING.has(x.state)).length },
                hosts: { total: bx.length, connected: bx.filter(b => b.online).length },
                events: events.counts(24 * 3600_000), recent: events.list({ limit: 12 }), problems: events.list({ limit: 8, level: ['warn', 'error'] }),
                alerts: troubles(), checks: healthChecks(health, bx), region: settings.regionName, uptimeSec: Math.round(process.uptime()), now: Date.now() });
        },
        'GET /events': (b, q) => ok({ events: events.list({ limit: Math.min(300, Number(q.get('limit')) || 100),
            level: q.get('level') === 'problems' ? ['warn', 'error'] : q.get('level') || null }) }),
        'GET /tickets': () => ok({ tickets: matchmaker.tickets().map(t => ({ ...t, players: t.players.map(nameOf), owner: nameOf(t.owner),
            placedOn: t.placedOn ? (settings.servers.find(s => t.placedOn.startsWith(s.id))?.name ?? t.placedOn) + (t.placedOn.endsWith('-spare') ? ' (warm spare)' : '') : null })) }),
        'GET /players/detail': (b, q) => {
            const p = store.byName(q.get('name') ?? '');
            if (!p) return fail('No such player');
            const key = p.name.toLowerCase();
            const matches = store.results().filter(r => (r.players ?? []).some(x => String(x.name).toLowerCase() === key)).slice(-20).reverse()
                .map(r => { const me = r.players.find(x => String(x.name).toLowerCase() === key); return { at: r.at, server: r.server, mode: r.mode, placement: me.placement, knockouts: me.knockouts, humans: r.humans }; });
            const ticket = matchmaker.tickets().find(t => ['QUEUED', 'SEARCHING'].includes(t.status) && t.players.includes(p.pid));
            return ok({ player: { number: p.number, name: p.name, launcher: !!p.tokenDigest, blocked: !!p.blocked, host: !!p.host, createdAt: p.createdAt, lastSeen: p.lastSeen,
                online: isOnline(p), ...statusOf(p), friends: store.friendsOf(p.pid).length,
                ticket: ticket ? { mode: ticket.mode, status: ticket.status, ageSec: ticket.ageSec, party: ticket.players.length } : null }, matches });
        },
        'GET /results': () => ok({ results: store.results().slice(-50).reverse() }),
        'GET /news': () => ok({ news: settings.news ?? [] }),
        // In-game news: the notices in the game's main menu (ingame-news.mjs). Games pick a change up at their next start.
        // Custom matches: the ones running, and creating or ending one from here (players join with the code in the game).
        'GET /custom-matches': () => ok({ ...custom.view(), modes: Object.keys(CUSTOM_MODES).map(n => ({ name: n, display: settings.modes.find(m => m.name === n)?.display ?? n, enabled: !!settings.modes.find(m => m.name === n)?.enabled })) }),
        'POST /custom-matches/create': b => {
            const code = cleanCode(b.code) || custom.newCode();
            const r = custom.create({ code, mode: String(b.mode ?? ''), owner: '', host: '', holdMs: 30 * 60_000, asked: { bots: b.bots, maxPlayers: b.maxPlayers, countdown: b.countdown } });
            return r.error ? fail(r.error) : ok({ code, server: r.match.server });
        },
        'POST /custom-matches/end': b => custom.end(cleanCode(b.code), 'ended on the admin page', true) ? ok() : fail('No custom match with that code'),
        'GET /ingame-news': () => ingameNews ? ok(ingameNews.view()) : fail('Not available'),
        'POST /ingame-news': b => {
            if (!ingameNews) return fail('Not available');
            const r = ingameNews.save(b);
            if (r.error) return fail(r.error);
            audit(`In-game news saved (${r.shown} shown)`);
            return ok(r);
        },
        'POST /ingame-news/reset': () => {
            if (!ingameNews) return fail('Not available');
            ingameNews.reset();
            audit('In-game news reset to the original notices');
            return ok();
        },
        'GET /settings': () => ok({ settings: { gamePort: settings.gamePort, launcherPort: settings.launcherPort, adminPort: settings.adminPort,
            bind: settings.bind, publicGameUrl: settings.publicGameUrl, inviteAddress: settings.inviteAddress ?? '', trustProxy: !!settings.trustProxy, regionName: settings.regionName,
            allowGameOnlyGuests: !!settings.allowGameOnlyGuests, matchTarget: settings.matchTarget ?? 30, odinKeySet: !!settings.odinAccessKey,
            weather: settings.weather ?? { cycle: false, show: 0, rain: 0 }, serverBackendUrl: settings.serverBackendUrl ?? '',
            defaultServerBackendUrl: `http://${defaultHost()}:${settings.gamePort}`, ...invite() } }),
        'POST /settings': b => {
            if (b.regionName !== undefined) {
                const r = text(b.regionName, 32);
                if (!r || !/^[\p{L}\p{N} ._-]{2,32}$/u.test(r)) return fail('Region names are 2-32 letters, digits, spaces, dots, dashes');
                settings.regionName = r;
            }
            if (b.allowGameOnlyGuests !== undefined) settings.allowGameOnlyGuests = b.allowGameOnlyGuests === true;
            if (b.matchTarget !== undefined) {
                const t = Number(b.matchTarget);
                if (!Number.isInteger(t) || t < 1 || t > 40) return fail('Players per match is 1-40');
                settings.matchTarget = t;
            }
            if (b.weather !== undefined) {
                const w = b.weather ?? {}, show = Number(w.show), rain = Number(w.rain);
                if (!Number.isInteger(show) || show < 0 || show > 12 || !Number.isInteger(rain) || rain < 0 || rain > 3) return fail('Bad weather values');
                settings.weather = { cycle: w.cycle === true, show, rain };
            }
            // The address players reach this machine on (the setup sets it: a home PC's public address, say).
            if (b.inviteAddress !== undefined) {
                const a = String(b.inviteAddress ?? '').trim();
                if (a && !/^[A-Za-z0-9.-]{1,253}$/.test(a)) return fail('Give an address like 203.0.113.10 or play.example.com');
                settings.inviteAddress = a;
            }
            // The community's ODIN access key (voice + text chat, from the 4Players ODIN console). Launchers get it at
            // sign-in and write it into the game's voice config; "" removes it (no chat box or voice in game).
            if (b.odinAccessKey !== undefined) {
                const k = String(b.odinAccessKey ?? '').trim();
                if (k && !/^[A-Za-z0-9+/=_-]{20,200}$/.test(k)) return fail('That doesn\'t look like an ODIN access key (copy it from the 4Players ODIN console)');
                if (k) settings.odinAccessKey = k; else delete settings.odinAccessKey;
            }
            if (b.serverBackendUrl !== undefined) {
                const u = String(b.serverBackendUrl).trim().replace(/\/+$/, '');
                if (u && !SERVER_URL_RE.test(u)) return fail('Use http://<address>:<port> - game servers cannot use https');
                settings.serverBackendUrl = u;
            }
            saveSettings(settingsFile, settings);
            audit('Settings changed: ' + Object.keys(b).join(', '));
            return ok();
        },
        'POST /modes/set': b => {
            const m = settings.modes.find(x => x.name === b.name);
            if (!m) return fail('No such mode');
            // Switching it on starts its servers: is there room for them?
            if (b.enabled === true && !m.enabled) {
                const its = settings.servers.filter(x => x.box && x.modes?.includes(m.name) && !modeOn(x));
                for (const boxId of new Set(its.map(x => x.box))) {
                    const here = its.filter(x => x.box === boxId);
                    const no = noRoom(boxId, here.reduce((a, x) => a + fleet.portsOf(x).length, 0), m.display ?? m.name, b.force);
                    if (no) return no;
                }
            }
            m.enabled = b.enabled === true;
            saveSettings(settingsFile, settings);
            audit(`Mode ${m.display ?? m.name}${m.restricted ? ' (custom)' : ''} switched ${m.enabled ? 'on' : 'off'}`);
            return ok({ name: m.name, enabled: m.enabled });
        },
        'GET /servers': () => ok({ servers: settings.servers.map(serverView),
            gamePort: settings.gamePort, serverBackendUrl: serverUrl(), defaultHost: defaultHost() }),
        'GET /server-options': () => ok({ groups: OPTION_GROUPS, options: SERVER_OPTIONS, spareOffset: SPARE_OFFSET }),
        'POST /servers/update': b => {
            const sv = settings.servers.find(s => s.id === b.id);
            if (!sv) return fail('No server with that id');
            const prevBox = sv.box;
            const next = { ...sv };
            if (b.name !== undefined) { const v = text(b.name, 64); if (!v) return fail('A server needs a name'); next.name = v; }
            if (b.region !== undefined) next.region = text(b.region, 32) || settings.regionName;
            if (b.maxPlayers !== undefined) { const v = Number(b.maxPlayers); if (!Number.isInteger(v) || v < 2 || v > 100) return fail('Max players is 2-100'); next.maxPlayers = v; }
            if (b.modes !== undefined) {
                const modes = Array.isArray(b.modes) ? b.modes.map(String) : [];
                if (!modes.length || modes.some(m => !settings.modes.some(x => x.name === m))) return fail('Pick at least one known mode');
                next.modes = modes;
            }
            if (b.box !== undefined) {
                if (b.box === '' || b.box === null) delete next.box;
                else if (!settings.boxes.some(x => x.id === b.box)) return fail('No such box');
                else next.box = b.box;
            }
            if (b.options !== undefined) {
                const { values, error } = checkOptions(b.options);
                if (error) return fail(error);
                next.options = { ...(sv.options ?? {}), ...values };
            }
            const clash = portClash(next, sv);
            if (clash) return fail(clash);
            // More seats (its warm spare switched on) or another host: is there room?
            const more = fleet.portsOf(next).length - (next.box === prevBox ? fleet.portsOf(sv).length : 0);
            if (next.box && more > 0 && modeOn(next)) { const no = noRoom(next.box, more, next.name, b.force); if (no) return no; }
            const oldPorts = fleet.portsOf(sv).map(Number);
            if (!next.box) delete sv.box;
            Object.assign(sv, next);
            saveSettings(settingsFile, settings);
            // Settings changed and its box is connected: the box gets the new Config file and restarts the server
            // once nobody is playing on it.
            const boxChanged = b.box !== undefined && next.box !== undefined && next.box !== prevBox;
            if (prevBox && prevBox !== sv.box && settings.boxes.some(x => x.id === prevBox)) boxes.enqueue(prevBox, { kind: 'remove', port: oldPorts[0], ports: oldPorts, label: sv.name });
            const pushed = (b.options !== undefined || boxChanged) && sv.box ? !!pushConfig(sv, 'empty') : false;
            if (pushed) fleet.expectRestart(sv, true);
            audit(`Server ${sv.name} edited${pushed ? ' - new settings sent to its box' : ''}`);
            return ok({ server: serverView(sv), pushed });
        },
        'GET /boxes': () => ok({ boxes: boxes.list(), backendUrl: serverUrl() }),
        'POST /boxes/add': b => {
            const box = boxes.add(b.name);
            audit(`Box ${box.name} added`);
            return ok({ box, backendUrl: serverUrl() });
        },
        'POST /boxes/remove': b => { boxes.remove(String(b.id ?? '')); audit(`Box ${b.id} removed`); return ok(); },
        'POST /boxes/new-key': b => { const box = boxes.newKey(String(b.id ?? '')); audit(`New key issued for box ${box.name}`); return ok({ box, backendUrl: serverUrl() }); },
        'POST /servers/power': b => {
            const sv = settings.servers.find(s => s.id === b.id);
            if (!sv) return fail('No server with that id');
            if (!sv.box) return fail('Pick the box this server runs on first (its Settings)');
            if (!['start', 'stop', 'restart'].includes(b.action)) return fail('action is start, stop or restart');
            // The host stops any server whose mode is off, so Start would be undone at once (12-06).
            if (b.action !== 'stop') {
                const its = settings.modes.filter(m => sv.modes?.includes(m.name));
                if (b.action === 'start') { const no = noRoom(sv.box, 0, sv.name, b.force); if (no) return no; }
                if (its.length && !its.some(m => m.enabled)) return fail(`${its[0].display ?? its[0].name} is switched off on the Matchmaking page - switch it on and the server can start`);
            }
            const ports = fleet.portsOf(sv);
            const which = b.seat === 'spare' ? ports.slice(1) : b.seat === 'both' ? ports : ports.slice(0, 1);
            if (!which.length) return fail('This server has no warm spare');
            for (const port of which) boxes.enqueue(sv.box, { kind: b.action, port, label: sv.name + (port !== ports[0] ? ' (spare)' : '') });
            if (b.action !== 'start') fleet.expectRestart(sv);
            audit(`${b.action[0].toUpperCase() + b.action.slice(1)} sent to ${sv.name}${b.seat === 'spare' ? ' (warm spare)' : b.seat === 'both' ? ' and its warm spare' : ''}`);
            return ok({ online: boxes.isOnline(sv.box) });
        },
        // One click on the Matchmaking page (12-06): a server for this mode on a box, with the box's own address and a free
        // port picked for the host; its box adds and starts it straight away. The mode is switched on with it.
        'POST /servers/quick-add': b => {
            // 'custom-match': a server for every custom mode at once.
            const mode = b.mode === 'custom-match' ? { name: 'battleroyale-solo-restricted', display: 'Custom matches', all: Object.keys(CUSTOM_MODES) } : settings.modes.find(m => m.name === String(b.mode ?? '') && !m.restricted);
            if (!mode) return fail('Pick a mode');
            const online = (settings.boxes ?? []).filter(x => boxes.isOnline(x.id));
            const box = b.box ? (settings.boxes ?? []).find(x => x.id === b.box) : online.length === 1 ? online[0] : null;
            if (!box) return fail(online.length ? 'Pick which host runs it' : 'Connect a host first (Hosts > Add a host)');
            const ip = text(b.ip, 64) || boxes.addressOf(box.id);
            if (!ip) return fail('The host has not reported its address yet - give it a minute, or type the address');
            const port = Number(b.port) || freePort(ip, mode.name);
            if (!port) return fail('No free game port left on that host');
            // Room for the server but not for its warm spare too: added without the spare, and the panel says so.
            const withSpare = fleet.portsOf({ ip, port, modes: mode.all ?? [mode.name] }).length;
            const noSpare = withSpare > 1 && (b.noSpare === true || !!noRoom(box.id, withSpare, '', b.force)) && !noRoom(box.id, 1, '');
            const r = routes['POST /servers/add']({ id: mode.all ? `custom-${port}` : undefined, ip, port, modes: mode.all ?? [mode.name], box: box.id, force: b.force === true, ...(noSpare ? { options: { WarmSpare: false } } : {}) });
            if (!r.success) return r;
            audit(`${mode.display ?? mode.name} server added on ${box.name} (${ip}:${port}) with one click`);
            return ok({ server: r.server, ip, port, box: box.id, pushed: r.pushed, noSpare, needsPort: `UDP ${port}` });
        },
        'POST /servers/push-config': b => {
            const sv = settings.servers.find(s => s.id === b.id);
            if (!sv) return fail('No server with that id');
            if (!sv.box) return fail('Pick the box this server runs on first (its Settings)');
            pushConfig(sv, ['now', 'empty', 'no'].includes(b.restart) ? b.restart : 'empty');
            if (b.restart !== 'no') fleet.expectRestart(sv, b.restart !== 'now');
            return ok({ online: boxes.isOnline(sv.box) });
        },
        'GET /servers/config': (b, q) => {
            const sv = settings.servers.find(s => s.id === q.get('id'));
            if (!sv) return fail('No server with that id');
            return ok({ fileName: configFileName(sv.modes?.[0]), file: configFile(sv, serverUrl()), backendUrl: serverUrl() });
        },
        'GET /modes': () => ok({ modes: settings.modes.map(m => ({ name: m.name, display: m.display ?? m.name, type: m.type ?? '', teamSize: m.teamSize ?? 1, restricted: !!m.restricted, enabled: !!m.enabled,
            servers: settings.servers.filter(s => (s.modes ?? []).includes(m.name)).length })), waiting: matchmaker.waiting() }),
        'POST /servers/add': b => {
            const ip = text(b.ip, 64) || defaultHost(), port = Number(b.port);
            if (!ip || !Number.isInteger(port) || port < 1 || port > 65535) return fail('ip and port are required');
            const opts = b.options === undefined ? { values: {} } : checkOptions(b.options);
            if (opts.error) return fail(opts.error);
            const modes = (Array.isArray(b.modes) ? b.modes : String(b.modes ?? '').split(',')).map(m => String(m).trim()).filter(Boolean);
            if (modes.some(m => CUSTOM_MODES[m]) && modes.some(m => !CUSTOM_MODES[m])) return fail('A custom-match server runs only custom modes - add another server for the rest');
            if (!modes.length || modes.some(m => !settings.modes.some(x => x.name === m))) return fail(`modes must be from: ${settings.modes.map(m => m.name).join(', ')}`);
            const sv = { id: text(b.id, 64) || `${modes[0]}-${port}`, name: text(b.name, 64) || defaultName(modes[0]), ip, port, secret: newSecret(),
                modes, region: text(b.region, 32) || settings.regionName, maxPlayers: Math.max(2, Math.min(100, Number(b.maxPlayers) || 40)), options: opts.values };
            // 'none' = run it by hand; nothing given = the host is worked out (its address, or the only one there is).
            if (b.box && b.box !== 'none') {
                if (!settings.boxes.some(x => x.id === b.box)) return fail('No such box');
                sv.box = String(b.box);
            } else if (b.box !== 'none') { const h = hostFor(ip); if (h) sv.box = h.id; }
            if (settings.servers.some(s => s.id === sv.id)) return fail('A server with that id exists');
            const clash = portClash(sv, null);
            if (clash) return fail(clash);
            if (sv.box) { const no = noRoom(sv.box, fleet.portsOf(sv).length, sv.name, b.force); if (no) return no; }
            settings.servers.push(sv);
            // Adding a server for a mode means wanting that mode on - the host stops any server whose mode is off.
            const off = settings.modes.filter(m => modes.includes(m.name) && !m.enabled);
            for (const m of off) m.enabled = true;
            saveSettings(settingsFile, settings);
            const pushed = sv.box ? !!pushConfig(sv, 'empty') : false, hostOnline = !!sv.box && boxes.isOnline(sv.box);
            if (pushed) addTried.set(sv.id, Date.now());
            audit(`Server ${sv.name} added (${sv.ip}:${sv.port})${pushed ? hostOnline ? ' - its host is starting it' : ' - its host starts it when it connects' : ''}${off.length ? ` - ${off.map(m => m.display ?? m.name).join(', ')} switched on` : ''}`);
            return ok({ server: serverView(sv), pushed, hostOnline, host: settings.boxes?.find(x => x.id === sv.box)?.name ?? '' });
        },
        'POST /servers/remove': b => {
            const gone = settings.servers.find(s => s.id === b.id);
            if (!gone) return fail('No server with that id');
            // Off the list = off its host too (it kept running there, refused and using memory).
            if (gone.box && settings.boxes?.some(x => x.id === gone.box)) boxes.enqueue(gone.box, { kind: 'remove', port: Number(gone.port), ports: [Number(gone.port), Number(gone.port) + SPARE_OFFSET].filter(p => p === Number(gone.port) || !settings.servers.some(x => x !== gone && x.box === gone.box && Number(x.port) === p)), label: gone.name });
            settings.servers = settings.servers.filter(s => s.id !== b.id);
            saveSettings(settingsFile, settings);
            audit(`Server ${b.id} removed`);
            return ok();
        },
        'POST /servers/new-secret': b => {
            const sv = settings.servers.find(s => s.id === b.id);
            if (!sv) return fail('No server with that id');
            sv.secret = newSecret();
            saveSettings(settingsFile, settings);
            audit(`New secret issued for ${sv.name}`);
            return ok({ server: serverView(sv) });
        },
        'GET /players': (b, q) => {
            const find = (q.get('q') || '').toLowerCase(), queued = matchmaker.queuedPids();
            return ok({ players: store.allPlayers().filter(p => !find || p.name.toLowerCase().includes(find)).slice(0, 500)
                .map(p => ({ number: p.number, name: p.name, launcher: !!p.tokenDigest, blocked: !!p.blocked, host: !!p.host, lastSeen: p.lastSeen, createdAt: p.createdAt, online: isOnline(p),
                    ...statusOf(p, queued) })),
                total: store.allPlayers().length });
        },
        'POST /players/block': b => {
            const p = store.byName(text(b.name, 64) ?? '');
            if (!p) return fail('No such player');
            store.setBlocked(p, b.blocked !== false);
            audit(`Player ${p.name} ${p.blocked ? 'blocked' : 'unblocked'}`);
            if (p.blocked) { realtime.dropPlayer(p.pid); launcher.kick(p.pid, 'Your account was blocked on this community'); }
            return ok({ name: p.name, blocked: p.blocked });
        },
        // Host tools: the in-game debug console and admin / debug commands on your servers (host-keys.mjs). For you and
        // people you trust - they can spawn items, change health, teleport and restart matches.
        'POST /players/host': b => {
            const p = store.byName(text(b.name, 64) ?? '');
            if (!p) return fail('No such player');
            const on = b.host !== false;
            if (on && p.blocked) return fail('Unblock the player first');
            store.setHost(p, on);
            if (!on) hostKeys?.revoke(p.pid);
            // Their game hears it within seconds (launcher -> game); every game server re-checks hosts every 10 s.
            const told = launcher.setHostTools?.(p.pid, on) ?? 0;
            audit(`Console access ${on ? 'given to' : 'taken from'} ${p.name}${told ? ' (their game was told at once)' : ''}`);
            return ok({ name: p.name, host: !!p.host, live: told > 0 });
        },
        'POST /players/rename': b => {
            const p = store.byName(text(b.name, 64) ?? '');
            const name = cleanName(b.to);
            if (!p || !name) return fail('Give an existing name and a valid new name');
            if (store.byName(name) && store.byName(name) !== p) return fail('That name is taken');
            const was = p.name;
            store.rename(p, name);
            audit(`Player ${was} renamed to ${name}`);
            return ok({ name });
        },
        'POST /news': b => {
            const items = Array.isArray(b.items) ? b.items.slice(0, 20) : [];
            settings.news = items.map((n, i) => ({ id: String(n.id ?? i), title: String(n.title ?? '').slice(0, 120), message: String(n.message ?? '').slice(0, 2000),
                priority: ['ESNP_High', 'ESNP_Medium', 'ESNP_Low'].includes(n.priority) ? n.priority : 'ESNP_Medium', start: String(n.start ?? '') }));
            saveSettings(settingsFile, settings);
            audit(`News updated (${settings.news.length} item${settings.news.length === 1 ? '' : 's'})`);
            return ok({ news: settings.news });
        },
    };

    // The admin key is needed once the backend is live: as soon as other machines can reach it (bind is not
    // 127.0.0.1 / localhost, or a public URL is set). While it only answers on this PC, the panel opens without one.
    // "adminKeyRequired": "always" in settings.json asks for it even then.
    const isLocalOnly = () => /^(127\.\d+\.\d+\.\d+|localhost|::1)$/.test(String(settings.bind)) && !settings.publicGameUrl;
    const keyRequired = () => settings.adminKeyRequired === 'always' || !isLocalOnly();
    const server = http.createServer(async (req, res) => {
        // Only requests addressed to this PC by name (stops DNS rebinding: a web page whose own name points at 127.0.0.1).
        if (!/^(127\.0\.0\.1|localhost|\[::1\])(:\d+)?$/.test(String(req.headers.host || ''))) { sendJson(res, 421, fail('Open the admin page as http://127.0.0.1:' + settings.adminPort)); return; }
        // The admin page itself (no key needed to load it; every action it takes needs the key once live).
        if (req.method === 'GET' && (req.url === '/' || req.url === '/index.html')) {
            res.writeHead(200, { 'content-type': 'text/html; charset=utf-8', 'cache-control': 'no-store', 'x-frame-options': 'DENY',
                'content-security-policy': "default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; connect-src 'self'; img-src 'self' data:; base-uri 'none'; form-action 'none'; frame-ancestors 'none'" });
            res.end(readFileSync(PAGE));
            return;
        }
        // Only this machine's own pages may call the API (the browser sends Origin on cross-site requests).
        const origin = String(req.headers.origin || '');
        if (origin && !/^http:\/\/(127\.0\.0\.1|localhost):\d+$/.test(origin)) { sendJson(res, 403, fail('Not allowed from another site')); return; }
        const url = new URL(req.url, 'http://localhost');
        // The admin account (admin-login.mjs): its session comes in the rvadmin cookie (HttpOnly, SameSite=Strict).
        const token = /(?:^|;\s*)rvadmin=([A-Za-z0-9_-]{20,})/.exec(String(req.headers.cookie || ''))?.[1] ?? '';
        const sessionOk = login.sessionOk(token);
        const given = String(req.headers['x-admin-key'] || '');
        const keyOk = !!given && timingSafeEqual(sha(given), sha(settings.adminKey));
        // The session id is 32 random bytes; the backend keeps only its hash (admin-login.mjs). Secure when served over HTTPS.
        const overTls = !!req.socket?.encrypted || String(req.headers['x-forwarded-proto'] || '').toLowerCase() === 'https';
        const cookie = t => `rvadmin=${t}; HttpOnly; SameSite=Strict; Path=/; Max-Age=${t ? 7 * 24 * 3600 : 0}${overTls ? '; Secure' : ''}`;
        const sendWith = (status, body, setCookie) => { res.setHeader('set-cookie', setCookie); sendJson(res, status, body); };
        if (req.method === 'GET' && url.pathname === '/auth-mode') {
            sendJson(res, 200, ok({ keyRequired: login.exists() || keyRequired(), localOnly: isLocalOnly(), account: login.exists(),
                signedIn: sessionOk, user: sessionOk || keyOk ? login.user() : '' }));
            return;
        }
        if (req.method === 'POST' && url.pathname.startsWith('/auth/')) {
            const b = await readJson(req, 8 * 1024).catch(() => ({}));
            const r = url.pathname === '/auth/setup' ? login.setup(b.user, b.password)
                : url.pathname === '/auth/login' ? login.login(b.user, b.password)
                : url.pathname === '/auth/logout' ? (login.logout(token), { out: true })
                : url.pathname === '/auth/password' ? (sessionOk || keyOk ? login.changePassword(b.current, b.next, token) : { error: 'Sign in first' })
                : url.pathname === '/auth/reset-login' ? (keyOk ? (login.reset(), { reset: true }) : { error: 'The admin key is needed for this' })
                : { error: 'Unknown sign-in route' };
            if (r.error) { sendJson(res, 200, fail(r.error)); return; }
            if (r.token) { audit(url.pathname === '/auth/setup' ? `Admin account ${login.user()} created` : `Admin ${login.user()} signed in`); sendWith(200, ok({ user: login.user() }), cookie(r.token)); return; }
            if (r.out) { sendWith(200, ok(), cookie('')); return; }
            if (r.changed) audit(`Admin ${login.user()} changed the password (other sessions signed out)`);
            if (r.reset) audit('Admin account removed with the admin key - the page asks for a new one');
            sendJson(res, 200, ok());
            return;
        }
        // With an admin account, every action needs its session (or the admin key); without one, the old rule.
        if (!keyOk && !sessionOk && (login.exists() || keyRequired() || given)) { sendJson(res, 401, fail('Sign in required')); return; }
        const fn = routes[`${req.method} ${url.pathname}`];
        if (!fn) { sendJson(res, 404, fail('Unknown admin route')); return; }
        try { sendJson(res, 200, await fn(req.method === 'POST' ? await readJson(req, 64 * 1024) : {}, url.searchParams)); }
        catch (e) { sendJson(res, e.status || 500, fail(e.status ? e.message : 'Admin action failed')); log('error', 'admin action failed', { error: e.message }); }
    });
    server.listen(settings.adminPort, '127.0.0.1');
    return server;
}
