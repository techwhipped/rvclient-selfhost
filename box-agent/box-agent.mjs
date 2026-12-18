#!/usr/bin/env node
// rVclient box agent (self-host). Runs on the machine with your game servers, next to the server kit's supervisor,
// and lets your backend's admin panel start / stop / restart those servers and update their Config files.
//
//   node box-agent.mjs                      reads box-agent.json next to this file
//   node box-agent.mjs --backend http://192.168.1.20:9977 --box home-pc --key <box key>   (writes box-agent.json)
//
// box-agent.json: { "backend": "...", "box": "...", "key": "...",
//                   "supervisorConfig": "../RVSupervisor/ds-instances.json", "serverDir": ".." }
// It only ever connects OUT to your backend; it opens no port. It does nothing but the four commands below, plus
// following the panel's mode switches (Matchmaking page): a mode switched off stops its servers (after their match if
// someone is playing), switched on starts them.
import { readFileSync, writeFileSync, renameSync, existsSync, copyFileSync } from 'node:fs';
import { join, dirname, resolve, basename } from 'node:path';
import { fileURLToPath } from 'node:url';
import os from 'node:os';

const VERSION = 'box-agent 3';
const here = dirname(fileURLToPath(import.meta.url));
const cfgFile = join(here, 'box-agent.json');
const argv = process.argv.slice(2);
const arg = n => { const i = argv.indexOf('--' + n); return i >= 0 ? argv[i + 1] : undefined; };
const log = (...a) => console.log(new Date().toISOString().slice(11, 19), ...a);

