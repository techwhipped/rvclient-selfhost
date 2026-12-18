#!/usr/bin/env node
// rVclient self-host supervisor: keeps your game servers running on one machine (Windows, or Linux under Wine).
//
//   node rv-supervisor.mjs                 reads ds-instances.json next to this file
//   node rv-supervisor.mjs other.json      reads that file instead
//
// What it does, and nothing else:
//   - starts every server listed in the config (a few seconds apart), each with its own port, mode and Config file;
//   - starts a server again when it exits on its own (crash), waiting longer if it keeps crashing;
//   - follows modes.json ({ "solo": true, "duos": false, ... }): a mode switched off stops its servers once nobody is
//     playing on them, switched on starts them again. The box agent writes that file from your admin panel;
//   - answers a small control API on 127.0.0.1 only (the box agent uses it): list, start, stop, restart, player counts.
// It never talks to the internet and opens nothing to other machines.
//
// Config (ds-instances.json):
// {
//   "exe": "../RumbleverseClient-Win64-Shipping.exe",      the game's server executable, relative to this folder
//   "args": ["-log", "-nullrhi", "-nosound"],               passed to every server first
//   "adminPort": 9988, "adminToken": "<random>",            control API (127.0.0.1 only; the token is required when set)
//   "modesFile": "modes.json",                              optional
//   "wine": true,                                           Linux: run the exe with wine (default: true on Linux)
//   "launchGapSec": 10,                                     seconds between two server starts
//   "instances": [
//     { "id": "solo-01", "port": 7777, "gameMode": 1, "config": "Config.solo.ini" },
//     { "id": "solo-01-spare", "port": 7877, "gameMode": 1, "config": "Config.solo.ini", "spareOf": "solo-01" }
//   ]
// }
// A server's mode is its id up to the first "-" (solo-01 -> solo). Game modes: 0 Playground, 1 Solos, 2 Duos,
// 3 Trios, 4 Squads.
import { spawn } from 'node:child_process';
import http from 'node:http';
import { readFileSync, writeFileSync, mkdirSync, existsSync, appendFileSync, readdirSync, readlinkSync, renameSync } from 'node:fs';
import { dirname, resolve, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { createHash, timingSafeEqual } from 'node:crypto';

const VERSION = 'rv-supervisor 1';
const here = dirname(fileURLToPath(import.meta.url));

export function loadConfig(path) {
    const raw = JSON.parse(readFileSync(path, 'utf8').replace(/^﻿/, ''));
    const base = dirname(path);
    const cfg = {
        exe: resolve(base, String(raw.exe || '../RumbleverseClient-Win64-Shipping.exe')),
        args: Array.isArray(raw.args) ? raw.args.map(String) : ['-log', '-nullrhi', '-nosound'],
        adminPort: Number(raw.adminPort) || 9988,
        adminToken: raw.adminToken ? String(raw.adminToken) : '',
        modesFile: raw.modesFile ? resolve(base, String(raw.modesFile)) : null,
        wine: raw.wine ?? process.platform === 'linux',
        launchGapSec: Math.max(0, Number(raw.launchGapSec ?? 10)),
        restartDelaySec: Math.max(1, Number(raw.restartDelaySec ?? 5)),
        logFile: raw.logFile === false ? null : resolve(base, String(raw.logFile || 'supervisor.log')),
        procRoot: raw.procRoot || '/proc',
        serverIni: raw.serverIni !== false,
        instances: [],
    };
    cfg.path = path;
    for (const d of Array.isArray(raw.instances) ? raw.instances : []) cfg.instances.push(parseInstance(d, cfg.instances));
    // An empty list is fine: every server was removed from the panel, and the next one is added from there.
    if (!Array.isArray(raw.instances)) throw new Error('no instances in the config');
    return cfg;
}

// One server of ds-instances.json, checked against the ones already there (ids and ports are unique).
export function parseInstance(d, existing = []) {
    const id = String(d?.id || '');
    if (!/^[A-Za-z0-9_.-]{1,64}$/.test(id) || existing.some(x => x.id === id)) throw new Error(`instance id "${id}" is missing, invalid or used twice`);
    const port = Number(d.port);
    if (!Number.isInteger(port) || port < 1 || port > 65535) throw new Error(`instance ${id}: bad port ${d.port}`);
    if (existing.some(x => x.port === port)) throw new Error(`instance ${id}: port ${port} is already used`);
    if (d.config && !/^Config\.[A-Za-z0-9_.-]{1,60}\.ini$/.test(String(d.config))) throw new Error(`instance ${id}: config must be named Config.<name>.ini`);
    return { id, port, gameMode: Number(d.gameMode) || 0, config: d.config ? String(d.config) : null,
        spareOf: d.spareOf ? String(d.spareOf) : null, args: Array.isArray(d.args) ? d.args.map(String) : [] };
}

export const modeOf = id => String(id).split('-')[0].toLowerCase();

// Engine settings every game server needs, written into the server's own config folder (<game>/Rumbleverse/<UserDir>/
// Saved/Config/WindowsClient) before it starts, so no mod pak is needed: boot straight onto the island in the Battle
// Royale game mode (Server.dll waits for it), and keep the whole island loaded (a headless server otherwise loads only
// the ground near its camera, and players fall through the rest). "serverIni": false in the config turns it off.
const BR_MODE = '/Game/Blueprints/Modes/BattleRoyale/SheikGameModeBR_BP.SheikGameModeBR_BP_C';
export const SERVER_INI = {
    'Engine.ini': {
        '/Script/EngineSettings.GameMapsSettings': { GameDefaultMap: '/Game/Maps/Island2/Island_P_2.Island_P_2',
            GlobalDefaultGameMode: BR_MODE, GlobalDefaultServerGameMode: BR_MODE },
        '/Script/Engine.StreamingSettings': { 's.WCStreamingDistanceScaler': '9' },
    },
    'Game.ini': {
        '/Script/IGSignificanceManager.IGSignificanceManager': { 'igs.ToggleProgressionSystem': '0' },
        'IGCozmoServerDedicatedServer': { AutoShutdownTime: '360.0' },
    },
};

// Sets keys in an ini text, section by section, keeping everything else as it is.
export function setIniKeys(text, sections) {
    const lines = text ? String(text).split(/\r?\n/) : [];
    for (const [section, keys] of Object.entries(sections)) {
        let start = lines.findIndex(l => l.trim().toLowerCase() === `[${section}]`.toLowerCase());
        if (start < 0) { if (lines.length && lines[lines.length - 1].trim() !== '') lines.push(''); lines.push(`[${section}]`); start = lines.length - 1; }
        let end = start + 1;
        while (end < lines.length && !/^\s*\[.*\]\s*$/.test(lines[end])) end++;
        for (const [k, v] of Object.entries(keys)) {
            const i = lines.slice(start + 1, end).findIndex(l => l.split('=')[0].trim().toLowerCase() === k.toLowerCase());
            if (i >= 0) lines[start + 1 + i] = `${k}=${v}`;
            else { lines.splice(end, 0, `${k}=${v}`); end++; }
        }
    }
    return lines.join('\r\n').replace(/(\r\n)*$/, '\r\n');
}

export function userConfigDir(cfg, d) {
    const own = [...cfg.args, ...d.args].map(a => a.match(/^-UserDir=(.+)$/i)).find(Boolean);
    return resolve(dirname(cfg.exe), '..', '..', own ? own[1].replace(/^"|"$/g, '') : 'UserServer', 'Saved', 'Config', 'WindowsClient');
}

export function writeServerIni(cfg, d) {
    if (cfg.serverIni === false) return;
    const dir = userConfigDir(cfg, d);
    mkdirSync(dir, { recursive: true });
    for (const [file, sections] of Object.entries(SERVER_INI)) {
        const p = join(dir, file);
        let old = '';
        try { old = readFileSync(p, 'utf8'); } catch (e) { if (e.code !== 'ENOENT') throw e; }   // no exists-then-read race
        const next = setIniKeys(old, sections);
        if (next !== old) { writeFileSync(p + '.tmp', next); renameSync(p + '.tmp', p); }
    }
}

export function launchArgs(cfg, d) {
    const own = [...cfg.args, ...d.args];
    return [...own, ...(own.some(a => /^-UserDir=/i.test(a)) ? [] : ['-UserDir=UserServer']),
        `-LOG=server-${d.id}.log`, `-RVInstance=${d.id}`, `-RVPort=${d.port}`, `-RVGameMode=${d.gameMode}`,
        ...(d.config ? [`-RVConfig=${d.config}`] : [])];
}

// Linux: the processes holding a UDP port (from /proc/net/udp[6] and each process's open sockets). Under Wine a
// server that died can leave a helper process holding its socket, and then every new start on that port fails.
export function udpPortHolders(port, procRoot = '/proc') {
    const inodes = new Set();
    for (const f of ['net/udp', 'net/udp6']) {
        let text = '';
        try { text = readFileSync(join(procRoot, f), 'utf8'); } catch { continue; }
        for (const line of text.split('\n').slice(1)) {
            const c = line.trim().split(/\s+/);
            if (c.length < 10) continue;
            const local = c[1] || '';
            if (parseInt(local.slice(local.lastIndexOf(':') + 1), 16) === port && c[9] !== '0') inodes.add(c[9]);
        }
    }
    if (!inodes.size) return [];
    const pids = [];
    for (const pid of readdirSync(procRoot).filter(n => /^\d+$/.test(n))) {
        let fds = [];
        try { fds = readdirSync(join(procRoot, pid, 'fd')); } catch { continue; }
        for (const fd of fds) {
            let target = '';
            try { target = readlinkSync(join(procRoot, pid, 'fd', fd)); } catch { continue; }
            const m = target.match(/^socket:\[(\d+)\]$/);
            if (m && inodes.has(m[1])) { pids.push(Number(pid)); break; }
        }
    }
    return pids;
}

export function createSupervisor(cfg, { spawnFn = spawn, now = () => Date.now(), log: logOut, holdersFn, killFn = (pid, sig) => process.kill(pid, sig) } = {}) {
    const log = msg => {
        // One event = one line: a server name or an error text can never start a fake log line (log injection).
        const line = `${new Date(now()).toISOString().replace('T', ' ').slice(0, 19)} ${String(msg).replace(/[\u2028\u2029]/g, ' ').replace(/\n|\r/g, ' ')}`;
        (logOut || console.log)(line);
        if (cfg.logFile) try { appendFileSync(cfg.logFile, line + '\n'); } catch { /* log file busy */ }
    };
    const servers = new Map(cfg.instances.map(d => [d.id, { def: d, child: null, pid: 0, startedAt: 0, want: true, held: false,
        crashes: 0, recentCrashes: 0, timer: null, stopping: false, players: null, stopWhenEmpty: false }]));
    let nextLaunchAt = 0, modes = {}, modesText = '', closed = false;

    function freeLeftoverPort(s) {
        if (!cfg.wine && !holdersFn) return;
        let pids = [];
        try { pids = (holdersFn || (p => udpPortHolders(p, cfg.procRoot)))(s.def.port); } catch { return; }
        const ours = new Set([...servers.values()].filter(x => x.child && x !== s).map(x => x.pid));
        for (const pid of pids) {
            if (ours.has(pid) || pid === process.pid) continue;
            log(`[${s.def.id}] port ${s.def.port} was still held by process ${pid} (left over from an earlier run) - closing it`);
            try { killFn(pid, 'SIGKILL'); } catch (e) { log(`[${s.def.id}] could not close process ${pid}: ${e.message}`); }
        }
    }

    function launchNow(s) {
        s.timer = null;
        if (closed || s.child || !s.want) return;
        freeLeftoverPort(s);
        try { writeServerIni(cfg, s.def); } catch (e) { log(`[${s.def.id}] could not write its engine settings: ${e.message}`); }
        const args = launchArgs(cfg, s.def);
        const [cmd, argv] = cfg.wine ? ['wine', [cfg.exe, ...args]] : [cfg.exe, args];
        const env = cfg.wine ? { ...process.env, WINEDEBUG: process.env.WINEDEBUG ?? '-all', WINEDLLOVERRIDES: process.env.WINEDLLOVERRIDES ?? 'dxgi=n,b' } : process.env;
        let child;
        try { child = spawnFn(cmd, argv, { cwd: dirname(cfg.exe), env, stdio: 'ignore', detached: process.platform !== 'win32', windowsHide: true }); }
        catch (e) { log(`[${s.def.id}] could not start: ${e.message}`); scheduleRestart(s); return; }
        s.child = child; s.pid = child.pid || 0; s.startedAt = now(); s.stopping = false; s.stopWhenEmpty = false;
        log(`[${s.def.id}] started on port ${s.def.port} (pid ${s.pid}${s.def.config ? ', ' + s.def.config : ''})`);
        child.on('error', e => log(`[${s.def.id}] ${e.message}`));
        child.on('exit', (code, signal) => {
            if (s.child !== child) return;
            s.child = null; s.pid = 0;
            const ranSec = Math.round((now() - s.startedAt) / 1000);
            if (s.stopping || !s.want) { log(`[${s.def.id}] stopped`); s.stopping = false; return; }
            // Code 0 is Server.dll's own end-of-match restart (AutoRestarts): planned, not a crash (12-06: the panel showed
            // "1 crash" after every finished match). Anything else - another code, or killed by a signal - is a crash.
            if (code === 0 && !signal) {
                s.restarts = (s.restarts ?? 0) + 1; s.recentCrashes = 0;
                log(`[${s.def.id}] restarted itself for the next match after ${ranSec}s - starting it again`);
            } else {
                s.crashes++;
                s.recentCrashes = ranSec < 120 ? s.recentCrashes + 1 : 0;
                s.lastCrash = { at: now(), signal: signal || '', code: code ?? null, ranSec };   // the panel says why a server didn't start
                log(`[${s.def.id}] stopped unexpectedly (${signal || 'code ' + code}) after ${ranSec}s - starting it again`);
            }
            scheduleRestart(s);
        });
    }

    function scheduleRestart(s) {
        clearTimeout(s.timer);
        const delay = Math.min(120, cfg.restartDelaySec * 2 ** Math.min(5, s.recentCrashes)) * 1000;
        s.timer = setTimeout(() => launch(s), delay);
    }

    function launch(s) {
        clearTimeout(s.timer); s.timer = null;
        if (closed || s.child || !s.want) return;
        const t = now(), at = Math.max(t, nextLaunchAt);
        nextLaunchAt = at + cfg.launchGapSec * 1000;
        if (at > t) s.timer = setTimeout(() => launchNow(s), at - t);
        else launchNow(s);
    }

    function kill(s) {
        if (!s.child) return Promise.resolve();
        const child = s.child;
        s.stopping = true;
        return new Promise(res => {
            const done = () => { clearTimeout(t); res(); };
            child.once('exit', done);
            const t = setTimeout(() => { try { killFn(process.platform === 'win32' ? child.pid : -child.pid, 'SIGKILL'); } catch { /* gone */ } res(); }, 10_000);
            try {
                if (process.platform === 'win32') child.kill();
                else killFn(-child.pid, 'SIGTERM');   // the whole process group: wine and the server under it
            } catch { try { child.kill(); } catch { /* gone */ } }
        });
    }

    async function start(id) { const s = get(id); s.want = true; s.held = false; s.recentCrashes = 0; launch(s); }
    async function stop(id) { const s = get(id); s.want = false; s.held = true; clearTimeout(s.timer); s.timer = null; await kill(s); }
    async function restart(id) { const s = get(id); s.want = true; s.held = false; await kill(s); s.recentCrashes = 0; launch(s); }
    function get(id) { const s = servers.get(id); if (!s) throw Object.assign(new Error(`no server "${id}"`), { status: 404 }); return s; }

    // modes.json: off = stop once empty (a player count of 0, or no count at all - nobody reported playing); on = start
    // again unless it was stopped by hand.
    function applyModes() {
        if (!cfg.modesFile) return;
        let text = '';
        try { text = existsSync(cfg.modesFile) ? readFileSync(cfg.modesFile, 'utf8') : ''; } catch { return; }
        if (text !== modesText) {
            modesText = text;
            try { modes = text.trim() ? JSON.parse(text.replace(/^﻿/, '')) : {}; } catch { log('modes file is not valid JSON - ignored'); return; }
        }
        for (const s of servers.values()) {
            const on = modes[modeOf(s.def.id)];
            if (on === true && !s.want && !s.held) { s.want = true; log(`[${s.def.id}] mode ${modeOf(s.def.id)} on`); launch(s); }
            if (on === false && s.want) {
                if (!s.child || !(s.players > 0)) { s.want = false; clearTimeout(s.timer); s.timer = null; log(`[${s.def.id}] mode ${modeOf(s.def.id)} off`); kill(s); }
                else if (!s.stopWhenEmpty) { s.stopWhenEmpty = true; log(`[${s.def.id}] mode ${modeOf(s.def.id)} off - stops once its ${s.players} player(s) are done`); }
            }
        }
    }

    function view() {
        return [...servers.values()].map(s => ({ id: s.def.id, mode: modeOf(s.def.id), port: s.def.port, gameMode: s.def.gameMode, config: s.def.config,
            spareOf: s.def.spareOf, running: !!s.child, pid: s.pid || null, held: s.held, wanted: s.want, players: s.players, crashes: s.crashes, restarts: s.restarts ?? 0,
            recentCrashes: s.recentCrashes, lastCrash: s.lastCrash ? { agoSec: Math.round((now() - s.lastCrash.at) / 1000), signal: s.lastCrash.signal, code: s.lastCrash.code, ranSec: s.lastCrash.ranSec } : null,
            uptimeSec: s.child ? Math.round((now() - s.startedAt) / 1000) : 0, relaunchPending: !!s.timer && !s.child }));
    }

    function setPlayers(map) {
        for (const s of servers.values()) {
            const v = map?.[s.def.port] ?? map?.[String(s.def.port)];
            if (v !== undefined) s.players = Math.max(0, Number(v) || 0);
        }
        applyModes();
    }

    const sha = v => createHash('sha256').update(String(v)).digest();
    const api = http.createServer((req, res) => {
        const send = (code, obj) => { res.writeHead(code, { 'content-type': 'application/json' }); res.end(JSON.stringify(obj)); };
        if (cfg.adminToken && !timingSafeEqual(sha(req.headers['x-admin-token'] || ''), sha(cfg.adminToken))) return send(401, { success: false, error: 'wrong or missing x-admin-token' });
        let body = '';
        req.on('data', c => { body += c; if (body.length > 65536) req.destroy(); });
        req.on('end', async () => {
            try {
                const url = new URL(req.url, 'http://127.0.0.1');
                if (req.method === 'GET' && url.pathname === '/instances') return send(200, { success: true, version: VERSION, instances: view() });
                if (req.method === 'POST' && url.pathname === '/players') { setPlayers(JSON.parse(body || '{}')); return send(200, { success: true }); }
                if (req.method === 'POST' && url.pathname === '/instances') { const d = addInstance(JSON.parse(body || '{}')); return send(200, { success: true, instance: d }); }
                const m = url.pathname.match(/^\/instances\/([^/]+)\/(start|stop|restart|remove)$/);
                if (req.method === 'POST' && m) {
                    const id = decodeURIComponent(m[1]);
                    await { start, stop, restart, remove: removeInstance }[m[2]](id);
                    log(`[${id}] ${m[2]} (control API)`);
                    return send(200, { success: true });
                }
                send(404, { success: false, error: 'unknown call' });
            } catch (e) { send(e.status || 400, { success: false, error: e.message }); }
        });
    });

    // A new server added from the panel (box agent "add"): kept in ds-instances.json and started if its mode is on.
    function addInstance(raw) {
        const d = parseInstance(raw, cfg.instances);
        cfg.instances.push(d);
        const s = { def: d, child: null, pid: 0, startedAt: 0, want: modes[modeOf(d.id)] !== false, held: false,
            crashes: 0, recentCrashes: 0, timer: null, stopping: false, players: null, stopWhenEmpty: false };
        servers.set(d.id, s);
        if (cfg.path) {   // (removeInstance below writes the same file)
            const file = JSON.parse(readFileSync(cfg.path, 'utf8').replace(/^﻿/, ''));
            file.instances = [...(file.instances ?? []).filter(x => x.id !== d.id), { id: d.id, port: d.port, gameMode: d.gameMode, config: d.config, ...(d.spareOf ? { spareOf: d.spareOf } : {}), ...(d.args.length ? { args: d.args } : {}) }];
            writeFileSync(cfg.path + '.tmp', JSON.stringify(file, null, 2));
            renameSync(cfg.path + '.tmp', cfg.path);
        }
        log(`[${d.id}] added on port ${d.port}${s.want ? '' : ' (its mode is off - starts when switched on)'}`);
        if (s.want) launch(s);
        return d;
    }

    // Taken off this machine from the panel: stopped, and gone from ds-instances.json (its Config file stays).
    async function removeInstance(id) {
        const s = get(id);
        s.want = false; s.held = true; clearTimeout(s.timer); s.timer = null;
        servers.delete(id);
        cfg.instances = cfg.instances.filter(x => x.id !== id);
        if (cfg.path) {
            const file = JSON.parse(readFileSync(cfg.path, 'utf8').replace(/^\uFEFF/, ''));
            file.instances = (file.instances ?? []).filter(x => x.id !== id);
            writeFileSync(cfg.path + '.tmp', JSON.stringify(file, null, 2));
            renameSync(cfg.path + '.tmp', cfg.path);
        }
        await kill(s);
    }

    let modesTimer = null;
    return {
        servers, view, start, stop, restart, setPlayers, applyModes, api, addInstance, removeInstance,
        run() {
            log(`${VERSION}: ${servers.size} server(s), exe ${cfg.exe}${cfg.wine ? ' (under wine)' : ''}`);
            applyModes();
            for (const s of servers.values()) if (s.want) launch(s);
            modesTimer = setInterval(applyModes, 5000);
            return new Promise((res, rej) => { api.once('error', rej); api.listen(cfg.adminPort, '127.0.0.1', () => { log(`control API on 127.0.0.1:${cfg.adminPort}`); res(); }); });
        },
        async close() {
            closed = true;
            clearInterval(modesTimer);
            api.close();
            await Promise.all([...servers.values()].map(s => { clearTimeout(s.timer); s.want = false; return kill(s); }));
        },
    };
}

if (process.argv[1] && resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
    const path = resolve(process.argv[2] || join(here, 'ds-instances.json'));
    let sup;
    try { sup = createSupervisor(loadConfig(path)); }
    catch (e) { console.error(`rv-supervisor: ${path}: ${e.message}`); process.exit(1); }
    sup.run().catch(e => { console.error(`rv-supervisor: control API port: ${e.message}`); process.exit(1); });
    let closing = false;
    const quit = async () => { if (closing) return; closing = true; console.log('stopping every server...'); await sup.close(); process.exit(0); };
    process.on('SIGINT', quit); process.on('SIGTERM', quit);
}
