// Boxes: the machines your game servers run on. A small agent on each box (box-agent/box-agent.mjs) asks this
// backend for work every few seconds - start / stop / restart a server, write a server's Config file - and reports
// what its supervisor is running. The box always connects out, so nothing on it has to be reachable.
//
// The agent proves itself with the box key (shown once when you add the box). It can only ever receive the commands
// listed in KINDS; the agent checks them again on its side.
import { createHash, timingSafeEqual } from 'node:crypto';
import { fail, ok } from './http.mjs';
import { text, newId, newSecret } from './util.mjs';

const ONLINE_MS = 15_000;        // an agent that asked within this time is online
const KEEP_RESULTS = 30;
export const KINDS = ['start', 'stop', 'restart', 'config', 'add', 'remove'];
const sha = v => createHash('sha256').update(String(v)).digest();
const keyMatches = (given, expected) => typeof given === 'string' && typeof expected === 'string' && expected.length > 0
    && timingSafeEqual(sha(given), sha(expected));

// The supervisor's mode names (its server ids start with them) for the matchmaking modes that run on their own servers.
const SUPERVISOR_MODE = { 'battleroyale-solo': 'solo', 'battleroyale-duo': 'duos', 'battleroyale-trio': 'trios',
    'battleroyale-quad': 'squads', 'playground-playground': 'playground', 'deathmatch-solo': 'deathmatch', 'possession-solo': 'possession',
    'snowballfight-solo': 'snowball' };