// Read it if it is there - no "exists, then read" (file-system race).
let cfg = {};
try { cfg = JSON.parse(readFileSync(cfgFile, 'utf8').replace(/^﻿/, '')); } catch (e) { if (e.code !== 'ENOENT') throw e; }
if (arg('backend') || arg('box') || arg('key')) {
    cfg = { supervisorConfig: '../RVSupervisor/ds-instances.json', serverDir: '..', ...cfg,
        ...(arg('backend') ? { backend: arg('backend') } : {}), ...(arg('box') ? { box: arg('box') } : {}), ...(arg('key') ? { key: arg('key') } : {}) };
    writeFileSync(cfgFile + '.tmp', JSON.stringify(cfg, null, 2) + '\n');
    renameSync(cfgFile + '.tmp', cfgFile);   // temp file + rename: never a half-written config
    log(`saved ${cfgFile}`);
}
for (const k of ['backend', 'box', 'key']) if (!cfg[k]) { console.error(`box-agent: "${k}" missing - run: node box-agent.mjs --backend <url> --box <id> --key <key>`); process.exit(1); }
const backend = String(cfg.backend).replace(/\/+$/, '');
if (!/^https?:\/\//.test(backend)) { console.error('box-agent: backend must start with http:// or https://'); process.exit(1); }
const serverDir = resolve(here, cfg.serverDir ?? '..');
const supCfgPath = resolve(here, cfg.supervisorConfig ?? '../RVSupervisor/ds-instances.json');

// The supervisor's local API (127.0.0.1 only), address and token from its own config file.
function supervisor() {
    let s = {};
    try { s = JSON.parse(readFileSync(supCfgPath, 'utf8').replace(/^﻿/, '')); } catch { /* defaults */ }
    return { url: `http://127.0.0.1:${Number(s.adminPort) || 9988}`, token: s.adminToken ? String(s.adminToken) : '',
        modesFile: s.modesFile ? resolve(dirname(supCfgPath), String(s.modesFile)) : null };
}
// The supervisor's name for a server's mode: its id up to the first '-' (solo-01 -> solo, solo-01-spare -> solo).
const modeKeyOf = inst => String(inst.mode || inst.id || '').split('-')[0].toLowerCase();

// Mode switches from the panel ({ solo: true, duos: false, ... }). With a modes file the supervisor does it all
// (it re-reads the file every few seconds); without one this agent starts / stops those servers itself.
let modesApplied = '', modeStops = new Set();
async function applyModes(modes) {
    if (!modes || typeof modes !== 'object') return;
    const sig = JSON.stringify(modes);
    const { modesFile } = supervisor();
    if (modesFile) {
        if (sig === modesApplied) return;
        let cur = {};
        try { cur = JSON.parse(readFileSync(modesFile, 'utf8')) || {}; } catch { /* new file */ }
        const next = { ...cur };
        for (const [k, v] of Object.entries(modes)) if (/^[a-z0-9_]{1,32}$/.test(k) && typeof v === 'boolean') next[k] = v;
        if (JSON.stringify(next) !== JSON.stringify(cur)) {
            writeFileSync(modesFile + '.tmp', JSON.stringify(next, null, 2)); renameSync(modesFile + '.tmp', modesFile);
            log(`modes: ${Object.entries(next).map(([k, v]) => `${k} ${v ? 'on' : 'off'}`).join(', ')}`);
        }
        modesApplied = sig;
        return;
    }
    for (const i of instances) {
        const on = modes[modeKeyOf(i)];
        if (on === undefined) continue;
        if (on && !i.running && !i.held && sig !== modesApplied) { await sup('POST', `/instances/${encodeURIComponent(i.id)}/start`).catch(() => {}); log(`mode ${modeKeyOf(i)} on - started ${i.id}`); }
        if (on) { modeStops.delete(i.id); continue; }
        if (i.running && (Number(i.players) || 0) === 0) { await sup('POST', `/instances/${encodeURIComponent(i.id)}/stop`).catch(() => {}); modeStops.delete(i.id); log(`mode ${modeKeyOf(i)} off - stopped ${i.id}`); }
        else if (i.running && !modeStops.has(i.id)) { modeStops.add(i.id); log(`mode ${modeKeyOf(i)} off - ${i.id} stops once its match is over`); }
    }
    modesApplied = sig;
}
async function supPost(path, body) {
    const { url, token } = supervisor();
    const r = await fetch(url + path, { method: 'POST', headers: { 'content-type': 'application/json', ...(token ? { 'x-admin-token': token } : {}) },
        body: JSON.stringify(body), signal: AbortSignal.timeout(5000) });
    if (!r.ok) throw new Error(`supervisor answered ${r.status}`);
}
async function supPostJson(path, body) {
    const { url, token } = supervisor();
    const r = await fetch(url + path, { method: 'POST', headers: { 'content-type': 'application/json', ...(token ? { 'x-admin-token': token } : {}) },
        body: JSON.stringify(body), signal: AbortSignal.timeout(15_000) });
    const j = await r.json().catch(() => ({}));
    if (!r.ok || j.success === false) throw new Error(j.error || `supervisor answered ${r.status}`);
    return j;
}
async function sup(method, path) {
    const { url, token } = supervisor();
    const r = await fetch(url + path, { method, headers: token ? { 'x-admin-token': token } : {}, signal: AbortSignal.timeout(15_000) });
    const j = await r.json().catch(() => ({}));
    if (!r.ok || j.success === false) throw new Error(j.error || `supervisor answered ${r.status}`);
    return j;
}

// This machine, for the panel's Hosts page: CPU use since the last poll, memory, uptime, its addresses.
// (Network traffic is not measured: Node has no portable way to read it.)
let cpuPrev = null;
function hostInfo() {
    const t = os.cpus().reduce((a, c) => { const v = c.times; a.idle += v.idle; a.total += v.user + v.nice + v.sys + v.idle + v.irq; return a; }, { idle: 0, total: 0 });
    let cpuPct = null;
    if (cpuPrev && t.total > cpuPrev.total) cpuPct = Math.round(1000 * (1 - (t.idle - cpuPrev.idle) / (t.total - cpuPrev.total))) / 10;
    cpuPrev = t;
    return { hostname: os.hostname().slice(0, 64), platform: `${os.platform()} ${os.release()}`.slice(0, 32), cpus: os.cpus().length, cpuPct,
        memTotalMb: Math.round(os.totalmem() / 1048576), memUsedMb: Math.round((os.totalmem() - os.freemem()) / 1048576), uptimeSec: Math.round(os.uptime()),
        load: os.platform() === 'win32' ? null : os.loadavg().map(v => Math.round(v * 100) / 100),
        addresses: hostAddresses() };
}
// The IPv4 addresses players could use: virtual machine / container switches left out (VirtualBox, VMware, Hyper-V,
// WSL, Docker: only this PC is on them), real network cards first, VPN overlays (Tailscale, Radmin, Hamachi,
// ZeroTier, WireGuard) after them - the backend gives those only to players who come in over that VPN.
function hostAddresses() {
    const vm = /^(docker|br-|veth|virbr|podman|cni|lxc|vEthernet|VirtualBox|VMware|Hyper-V|WSL)/i;
    const vpn = /^(Radmin|Hamachi|ZeroTier|zt|Tailscale|tailscale|wg|WireGuard|utun|tun|tap)/i;
    const list = Object.entries(os.networkInterfaces()).filter(([name]) => !vm.test(name))
        .flatMap(([name, l]) => (l ?? []).filter(a => a && !a.internal && a.family === 'IPv4' && !a.address.startsWith('169.254.')).map(a => ({ a: a.address, vpn: vpn.test(name) })));
    return [...list.filter(x => !x.vpn), ...list.filter(x => x.vpn)].map(x => x.a).slice(0, 8);
}

const restartWhenEmpty = new Map();   // port -> since (ms)
let instances = [], supervisorUp = false, results = [];
// Players per game port from the backend (the servers' own heartbeats), for supervisors that can't count them.
let backendPlayers = {};

async function refresh() {
    try { instances = (await sup('GET', '/instances')).instances ?? []; supervisorUp = true; }
    catch { instances = []; supervisorUp = false; }
    for (const i of instances) if (i.players === undefined || i.players === null) i.players = Number(backendPlayers[i.port]) || 0;
}
const byPort = port => instances.find(i => Number(i.port) === Number(port));

// The Config file a server reads: the name its supervisor entry gives, in the server folder, nothing else.
function configPathFor(inst) {
    const name = basename(String(inst?.config || ''));
    if (!/^Config\.[A-Za-z0-9_.-]{1,60}\.ini$/.test(name)) throw new Error(`the supervisor gives no usable Config file name for port ${inst?.port}`);
    return join(serverDir, name);
}
// Keeps sections the backend doesn't write (for example [Player Settings]) from the file already there.
function mergeKeepingOtherSections(oldText, newText) {
    const sections = t => { const out = new Map(); let cur = ''; for (const l of t.split(/\r?\n/)) { const m = l.match(/^\s*\[([^\]]+)\]\s*$/); if (m) cur = m[1].toLowerCase(); (out.get(cur) ?? out.set(cur, []).get(cur)).push(l); } return out; };
    const have = sections(newText), old = sections(oldText);
    let extra = '';
    for (const [name, lines] of old) if (name && !have.has(name)) extra += lines.join('\r\n').trimEnd() + '\r\n\r\n';
    return extra + newText;
}

