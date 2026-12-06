// node --test server-kit/RVSupervisor/rv-supervisor.test.mjs
import test from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, writeFileSync, mkdirSync, symlinkSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { createSupervisor, loadConfig, launchArgs, udpPortHolders, setIniKeys, writeServerIni, userConfigDir } from './rv-supervisor.mjs';
import { readFileSync } from 'node:fs';

const sleep = ms => new Promise(r => setTimeout(r, ms));
async function until(fn, ms = 5000) { const end = Date.now() + ms; while (Date.now() < end) { if (fn()) return; await sleep(50); } throw new Error('timed out'); }

function setup(extra = {}) {
    const dir = mkdtempSync(join(tmpdir(), 'rvsup-'));
    // A fake game server: stays up until killed, or exits at once when its id says "crash".
    writeFileSync(join(dir, 'fake.mjs'), "if (process.argv.some(a => a.includes('RVInstance=crash'))) process.exit(3); setInterval(() => {}, 1000);\n");
    const cfgPath = join(dir, 'ds-instances.json');
    writeFileSync(cfgPath, JSON.stringify({ exe: process.execPath, args: [join(dir, 'fake.mjs')], adminPort: 0, wine: false,
        launchGapSec: 0, restartDelaySec: 1, logFile: false, modesFile: 'modes.json', serverIni: false,
        instances: [{ id: 'solo-01', port: 7777, gameMode: 1, config: 'Config.solo.ini' },
            { id: 'solo-01-spare', port: 7877, gameMode: 1, config: 'Config.solo.ini', spareOf: 'solo-01' },
            { id: 'playground-01', port: 7778, gameMode: 0, config: 'Config.playground.ini' }], ...extra }));
    return { dir, cfg: loadConfig(cfgPath) };
}

test('launch arguments carry the identity Server.dll reads', () => {
    const { cfg } = setup();
    const a = launchArgs(cfg, cfg.instances[0]);
    for (const want of ['-UserDir=UserServer', '-RVInstance=solo-01', '-RVPort=7777', '-RVGameMode=1', '-RVConfig=Config.solo.ini', '-LOG=server-solo-01.log'])
        assert.ok(a.includes(want), want);
});

test('bad configs are refused', () => {
    const dir = mkdtempSync(join(tmpdir(), 'rvsup-'));
    const p = join(dir, 'c.json');
    writeFileSync(p, JSON.stringify({ instances: [{ id: 'a', port: 7777, config: '../evil.ini' }] }));
    assert.throws(() => loadConfig(p), /Config\.<name>\.ini/);
    writeFileSync(p, JSON.stringify({ instances: [{ id: 'a', port: 7777 }, { id: 'a', port: 7778 }] }));
    assert.throws(() => loadConfig(p), /used twice/);
});

test('starts all, stops, restarts, and follows modes once servers are empty', async () => {
    const { dir, cfg } = setup();
    const sup = createSupervisor(cfg, { log: () => {} });
    await sup.run();
    try {
        await until(() => sup.view().every(v => v.running));
        await sup.stop('playground-01');
        assert.equal(sup.view().find(v => v.id === 'playground-01').running, false);
        assert.equal(sup.view().find(v => v.id === 'playground-01').held, true);
        const pid = sup.view().find(v => v.id === 'solo-01').pid;
        await sup.restart('solo-01');
        await until(() => { const v = sup.view().find(x => x.id === 'solo-01'); return v.running && v.pid !== pid; });

        // Solos off while 3 players are on the main server: the spare (empty) stops now, the main one after its match.
        sup.setPlayers({ 7777: 3, 7877: 0 });
        writeFileSync(join(dir, 'modes.json'), JSON.stringify({ solo: false, playground: true }));
        sup.applyModes();
        await until(() => !sup.view().find(v => v.id === 'solo-01-spare').running);
        assert.equal(sup.view().find(v => v.id === 'solo-01').running, true);
        // Playground was stopped by hand: switching its mode on does not override that.
        assert.equal(sup.view().find(v => v.id === 'playground-01').running, false);
        sup.setPlayers({ 7777: 0 });
        await until(() => !sup.view().find(v => v.id === 'solo-01').running);
        writeFileSync(join(dir, 'modes.json'), JSON.stringify({ solo: true }));
        sup.applyModes();
        await until(() => sup.view().filter(v => v.mode === 'solo').every(v => v.running));
    } finally { await sup.close(); }
});

test('a server that exits on its own is started again', async () => {
    const { cfg } = setup({ instances: [{ id: 'crash-01', port: 7790, gameMode: 1 }] });
    const sup = createSupervisor(cfg, { log: () => {} });
    await sup.run();
    try { await until(() => sup.view()[0].crashes >= 2, 8000); }
    finally { await sup.close(); }
});

test('control API needs the token and answers the box agent calls', async () => {
    const { cfg } = setup({ adminToken: 'tok' });
    const sup = createSupervisor(cfg, { log: () => {} });
    await sup.run();
    const base = `http://127.0.0.1:${sup.api.address().port}`;
    try {
        assert.equal((await fetch(base + '/instances')).status, 401);
        const j = await (await fetch(base + '/instances', { headers: { 'x-admin-token': 'tok' } })).json();
        assert.equal(j.instances.length, 3);
        const r = await fetch(base + '/instances/playground-01/stop', { method: 'POST', headers: { 'x-admin-token': 'tok' } });
        assert.equal((await r.json()).success, true);
        const p = await fetch(base + '/players', { method: 'POST', headers: { 'x-admin-token': 'tok', 'content-type': 'application/json' }, body: '{"7777":5}' });
        assert.equal(p.status, 200);
        assert.equal(sup.view().find(v => v.id === 'solo-01').players, 5);
        assert.equal((await fetch(base + '/instances/nope/stop', { method: 'POST', headers: { 'x-admin-token': 'tok' } })).status, 404);
    } finally { await sup.close(); }
});

