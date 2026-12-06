// The game's Servers tab (the launcher service, signed in by the running game) and where its choice sends players.
import { test, after } from 'node:test';
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { mkdtempSync, writeFileSync, readFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url)), dir = mkdtempSync(join(tmpdir(), 'rvtab-'));
const P = { game: 29991, launcher: 29992, admin: 29993 }, S = n => 'secret'.repeat(4) + n;
const sv = (id, port, modes, region, name) => ({ id, name: name ?? id, ip: '203.0.113.9', port, secret: S(port), modes, region, options: { WarmSpare: false } });
writeFileSync(join(dir, 'settings.json'), JSON.stringify({ gamePort: P.game, launcherPort: P.launcher, adminPort: P.admin, bind: '127.0.0.1', regionName: 'East', servers: [
    sv('s1', 7777, ['battleroyale-solo'], 'East', 'My odd name'), sv('s2', 7778, ['battleroyale-solo'], 'West'), sv('d1', 7779, ['battleroyale-duo'], 'East'), sv('c1', 7785, ['battleroyale-solo-restricted'], 'East')] }));
const child = spawn(process.execPath, [join(here, '..', 'server.mjs'), '--data', dir, '--quiet'], { stdio: 'ignore' });
after(() => child.kill());
const sleep = ms => new Promise(r => setTimeout(r, ms));
for (let i = 0; i < 60; i++) { try { if ((await fetch(`http://127.0.0.1:${P.game}/health`)).ok) break; } catch { /* starting */ } await sleep(150); }
const post = async (p, b, t) => (await fetch(`http://127.0.0.1:${P.game}${p}`, { method: 'POST', headers: { 'content-type': 'application/json', ...(t ? { authorization: 'Token ' + t } : {}) }, body: JSON.stringify(b) })).json();
const beats = () => Promise.all([7777, 7778, 7779].map(port => post('/dedicatedserver/heartbeat', { ip: '203.0.113.9', port, secret: S(port), players: 0, joinable: true, flow: 1 })));
async function link(first) {
    const ws = new WebSocket(`ws://127.0.0.1:${P.launcher}`), got = [], waits = [];
    ws.onmessage = e => { const m = JSON.parse(e.data), i = waits.findIndex(w => w.t === m.type); if (i >= 0) waits.splice(i, 1)[0].done(m); else got.push(m); };
    const next = t => { const i = got.findIndex(m => m.type === t); if (i >= 0) return Promise.resolve(got.splice(i, 1)[0]); return new Promise((done, bad) => { waits.push({ t, done }); setTimeout(() => bad(new Error('no ' + t)), 4000).unref(); }); };
    const say = m => ws.send(JSON.stringify(m));
    await next('hello'); say(first);
    return { ws, next, say };
}

test('it lists the community\'s own servers, and its choice decides the server', async () => {
    const l = await link({ type: 'register', username: 'tabPlayer' });
    const { token } = await l.next('register_ok');
    const g = await link({ type: 'login', username: 'tabPlayer', token, machine: 'rvclient-dll' });
    await g.next('login_ok');
    await beats();
    g.say({ type: 'get_region' });
    let r = await g.next('region_info');
    assert.deepEqual(r.regions.map(x => x.key), ['East', 'West']);
    assert.deepEqual([r.region, r.officialOnly, r.communityServers], ['auto', false, []]);
    g.say({ type: 'get_server_status' });
    const st = (await g.next('server_status')).servers;
    assert.deepEqual(st.map(s => [s.name, s.region]), [['Solos', 'East'], ['Solos', 'West'], ['Duos', 'East']], 'by mode, without the custom-match server');
    l.say({ type: 'get_server_status' });
    assert.equal((await l.next('server_status')).servers.length, 4, 'the launcher still lists them all, by their own names');
    const t = (await post('/accounts/authenticate-guest/', { guest_name: 'tabPlayer#rvt:' + token })).token;
    let n = 0;
    const play = async (mode = 'battleroyale-solo') => { const id = 'tk-tab-000' + n++; const q = await post('/gamelift/start-matchmaking/', { MatchConfig: mode, TicketId: id }, t); assert.equal(q.success, true, q.error); await sleep(1300);
        return (await post('/gamelift/describe-matchmaking/', { ticket_id: id }, t)).TicketList[0].GameSessionConnectionInfo?.Port; };
    for (const [region, port] of [['West', 7778], ['East', 7777]]) {
        g.say({ type: 'set_region', region });
        assert.equal((await g.next('region_info')).region, region);
        await l.next('region_info');
        assert.equal(await play(), port);
    }
    g.say({ type: 'set_region', region: 'West' }); await g.next('region_info');
    assert.equal(await play('battleroyale-duo'), 7779, 'no Duos in West: the one there is');
    g.say({ type: 'set_region', region: 'auto' }); await g.next('region_info');
    g.say({ type: 'set_server_hidden', key: 'East', hidden: true });
    assert.deepEqual((await g.next('region_info')).hiddenServers, ['East']);
    assert.equal(await play(), 7778);
    g.say({ type: 'set_server_hidden', key: 'West', hidden: true });
    assert.match((await g.next('error')).error, /last one/);
    g.say({ type: 'set_region', region: 'Mars' });
    assert.match((await g.next('error')).error, /not available/);
    g.say({ type: 'server_pings', pings: {} }); g.say({ type: 'get_private_servers' });
    assert.deepEqual((await g.next('private_servers')).servers, []);
    l.ws.close(); g.ws.close();
});