const removeWhenEmpty = new Set();   // ports of warm spares switched off in the panel
async function run(cmd) {
    const inst = byPort(cmd.port);
    // A server the panel just added for this box: its Config file, then the supervisor adds and starts it (12-06).
    // Already there (added before, or by the setup) = the same as a Config update.
    if (cmd.kind === 'add' && !inst) {
        const content = String(cmd.content ?? '');
        if (content.length > 64 * 1024 || !/^\[Server Settings\]\s*$/m.test(content) || !/^\[Game Settings\]\s*$/m.test(content)) throw new Error('not a Config file');
        const key = String(cmd.mode ?? '').toLowerCase(), port = Number(cmd.port);
        if (!/^[a-z]{2,20}$/.test(key) || !Number.isInteger(port) || port < 1024 || port > 65535) throw new Error('bad mode or port');
        const used = new Set(instances.map(i => basename(String(i.config || '')).toLowerCase()));
        const config = used.has(`config.${key}.ini`) ? `Config.${key}-${port}.ini` : `Config.${key}.ini`;
        const path = join(serverDir, config);
        writeFileSync(path + '.tmp', content.split(/\r?\n/).join('\r\n'));
        renameSync(path + '.tmp', path);
        await supPostJson('/instances', { id: `${key}-${port}`, port, gameMode: Number(cmd.gameMode) || 0, config, ...(key === 'custom' ? { args: ['-RVCustomMatch'] } : {}) });
        // Its warm spare (port + 100), when the panel lists one.
        const spare = (Array.isArray(cmd.ports) ? cmd.ports : []).map(Number).find(p => p === port + 100);
        if (spare && !byPort(spare)) await supPostJson('/instances', { id: `${key}-${port}-spare`, port: spare, gameMode: Number(cmd.gameMode) || 0, config, spareOf: `${key}-${port}` });
        return `added ${key}-${port} on port ${port}${spare ? ` and its warm spare on ${spare}` : ''} (${config})`;
    }
    // The panel took this server (or its warm spare) off this machine.
    if (cmd.kind === 'remove') {
        const gone = [];
        for (const p of (Array.isArray(cmd.ports) && cmd.ports.length ? cmd.ports : [cmd.port]).map(Number)) {
            const i = byPort(p);
            removeWhenEmpty.delete(p); restartWhenEmpty.delete(p);
            if (i) { await sup('POST', `/instances/${encodeURIComponent(i.id)}/remove`); gone.push(i.id); }
        }
        return gone.length ? `removed ${gone.join(', ')}` : `nothing to remove on port ${cmd.port}`;
    }
    if (['start', 'stop', 'restart'].includes(cmd.kind)) {
        if (!inst) throw new Error(`no server on port ${cmd.port} in this box's supervisor`);
        await sup('POST', `/instances/${encodeURIComponent(inst.id)}/${cmd.kind}`);
        return `${cmd.kind} ${inst.id}`;
    }
    if (cmd.kind === 'config' || cmd.kind === 'add') {
        const content = String(cmd.content ?? '');
        if (content.length > 64 * 1024 || !/^\[Server Settings\]\s*$/m.test(content) || !/^\[Game Settings\]\s*$/m.test(content)) throw new Error('not a Config file');
        if (!inst) throw new Error(`no server on port ${cmd.port} in this box's supervisor`);
        const path = configPathFor(inst);
        const next = existsSync(path) ? mergeKeepingOtherSections(readFileSync(path, 'utf8'), content) : content;
        if (existsSync(path)) copyFileSync(path, path + '.bak');
        writeFileSync(path + '.tmp', next.replace(/\r?\n/g, '\r\n'));
        renameSync(path + '.tmp', path);
        const ports = (Array.isArray(cmd.ports) ? cmd.ports : [cmd.port]).map(Number).filter(Boolean);
        // The warm spare follows the panel's switch: added when on, taken off (once empty) when off.
        const sparePort = Number(cmd.port) + 100, spare = byPort(sparePort);
        if (Array.isArray(cmd.ports) && cmd.ports.length) {
            if (ports.includes(sparePort) && !spare) await supPostJson('/instances', { id: `${inst.id}-spare`, port: sparePort, gameMode: Number(inst.gameMode) || Number(cmd.gameMode) || 0, config: basename(path), spareOf: inst.id }).catch(e => log(`warm spare not added: ${e.message}`));
            if (ports.includes(sparePort)) removeWhenEmpty.delete(sparePort);
            else if (spare?.spareOf) removeWhenEmpty.add(sparePort);
        }
        if (cmd.restart === 'now') for (const p of ports) { const i = byPort(p); if (i) await sup('POST', `/instances/${encodeURIComponent(i.id)}/restart`); }
        if (cmd.restart === 'empty') for (const p of ports) if (byPort(p)) restartWhenEmpty.set(p, Date.now());
        return `wrote ${basename(path)}${cmd.restart === 'now' ? ', restarted' : cmd.restart === 'empty' ? ', restarts once empty' : ''}`;
    }
    throw new Error(`unknown command ${cmd.kind}`);
}

