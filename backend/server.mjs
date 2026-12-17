#!/usr/bin/env node
// rVclient reference backend (self-host edition). Node.js 20+, no packages to install.
//
//   node backend/server.mjs [--data <folder>] [--quiet]
//
// First start creates <data>/settings.json (ports, admin key, your game servers) and <data>/players.json.
import http from 'node:http';
import { join, dirname, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { makeLogger } from './src/util.mjs';
import { loadSettings, saveSettings } from './src/settings.mjs';
import { openStore } from './src/store.mjs';
import { makeLimiter, DEFAULT_LIMITS } from './src/limits.mjs';
import { readJson, sendJson, fail, baseUrl, callerAddress } from './src/http.mjs';
import { makeRealtime } from './src/realtime.mjs';
import { makeSocial } from './src/social.mjs';
import { makeGroups } from './src/groups.mjs';
import { makeFleet } from './src/fleet.mjs';
import { makeMatchmaker } from './src/matchmaker.mjs';
import { makeCustom } from './src/custom.mjs';
import { makeGameApi } from './src/game-api.mjs';
import { makeLauncherService } from './src/launcher-service.mjs';
import { startAdmin } from './src/admin.mjs';
import { makeBoxes } from './src/boxes.mjs';
import { makeEvents } from './src/events.mjs';
import { joinAddressFor } from './src/join-address.mjs';
import { makeHostKeys } from './src/host-keys.mjs';

const here = dirname(fileURLToPath(import.meta.url));
const argv = process.argv.slice(2);
const opt = name => { const i = argv.indexOf(name); return i >= 0 ? argv[i + 1] : undefined; };
const dataDir = resolve(opt('--data') ?? join(here, 'data'));
const log = makeLogger(argv.includes('--quiet'));

const settingsFile = join(dataDir, 'settings.json');
const settings = loadSettings(settingsFile);
const store = openStore(join(dataDir, 'players.json'), { log });
const events = makeEvents();
const limits = makeLimiter({ ...DEFAULT_LIMITS, ...(settings.limits ?? {}) });
const realtime = makeRealtime({ log });
const social = makeSocial({ store, realtime, limits });
const groups = makeGroups({ store, realtime, limits, log, dataDir });
const hostKeys = makeHostKeys();
const fleet = makeFleet({ settings, store, limits, log, events, waitingFor: mode => matchmaker.waiting()[mode] ?? 0, hostKeys });
const custom = makeCustom({ settings, fleet, dataDir, events, log });
// Where each signed-in game last called from, for joinAddress (a tailnet / LAN / same-PC player gets the host's address there).
const playerAddress = new Map(), joinSaid = new Set();
// A server's address as seen from one caller (every mode: matchmaking tickets, custom matches, warm spares and the
// in-game Servers tab all go through here). Servers not on a connected host keep their own address.
const addressFor = (from, ip) => {
    const sv = settings.servers.find(s => s.ip === ip && s.box);
    const host = sv ? boxes.hostOf(sv.box) : null;
    return host ? joinAddressFor(from, ip, host.addresses, host.local) : ip;
};
const joinAddress = (pid, ip) => {
    const to = addressFor(playerAddress.get(pid), ip);
    const said = `${pid}|${to}`;   // once per player and address (the game asks for its ticket every few seconds)
    if (to !== ip && !joinSaid.has(said)) { if (joinSaid.size > 5000) joinSaid.clear(); joinSaid.add(said); log('info', 'player joins on the host address of their own network', { player: pid, server: ip, address: to }); }
    return to;
};
const matchmaker = makeMatchmaker({ settings, fleet, groups, realtime, limits, log, events, dataDir, custom, joinAddress, nameOf: pid => store.player(pid)?.name ?? '', prefsOf: pid => store.player(pid)?.prefs });
fleet.setCustom(custom, matchmaker.placedAt);
custom.onRestart(sv => { if (sv.box) boxes.enqueue(sv.box, { kind: 'restart', port: Number(sv.port), label: sv.name }); });
const gameApi = makeGameApi({ settings, store, social, groups, matchmaker, realtime, limits, dir: here, dataDir, log,
    noteAddress: (pid, address) => { if (playerAddress.size > 20000) playerAddress.clear(); playerAddress.set(pid, address); } });
const boxes = makeBoxes({ settings, saveSettings: () => saveSettings(settingsFile, settings), limits, log, events,
    playersByPort: boxId => fleet.playersByPort(boxId) });
fleet.setHostOnline(boxId => boxes.isOnline(boxId));
const launcher = makeLauncherService({ settings, store, social, fleet, matchmaker, limits, log, custom, addressFor, hostKeys });

realtime.onJoin((pid, ns) => {
    if (ns === '/party') groups.greet(pid);
    if (ns === '/matchmaking') matchmaker.resend(pid);
    if (ns === '/friends') for (const ms of [0, 4000, 12000]) setTimeout(() => realtime.push(pid, '/friends', 'friends_list_updated', {}), ms).unref?.();
});
realtime.onEvent(async (pid, ns, event, data) => {
    if (ns === '/party') return groups.handle(pid, event, data);
    if (ns === '/messages' && event === 'send_player_message') {
        const to = store.player(typeof data.to_player_id === 'string' ? data.to_player_id : '');
        const message = typeof data.message === 'string' && data.message.length <= 1000 ? data.message : null;
        if (!to || !message) return { success: false, error: 'Invalid message' };
        if (!limits.take('message', pid)) return { success: false, error: 'Slow down' };
        if (!store.areFriends(pid, to.pid) || store.blocksOf(to.pid).includes(pid)) return { success: false, error: 'You can only message friends' };
        realtime.push(to.pid, '/messages', 'message_received', { from_player_id: pid, message });
        return { success: true, error: '' };
    }
    return { success: false, error: 'Unimplemented event' };
});

// One HTTP port for the game API, the game-server API and the game's Socket.IO channel.
const gameServer = http.createServer(async (req, res) => {
    try {
        const url = new URL(req.url, 'http://localhost');
        const route = url.pathname.replace(/\/+$/, '') || '/';
        // The rVclient Self-Host launcher looks a community up here: where its launcher service and game API are.
        if (req.method === 'GET' && route === '/selfhost.json') {
            const gameApiUrl = baseUrl(req, settings);
            let host = '127.0.0.1';
            try { host = new URL(gameApiUrl).hostname; } catch { /* default */ }
            const launcherUrl = settings.publicLauncherUrl || `ws://${host.includes(':') ? '[' + host + ']' : host}:${settings.launcherPort}`;
            // Asked from this PC (the host's own launcher): where its admin panel is. Nobody else gets it - it only answers locally anyway.
            const local = /^(127.|::1$|::ffff:127.)/.test(req.socket.remoteAddress || '');
            sendJson(res, 200, { app: 'rvclient-selfhost', name: settings.regionName, launcherUrl, gameApiUrl, ...(local ? { adminUrl: `http://127.0.0.1:${settings.adminPort}/` } : {}) });
            return;
        }
        if (req.method === 'GET' && route.startsWith('/titlestorage/file/')) { gameApi.serveTitleFile(req, res, route.slice('/titlestorage/file/'.length)); return; }
        if (route.startsWith('/dedicatedserver/') || route.startsWith('/box/')) {
            const fn = fleet.routes[route] ?? boxes.routes[route];
            if (!fn || req.method !== 'POST') { sendJson(res, 404, fail('Unknown route')); return; }
            sendJson(res, 200, fn(await readJson(req, 512 * 1024), callerAddress(req, settings.trustProxy)));
            return;
        }
        if (req.method !== 'POST' && req.method !== 'GET') { sendJson(res, 405, fail('Method not allowed')); return; }
        const body = req.method === 'POST' ? await readJson(req) : {};
        const [status, reply] = await gameApi.call(route, body, req);
        sendJson(res, status, reply);
    } catch (e) {
        if (!res.headersSent) sendJson(res, e.status || 500, fail(e.status ? e.message : 'Server error'));
        if (!e.status) log('error', 'request failed', { url: req.url?.slice(0, 120), error: e.message });
    }
});
gameServer.on('upgrade', (req, socket, head) => {
    const url = new URL(req.url, 'http://localhost');
    const player = url.pathname.replace(/\/+$/, '') === '/socket.io' ? gameApi.signedInPlayer(req) : null;
    if (!player) { socket.end('HTTP/1.1 401 Unauthorized\r\nConnection: close\r\n\r\n'); return; }
    realtime.attach(req, socket, head, player.pid);
});
gameServer.headersTimeout = 15_000;
gameServer.requestTimeout = 30_000;
gameServer.listen(settings.gamePort, settings.bind);

const launcherServer = http.createServer((req, res) => { res.writeHead(426, { 'content-type': 'text/plain' }); res.end('WebSocket only\n'); });
launcherServer.on('upgrade', (req, socket, head) => launcher.attach(req, socket, head));
launcherServer.listen(settings.launcherPort, settings.bind);

events.add('info', 'backend', `Backend started - ${settings.servers.length} game server(s), ${(settings.boxes ?? []).length} box(es) on the list`);
const admin = startAdmin({ settings, settingsFile, store, fleet, boxes, events, realtime, launcher, matchmaker, log, ingameNews: gameApi.ingameNews, custom, hostKeys });

log('info', `game API + game servers on ${settings.bind}:${settings.gamePort}, launcher service on ${settings.bind}:${settings.launcherPort}, admin on 127.0.0.1:${settings.adminPort}`);
log('info', `data folder ${dataDir} - ${settings.servers.length} game server(s) on the list`);
if (!settings.servers.length) log('warn', 'no game servers yet: node backend/manage.mjs servers add --ip <ip> --port <port> --modes battleroyale-solo');

function shutdown() {
    log('info', 'stopping');
    try { store.flush(); } catch (e) { log('error', 'final save failed', { error: e.message }); }
    try { gameApi.flushSessions(); groups.flush(); matchmaker.flush(); custom.flush(); } catch { /* logged inside */ }
    gameServer.close(); launcherServer.close(); admin.close(); matchmaker.stopTimer(); limits.stop();
    setTimeout(() => process.exit(0), 300).unref();
}
process.on('SIGINT', shutdown);
process.on('SIGTERM', shutdown);
