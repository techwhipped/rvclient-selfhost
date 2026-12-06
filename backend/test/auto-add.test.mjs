// Adding a server is enough: its host gets it by itself - and a server that doesn't start says why, with tips.
//   node --test backend/test/auto-add.test.mjs
import { test, after } from 'node:test';
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { mkdtempSync, writeFileSync, readFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { whyNotRunning, memoryFor } from '../src/server-trouble.mjs';

const here = dirname(fileURLToPath(import.meta.url));
const dir = mkdtempSync(join(tmpdir(), 'rvadd-'));
const P = { game: 29971, launcher: 29972, admin: 29973 };
writeFileSync(join(dir, 'settings.json'), JSON.stringify({ gamePort: P.game, launcherPort: P.launcher, adminPort: P.admin, bind: '127.0.0.1' }));
const child = spawn(process.execPath, [join(here, '..', 'server.mjs'), '--data', dir, '--quiet'], { stdio: 'ignore' });
after(() => child.kill());
const sleep = ms => new Promise(r => setTimeout(r, ms));
for (let i = 0; i < 60; i++) { try { if ((await fetch(`http://127.0.0.1:${P.game}/health`)).ok) break; } catch { /* starting */ } await sleep(150); }
const key = JSON.parse(readFileSync(join(dir, 'settings.json'), 'utf8')).adminKey;
const adm = async (path, b) => (await fetch(`http://127.0.0.1:${P.admin}${path}`, { method: b ? 'POST' : 'GET', headers: { 'x-admin-key': key, 'content-type': 'application/json' }, ...(b ? { body: JSON.stringify(b) } : {}) })).json();

let box, instances = [], platform = 'linux 6.8';
const take = async (results = []) => (await (await fetch(`http://127.0.0.1:${P.game}/box/poll`, { method: 'POST', headers: { 'content-type': 'application/json' },
    body: JSON.stringify({ box: box.id, key: box.key, agent: 't', supervisorUp: true, instances, results, host: { platform, cpus: 4, memTotalMb: 7893, memUsedMb: 3000, addresses: ['203.0.113.25'] } }) })).json()).commands;
const alerts = async () => (await adm('/overview')).alerts;

test('a server added with no host picked goes to the only host, switches its mode on, and reaches the host by itself', async () => {
    box = (await adm('/boxes/add', { name: 'vps' })).box;
    // not connected yet: still queued for it
    const r = await adm('/servers/add', { ip: '203.0.113.25', port: 7782, modes: ['deathmatch-solo'], options: { WarmSpare: false } });
    assert.equal(r.success, true, r.error);
    assert.equal(r.server.box, 'vps');
    assert.equal(r.pushed, true);
    assert.equal(r.hostOnline, false);
    assert.equal((await adm('/modes')).modes.find(m => m.name === 'deathmatch-solo').enabled, true);
    assert.equal((await alerts())[0].code, 'hostoff');
    const cmds = await take();
    assert.deepEqual(cmds.map(c => [c.kind, c.port, c.mode]), [['add', 7782, 'deathmatch']]);
    instances = [{ id: 'deathmatch-7782', port: 7782, config: 'Config.deathmatch.ini', running: true, uptimeSec: 5 }];
    await take([{ id: cmds[0].id, ok: true, message: 'added' }]);
    assert.deepEqual(await alerts(), [], 'starting is not a problem');
});

test('"none" keeps a server off every host', async () => {
    const r = await adm('/servers/add', { ip: '203.0.113.25', port: 7790, modes: ['playground-playground'], box: 'none' });
    assert.equal(r.server.box, undefined);
    assert.equal(r.pushed, false);
    await adm('/servers/remove', { id: r.server.id });
});

test('not enough memory: refused with why and tips, nothing changed - and no forcing it on Linux, where a running server would be killed', async () => {
    const r = await adm('/servers/add', { ip: '203.0.113.25', port: 7777, modes: ['battleroyale-solo'], name: 'Solos' });   // + warm spare = 2, 1 on, room for 2
    assert.equal(r.success, false);
    assert.equal(r.code, 'memory');
    assert.match(r.error, /8 GB of memory, room for about 2 game servers/);
    assert.ok(r.tips.some(t => /at least 12 GB/.test(t)), r.tips.join(' | '));
    assert.ok(!(await adm('/servers')).servers.some(s => s.port === 7777));
    const f = await adm('/servers/add', { ip: '203.0.113.25', port: 7777, modes: ['battleroyale-solo'], name: 'Solos', force: true });
    assert.equal(f.code, 'memory');
    assert.equal(f.final, true);
    platform = 'win32 10.0';
    const w = await (await take(), adm('/servers/add', { ip: '203.0.113.25', port: 7777, modes: ['battleroyale-solo'], name: 'Solos' }));
    assert.equal(w.success, true, 'Windows: 2.2 GB each, room for 3');
    const q = await adm('/servers/add', { ip: '203.0.113.25', port: 7779, modes: ['battleroyale-duo'], name: 'Duos' });
    assert.deepEqual([q.code, q.final], ['memory', false]);
    const d = await adm('/servers/add', { ip: '203.0.113.25', port: 7779, modes: ['battleroyale-duo'], name: 'Duos', force: true });
    assert.equal(d.success, true);
    for (const x of [w, d]) await adm('/servers/remove', { id: x.server.id });
    await adm('/modes/set', { name: 'battleroyale-duo', enabled: false });
    platform = 'linux 6.8';
    await take();
});

test('one click adds without the warm spare when there is only room for one', async () => {
    const q = await adm('/servers/quick-add', { mode: 'battleroyale-solo' });
    assert.equal(q.success, true, q.error);
    assert.equal(q.noSpare, true);
    assert.equal(q.server.options.WarmSpare, false);
    const add = (await take()).find(c => c.port === 7777);
    assert.equal(add.kind, 'add');
    assert.deepEqual(add.ports, [7777]);
});

test('switching a mode on checks for room too; modes that are off take none', async () => {
    await adm('/modes/set', { name: 'battleroyale-solo', enabled: false });
    const ok = await adm('/servers/add', { ip: '203.0.113.25', port: 7779, modes: ['battleroyale-duo'], name: 'Duos', options: { WarmSpare: false } });
    assert.equal(ok.success, true, 'Solos is off, so Duos fits: ' + ok.error);
    const no = await adm('/modes/set', { name: 'battleroyale-solo', enabled: true });
    assert.equal(no.code, 'memory');
    assert.equal((await adm('/modes')).modes.find(m => m.name === 'battleroyale-solo').enabled, false);
});

test('a server that is off says so - never "restarting" or "offline"', async () => {
    const st = async () => Object.fromEntries((await adm('/overview')).servers.map(x => [x.port, x.seats[0].state]));
    const keep = instances;
    instances = [{ id: 'deathmatch-7782', port: 7782, running: false, held: true }, { id: 'solo-7777', port: 7777, running: false }, { id: 'duos-7779', port: 7779, running: true, uptimeSec: 20 }];
    await take();
    const a = await st();
    assert.equal(a[7782], 'stopped');
    assert.equal(a[7777], 'modeoff');
    assert.equal(a[7779], 'starting');
    const o = await adm('/overview');
    assert.equal(o.seats.down, 0);
    assert.equal(o.checks.find(c => c.label === 'Game servers').level, 'ok');
    instances = [{ id: 'duos-7779', port: 7779, running: false, relaunchPending: true }];
    await take();
    assert.equal((await st())[7779], 'restarting');
    instances = keep;
    await take();
});

test('killed for memory: a notification with tips', async () => {
    const pend = await take();
    instances.push({ id: 'duos-7779', port: 7779, config: 'Config.duos.ini', running: false, relaunchPending: true, crashes: 2, recentCrashes: 2, lastCrash: { agoSec: 10, signal: 'SIGKILL', ranSec: 25 } });
    await take(pend.map(c => ({ id: c.id, ok: true })));
    const a = (await alerts()).find(x => x.name === 'Duos');
    assert.equal(a.code, 'memory');
    assert.equal(a.title, "Duos didn't start");
    assert.match(a.why, /ran out of memory/);
    assert.ok(a.tips.length >= 2);
});

test('removing a server takes it off its host', async () => {
    const sv = (await adm('/servers')).servers.find(s => s.port === 7779);
    await adm('/servers/remove', { id: sv.id });
    const c = (await take()).find(x => x.kind === 'remove');
    assert.ok(c);
    assert.deepEqual(c.ports, [7779, 7879]);
    instances = instances.filter(i => i.port !== 7779);
});

test('a host that lost a server gets it again by itself', async () => {
    instances = [];
    let got = null;
    for (let i = 0; i < 80 && !got; i++) { got = (await take()).find(c => c.kind === 'add'); if (!got) await sleep(1000); }
    assert.ok(got, 'sent again without anyone pressing anything');
});

test('whyNotRunning: off or stopped on purpose is not a problem; the rest says what to do', () => {
    const sv = { name: 'Duos' }, box = { name: 'vps', online: true, supervisorUp: true, results: [] };
    const main = { id: 'duos-1', running: true, uptimeSec: 30, recentCrashes: 0 };
    const base = { sv, box, modeOn: true, online: false, main, all: [main], mem: null };
    assert.equal(whyNotRunning({ ...base, modeOn: false }), null);
    assert.equal(whyNotRunning({ ...base, main: { ...main, held: true } }), null);
    assert.equal(whyNotRunning(base), null);
    assert.equal(whyNotRunning({ ...base, main: { ...main, uptimeSec: 400 } }).code, 'silent');
    assert.equal(whyNotRunning({ ...base, main: { ...main, recentCrashes: 3 } }).code, 'crashing');
    assert.equal(whyNotRunning({ ...base, box: { ...box, online: false } }).code, 'hostoff');
    assert.equal(whyNotRunning({ ...base, box: null }).code, 'nohost');
    assert.equal(whyNotRunning({ ...base, main: null, lastResult: { ok: false, message: 'unknown command add' } }).code, 'addfail');
    assert.equal(memoryFor({ memTotalMb: 16000, platform: 'linux' }, 3, 1).fitsAll, true);
    assert.equal(memoryFor(null, 1, 1), null);
});