export function makeBoxes({ settings, saveSettings, limits, log, events = { add() {} }, playersByPort = () => ({}) }) {
    // What every box should run: the Matchmaking page's switches, in the supervisor's names.
    const modeSwitches = () => Object.fromEntries(settings.modes.filter(m => SUPERVISOR_MODE[m.name]).map(m => [SUPERVISOR_MODE[m.name], !!m.enabled]).concat([['custom', settings.modes.some(m => m.restricted && m.enabled)]]));
    settings.boxes ??= [];
    const live = new Map();   // box id -> { at, instances: [...], agent, queue: [cmd], sent: Map(id -> cmd), results: [] }
    const stateOf = id => { let s = live.get(id); if (!s) live.set(id, s = { at: 0, instances: [], agent: '', queue: [], sent: new Map(), results: [] }); return s; };
    const isOnline = id => Date.now() - (live.get(id)?.at ?? 0) < ONLINE_MS;
    const boxName = id => settings.boxes.find(b => b.id === id)?.name ?? id;
    const sweep = setInterval(() => {
        for (const [id, s] of live) if (s.at && !s.lostNoted && !isOnline(id)) { s.lostNoted = true; events.add('warn', 'host', `${boxName(id)}: box agent stopped connecting`, { box: id }); }
    }, 5000);
    sweep.unref?.();
    // What the agent measured on its machine (numbers only; anything missing stays null = not collected).
    const num = (v, lo, hi) => { const n = Number(v); return Number.isFinite(n) && n >= lo && n <= hi ? n : null; };
    const cleanHost = h => !h || typeof h !== 'object' ? null : {
        hostname: text(h.hostname, 64), platform: text(h.platform, 32), cpus: num(h.cpus, 1, 1024), cpuPct: num(h.cpuPct, 0, 100),
        memUsedMb: num(h.memUsedMb, 0, 1e7), memTotalMb: num(h.memTotalMb, 1, 1e7), uptimeSec: num(h.uptimeSec, 0, 1e9),
        load: Array.isArray(h.load) ? h.load.slice(0, 3).map(v => num(v, 0, 1e4)) : null,
        addresses: Array.isArray(h.addresses) ? h.addresses.slice(0, 8).map(a => text(a, 64)).filter(Boolean) : [] };

    // What the supervisor on that box runs on `port`, as the agent last reported it.
    const instanceAt = (boxId, port) => (live.get(boxId)?.instances ?? []).find(i => Number(i.port) === Number(port)) ?? null;

    function enqueue(boxId, cmd) {
        if (!settings.boxes.some(b => b.id === boxId)) throw Object.assign(new Error('No such box'), { status: 400 });
        if (!KINDS.includes(cmd.kind)) throw Object.assign(new Error('Unknown command'), { status: 400 });
        const s = stateOf(boxId);
        // A newer command for the same server replaces one that hasn't been picked up yet.
        // "add" and "remove" cancel each other out: the last one counts.
        const same = k => k === cmd.kind || (['add', 'remove'].includes(k) && ['add', 'remove'].includes(cmd.kind));
        s.queue = s.queue.filter(q => !(q.port === cmd.port && same(q.kind)));
        const c = { id: newId('cmd', 6), at: Date.now(), ...cmd };
        s.queue.push(c);
        if (s.queue.length > 50) s.queue.shift();
        return c;
    }

    const routes = {
        // The agent's only call: report, collect results, receive pending commands.
        '/box/poll'(body, from = '') {
            const box = settings.boxes.find(b => b.id === text(body.box, 64));
            if (!box || !keyMatches(body.key, box.key)) return fail('Unknown box or wrong key');
            if (!limits.take('serverCall', 'box:' + box.id)) return fail('Too many calls');
            const s = stateOf(box.id);
            if (!isOnline(box.id)) events.add('info', 'host', `${box.name}: box agent connected`, { box: box.id });
            s.lostNoted = false;
            s.at = Date.now();
            s.host = cleanHost(body.host) ?? s.host ?? null;   // keep the last known details if a poll leaves them out
            s.from = text(from, 64) ?? '';   // the box's address as this backend sees it (its public IP on a VPS)
            s.agent = text(body.agent, 32) ?? '';
            s.supervisorUp = body.supervisorUp !== false;
            s.instances = (Array.isArray(body.instances) ? body.instances.slice(0, 64) : []).map(i => ({
                id: text(i?.id, 64) ?? '', port: Number(i?.port) || 0, config: text(i?.config, 128) ?? '', running: i?.running === true,
                held: i?.held === true, players: Math.max(0, Number(i?.players) || 0), crashes: Math.max(0, Number(i?.crashes) || 0),
                recentCrashes: Math.max(0, Number(i?.recentCrashes) || 0),
                lastCrash: i?.lastCrash && typeof i.lastCrash === 'object' ? { agoSec: num(i.lastCrash.agoSec, 0, 1e9) ?? 1e9, signal: text(i.lastCrash.signal, 16) ?? '', ranSec: num(i.lastCrash.ranSec, 0, 1e9) ?? 0 } : null,
                uptimeSec: Math.max(0, Number(i?.uptimeSec) || 0), spareOf: text(i?.spareOf, 64) ?? null, relaunchPending: i?.relaunchPending === true, waitingToRestart: i?.waitingToRestart === true }));
            for (const r of Array.isArray(body.results) ? body.results.slice(0, 50) : []) {
                const sent = s.sent.get(text(r?.id, 64) ?? '');
                if (!sent) continue;
                s.sent.delete(sent.id);
                s.results.unshift({ at: Date.now(), kind: sent.kind, port: sent.port, label: sent.label ?? '', ok: r.ok === true,
                    message: text(r?.message, 300) ?? '' });
                if (!r.ok) log('warn', 'box command failed', { box: box.id, kind: sent.kind, port: sent.port, message: text(r?.message, 300) });
                events.add(r.ok === true ? 'info' : 'error', 'host', `${box.name}: ${sent.label ? sent.label + ' - ' : ''}${r.ok === true ? ({ start: 'started', stop: 'stopped', restart: 'restarted', config: 'new settings delivered', add: 'added and starting', remove: 'removed' }[sent.kind] ?? 'done') : 'failed: ' + (text(r?.message, 200) ?? '')}`, { box: box.id });
            }
            s.results.length = Math.min(s.results.length, KEEP_RESULTS);
            // Commands sent but never answered (agent restarted) go back in the queue after a minute.
            for (const c of s.sent.values()) if (Date.now() - c.sentAt > 60_000) { s.sent.delete(c.id); s.queue.unshift(c); }
            const out = s.queue.splice(0, 10);
            for (const c of out) { c.sentAt = Date.now(); s.sent.set(c.id, c); }
            return ok({ commands: out.map(({ at, sentAt, label, ...c }) => c), pollMs: 3000, modes: modeSwitches(), players: playersByPort(box.id) });
        },
    };

    // The address players should use for a box's servers, worked out for the host (12-06: "auto select the IP their VPS
    // uses"): where its agent connects from when that is a public address (the usual VPS case), else a public address
    // the agent reports on its own network cards, else its first LAN address (a home server, or backend and box on one PC).
    const isPrivate = a => /^(10\.|127\.|192\.168\.|169\.254\.|172\.(1[6-9]|2\d|3[01])\.|100\.(6[4-9]|[7-9]\d|1[01]\d|12[0-7])\.|::1$|f[cd]|fe80)/i.test(a);
    function addressOf(boxId) {
        const s = live.get(boxId);
        if (!s) return '';
        const v4 = a => /^\d{1,3}(\.\d{1,3}){3}$/.test(a);
        if (s.from && v4(s.from) && !isPrivate(s.from)) return s.from;
        const own = (s.host?.addresses ?? []).filter(v4);
        return own.find(a => !isPrivate(a)) ?? own.find(a => !a.startsWith('127.')) ?? (s.from && v4(s.from) ? s.from : '');
    }

    return {
        routes, enqueue, isOnline, instanceAt, addressOf,
        // Every address a box reports, and whether it runs on this backend's PC (connects from 127.0.0.1) - join-address.mjs.
        hostOf(boxId) { const s = live.get(boxId); return s ? { addresses: s.host?.addresses ?? [], local: /^127\./.test(s.from ?? '') } : null; },
        // A command for this port still waiting for the box to take or answer it?
        pendingFor: (boxId, port) => { const s = live.get(boxId); return !!s && [...s.queue, ...s.sent.values()].some(c => Number(c.port) === Number(port)); },
        list() {
            return settings.boxes.map(b => {
                const s = live.get(b.id);
                return { id: b.id, name: b.name, online: isOnline(b.id), supervisorUp: s?.supervisorUp ?? false, agent: s?.agent ?? '', host: s?.host ?? null, address: addressOf(b.id),
                    lastSeenSec: s?.at ? Math.round((Date.now() - s.at) / 1000) : null, instances: s?.instances ?? [],
                    pending: (s?.queue.length ?? 0) + (s?.sent.size ?? 0), results: s?.results.slice(0, 10) ?? [] };
            });
        },
        add(name) {
            const n = text(String(name ?? '').trim(), 48);
            if (!n || n.length < 2) throw Object.assign(new Error('Give the box a name (2-48 characters)'), { status: 400 });
            const id = n.toLowerCase().replace(/[^a-z0-9]+/g, '-').replace(/^-|-$/g, '').slice(0, 32) || 'box';
            const box = { id: settings.boxes.some(b => b.id === id) ? `${id}-${newId('', 2).slice(1)}` : id, name: n, key: newSecret() };
            settings.boxes.push(box);
            saveSettings();
            return box;
        },
        remove(id) {
            const before = settings.boxes.length;
            settings.boxes = settings.boxes.filter(b => b.id !== id);
            if (settings.boxes.length === before) throw Object.assign(new Error('No such box'), { status: 400 });
            for (const sv of settings.servers) if (sv.box === id) delete sv.box;
            live.delete(id);
            saveSettings();
        },
        newKey(id) {
            const box = settings.boxes.find(b => b.id === id);
            if (!box) throw Object.assign(new Error('No such box'), { status: 400 });
            box.key = newSecret();
            saveSettings();
            return box;
        },
    };
}