test('Linux: finds the process holding a UDP port from /proc', () => {
    const root = mkdtempSync(join(tmpdir(), 'proc-'));
    mkdirSync(join(root, 'net'));
    // 7777 = 0x1E61, inode 4242
    writeFileSync(join(root, 'net', 'udp'), '  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n' +
        '   1: 00000000:1E61 00000000:0000 07 00000000:00000000 00:00000000 00000000  1000        0 4242 2 0000000000000000 0\n');
    writeFileSync(join(root, 'net', 'udp6'), '');
    mkdirSync(join(root, '321', 'fd'), { recursive: true });
    mkdirSync(join(root, '322', 'fd'), { recursive: true });
    // readlink needs real symlinks; skip where the OS can't make them (Windows without developer mode).
    try {
        symlinkSync('socket:[4242]', join(root, '321', 'fd', '5'));
        symlinkSync('socket:[9999]', join(root, '322', 'fd', '5'));
    } catch { return; }
    assert.deepEqual(udpPortHolders(7777, root), [321]);
    assert.deepEqual(udpPortHolders(7778, root), []);
});

test('engine settings go into the server\'s own config folder, keeping what is there', () => {
    const root = mkdtempSync(join(tmpdir(), 'game-'));
    const win64 = join(root, 'Rumbleverse', 'Binaries', 'Win64');
    mkdirSync(win64, { recursive: true });
    const cfg = { exe: join(win64, 'RumbleverseClient-Win64-Shipping.exe'), args: ['-log'], serverIni: true };
    const d = { id: 'solo-01', args: [] };
    const dir = userConfigDir(cfg, d);
    assert.equal(dir, join(root, 'Rumbleverse', 'UserServer', 'Saved', 'Config', 'WindowsClient'));
    mkdirSync(dir, { recursive: true });
    writeFileSync(join(dir, 'Engine.ini'), ['[Core.System]', 'Paths=x', '', '[/Script/Engine.StreamingSettings]',
        's.WCStreamingDistanceScaler=1', 'other=2', ''].join('\r\n'));
    writeServerIni(cfg, d);
    writeServerIni(cfg, d);   // twice: nothing doubles
    const e = readFileSync(join(dir, 'Engine.ini'), 'utf8');
    assert.ok(e.includes('Paths=x') && e.includes('other=2'));
    assert.equal(e.split('s.WCStreamingDistanceScaler=9').length - 1, 1);
    assert.ok(!e.includes('s.WCStreamingDistanceScaler=1'));
    assert.equal(e.split('GameDefaultMap=/Game/Maps/Island2/Island_P_2.Island_P_2').length - 1, 1);
    assert.ok(readFileSync(join(dir, 'Game.ini'), 'utf8').includes('[IGCozmoServerDedicatedServer]\r\nAutoShutdownTime=360.0'));
    // A server with its own -UserDir gets its settings there.
    assert.equal(userConfigDir(cfg, { args: ['-UserDir=UserB'] }), join(root, 'Rumbleverse', 'UserB', 'Saved', 'Config', 'WindowsClient'));
    assert.equal(setIniKeys('', { A: { k: 'v' } }), '[A]\r\nk=v\r\n');
});


// 12-06: servers added from the panel while running, and planned restarts that are not crashes.
test('addInstance: starts a new server and its warm spare, keeps them in the file, refuses a used port', async () => {
    const { mkdtempSync, writeFileSync: write, readFileSync: read } = await import('node:fs');
    const { tmpdir } = await import('node:os');
    const { join: j } = await import('node:path');
    const { EventEmitter } = await import('node:events');
    const { createSupervisor: make, loadConfig: load } = await import('./rv-supervisor.mjs');
    const file = j(mkdtempSync(j(tmpdir(), 'rvsup-')), 'ds-instances.json');
    write(file, JSON.stringify({ exe: 'x.exe', logFile: false, serverIni: false, wine: false, launchGapSec: 0, instances: [{ id: 'solo-01', port: 7777, gameMode: 1, config: 'Config.solo.ini' }] }));
    const kids = [];
    const sup = make(load(file), { log: () => {}, spawnFn: () => { const c = new EventEmitter(); c.pid = 1000 + kids.length; kids.push(c); return c; } });
    sup.addInstance({ id: 'duos-7779', port: 7779, gameMode: 2, config: 'Config.duos.ini' });
    sup.addInstance({ id: 'duos-7779-spare', port: 7879, gameMode: 2, config: 'Config.duos.ini', spareOf: 'duos-7779' });
    assert.throws(() => sup.addInstance({ id: 'other', port: 7779 }), /already used/);
    await new Promise(r => setTimeout(r, 50));
    const ids = JSON.parse(read(file, 'utf8')).instances.map(x => x.id);
    assert.deepEqual(ids, ['solo-01', 'duos-7779', 'duos-7779-spare']);
    assert.equal(load(file).instances.find(x => x.id === 'duos-7779-spare').spareOf, 'duos-7779');
    const s = sup.servers.get('duos-7779');
    assert.ok(s.child, 'the new server was started');
    s.child.emit('exit', 0, null);
    assert.equal(s.crashes, 0, 'code 0 is the planned end-of-match restart');
    assert.equal(s.restarts, 1);
    clearTimeout(s.timer); s.timer = null;
    s.child = null;
    for (const x of sup.servers.values()) { clearTimeout(x.timer); x.want = false; x.child = null; }
});