async function restartEmptyOnes() {
    for (const port of [...removeWhenEmpty]) {
        const i = byPort(port);
        if (i?.running && (Number(i.players) || 0) > 0) continue;
        removeWhenEmpty.delete(port);
        if (i) try { await sup('POST', `/instances/${encodeURIComponent(i.id)}/remove`); log(`removed ${i.id} (warm spare switched off)`); } catch (e) { log(`removing ${i.id} failed: ${e.message}`); }
    }
    for (const [port, since] of restartWhenEmpty) {
        const i = byPort(port);
        if (!i) { restartWhenEmpty.delete(port); continue; }
        if (!i.running || i.held) { restartWhenEmpty.delete(port); continue; }   // stopped: it reads the file when started
        if ((Number(i.players) || 0) > 0 && Date.now() - since < 6 * 3600_000) continue;
        restartWhenEmpty.delete(port);
        try { await sup('POST', `/instances/${encodeURIComponent(i.id)}/restart`); log(`restarted ${i.id} for its new settings`); }
        catch (e) { log(`restart of ${i.id} failed: ${e.message}`); }
    }
}

let wait = 3000, quietErrors = 0;
async function loop() {
    await refresh();
    await restartEmptyOnes();
    try {
        const r = await fetch(backend + '/box/poll', { method: 'POST', headers: { 'content-type': 'application/json' }, signal: AbortSignal.timeout(15_000),
            body: JSON.stringify({ box: cfg.box, key: cfg.key, agent: VERSION, supervisorUp, results, host: hostInfo(),
                instances: instances.map(i => ({ id: i.id, port: i.port, config: i.config, running: !!i.running, held: !!i.held, players: i.players,
                    crashes: i.crashes, recentCrashes: i.recentCrashes, lastCrash: i.lastCrash, uptimeSec: i.uptimeSec, spareOf: i.spareOf, relaunchPending: !!i.relaunchPending, waitingToRestart: restartWhenEmpty.has(Number(i.port)) })) }) });
        const j = await r.json();
        if (!j.success) throw new Error(j.error || `backend answered ${r.status}`);
        results = [];
        if (quietErrors) { log('connected to the backend again'); quietErrors = 0; }
        wait = Math.max(1000, Math.min(30_000, Number(j.pollMs) || 3000));
        if (j.players && typeof j.players === 'object') {
            backendPlayers = j.players;
            // The self-host supervisor takes them too ("stop after the match" for a mode switched off); others ignore it.
            if (supervisorUp) await supPost('/players', backendPlayers).catch(() => {});
        }
        await applyModes(j.modes);
        for (const cmd of j.commands ?? []) {
            try { const message = await run(cmd); results.push({ id: cmd.id, ok: true, message }); log(message); }
            catch (e) { results.push({ id: cmd.id, ok: false, message: e.message }); log(`${cmd.kind} failed: ${e.message}`); }
        }
        if (j.commands?.length) await refresh();
    } catch (e) {
        if (quietErrors++ % 20 === 0) log(`can't reach the backend at ${backend}: ${e.cause?.code || e.message}`);
        wait = Math.min(30_000, 3000 + quietErrors * 1000);
    }
    setTimeout(loop, results.length ? 200 : wait);
}
log(`${VERSION} for box "${cfg.box}" -> ${backend}; supervisor config ${supCfgPath}; servers in ${serverDir}`);
loop();
