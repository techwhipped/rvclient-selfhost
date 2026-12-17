// Host tools (src/host-keys.mjs): only accounts the host marks get a host key, and only a valid key from a known game
// server turns the debug commands on.
import { test, after } from 'node:test';
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { mkdtempSync, writeFileSync, readFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { makeHostKeys } from '../src/host-keys.mjs';

const here = dirname(fileURLToPath(import.meta.url)), dir = mkdtempSync(join(tmpdir(), 'rvhost-'));
const P = { game: 29961, launcher: 29962, admin: 29963 }, SECRET = 'secret'.repeat(5);
writeFileSync(join(dir, 'settings.json'), JSON.stringify({ gamePort: P.game, launcherPort: P.launcher, adminPort: P.admin, bind: '127.0.0.1',
    servers: [{ id: 's1', name: 'S1', ip: '203.0.113.9', port: 7777, secret: SECRET, modes: ['battleroyale-solo'], options: { WarmSpare: false } }] }));
const child = spawn(process.execPath, [join(here, '..', 'server.mjs'), '--data', dir, '--quiet'], { stdio: 'ignore' });
after(() => child.kill());
const sleep = ms => new Promise(r => setTimeout(r, ms));
for (let i = 0; i < 60; i++) { try { if ((await fetch(`http://127.0.0.1:${P.game}/health`)).ok) break; } catch { /* starting */ } await sleep(150); }
const key = JSON.parse(readFileSync(join(dir, 'settings.json'), 'utf8')).adminKey;
const adm = async (path, b) => (await fetch(`http://127.0.0.1:${P.admin}${path}`, { method: 'POST', headers: { 'x-admin-key': key, 'content-type': 'application/json' }, body: JSON.stringify(b) })).json();
const verify = async (k, secret = SECRET) => (await fetch(`http://127.0.0.1:${P.game}/dedicatedserver/verify-host`, { method: 'POST', headers: { 'content-type': 'application/json' },
    body: JSON.stringify({ ip: '203.0.113.9', port: 7777, secret, key: k }) })).json();
async function link(first) {
    const ws = new WebSocket(`ws://127.0.0.1:${P.launcher}`), got = [], waits = [];
    ws.onmessage = e => { const m = JSON.parse(e.data), i = waits.findIndex(w => w.t === m.type); if (i >= 0) waits.splice(i, 1)[0].done(m); else got.push(m); };
    const next = t => { const i = got.findIndex(m => m.type === t); if (i >= 0) return Promise.resolve(got.splice(i, 1)[0]); return new Promise((done, bad) => { waits.push({ t, done }); setTimeout(() => bad(new Error('no ' + t)), 4000).unref(); }); };
    await next('hello'); ws.send(JSON.stringify(first));
    return { ws, next };
}

test('only a host\'s launcher gets a key, and only a valid key from a known server is a host', async () => {
    const r = await link({ type: 'register', username: 'theHost' });
    const { token, username: name } = await r.next('register_ok');
    r.ws.close();
    // Not a host yet: no key.
    let l = await link({ type: 'login', username: name, token });
    assert.equal((await l.next('login_ok')).hostKey, undefined);
    l.ws.close();
    // The community's ODIN key (Settings): launchers get it at sign-in, the running game never does.
    const odin = 'Ab1' + 'x'.repeat(40);
    assert.equal((await adm('/settings', { odinAccessKey: odin })).success, true);
    assert.equal((await adm('/settings', { odinAccessKey: 'bad key!' })).success, false, 'not a key');
    const v = await link({ type: 'login', username: name, token });
    assert.equal((await v.next('login_ok')).voiceKey, odin);
    v.ws.close();
    const vg = await link({ type: 'login', username: name, token, machine: 'rvclient-dll' });
    assert.equal((await vg.next('login_ok')).voiceKey, undefined);
    vg.ws.close();
    assert.equal((await adm('/settings', { odinAccessKey: '' })).success, true);
    const v2 = await link({ type: 'login', username: name, token });
    assert.equal((await v2.next('login_ok')).voiceKey, '', 'removed = none');
    v2.ws.close();
    // The host marks the account on the admin page.
    const made = await adm('/players/host', { name, host: true });
    assert.equal(made.host, true, JSON.stringify(made));
    l = await link({ type: 'login', username: name, token });
    const hostKey = (await l.next('login_ok')).hostKey;
    assert.match(hostKey, /^[A-Za-z0-9_-]{20,100}$/);
    // The running game signs in too: it never gets the key.
    const g = await link({ type: 'login', username: name, token, machine: 'rvclient-dll' });
    assert.equal((await g.next('login_ok')).hostKey, undefined);
    g.ws.close();
    // The game server asks.
    assert.deepEqual(await verify(hostKey), { host: true, name });
    assert.deepEqual(await verify('A'.repeat(32)), { host: false }, 'a made-up key');
    assert.deepEqual(await verify(hostKey, 'wrong'.repeat(6)), { host: false }, 'not our server');
    // Taken away: the key stops working at once, and the launcher (still signed in) is told right away.
    const off = await adm('/players/host', { name, host: false });
    assert.equal(off.host, false);
    assert.equal(off.live, true, 'the signed-in launcher was told');
    assert.equal((await l.next('host_tools')).hostKey, '');
    assert.deepEqual(await verify(hostKey), { host: false });
    // Given again while signed in: a new key arrives without signing in again, and it works.
    assert.equal((await adm('/players/host', { name, host: true })).live, true);
    const fresh = (await l.next('host_tools')).hostKey;
    assert.match(fresh, /^[A-Za-z0-9_-]{20,100}$/);
    assert.notEqual(fresh, hostKey);
    assert.deepEqual(await verify(fresh), { host: true, name });
    l.ws.close();
});

test('keys: issued per player, the newest replaces the old, they expire and can be taken away', () => {
    let t = 1_000;
    const k = makeHostKeys({ ttlMs: 60_000, now: () => t });
    const a = k.issue('p1'), b = k.issue('p1'), c = k.issue('p2');
    assert.equal(k.check(a), null, 'an older key of the same player stops working');
    assert.equal(k.check(b), 'p1');
    assert.equal(k.check(c), 'p2');
    for (const bad of ['', 'short', b + '!', null, 42, 'x'.repeat(200)]) assert.equal(k.check(bad), null, String(bad));
    k.revoke('p2');
    assert.equal(k.check(c), null);
    t += 61_000;
    assert.equal(k.check(b), null, 'expired');
});
