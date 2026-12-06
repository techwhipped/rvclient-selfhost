// Custom matches (6-digit codes) and the one bot choice.
//   node --test backend/test/custom-matches.test.mjs
import { test, after } from 'node:test';
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { mkdtempSync, writeFileSync, readFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';
import { configFile } from '../src/server-options.mjs';

const here = dirname(fileURLToPath(import.meta.url));
const dir = mkdtempSync(join(tmpdir(), 'rvcust-'));
const P = { game: 29981, launcher: 29982, admin: 29983 };
writeFileSync(join(dir, 'settings.json'), JSON.stringify({ gamePort: P.game, launcherPort: P.launcher, adminPort: P.admin, bind: '127.0.0.1' }));
const child = spawn(process.execPath, [join(here, '..', 'server.mjs'), '--data', dir, '--quiet'], { stdio: 'ignore', env: { ...process.env, RV_CUSTOM_LEFT_MS: '1000' } });
after(() => child.kill());
const sleep = ms => new Promise(r => setTimeout(r, ms));
for (let i = 0; i < 60; i++) { try { if ((await fetch(`http://127.0.0.1:${P.game}/health`)).ok) break; } catch { /* starting */ } await sleep(150); }
const file = () => JSON.parse(readFileSync(join(dir, 'settings.json'), 'utf8'));
const key = file().adminKey;
const post = async (url, b, h = {}) => (await fetch(url, { method: b ? 'POST' : 'GET', headers: { 'content-type': 'application/json', ...h }, ...(b ? { body: JSON.stringify(b) } : {}) })).json();
const adm = (p, b) => post(`http://127.0.0.1:${P.admin}${p}`, b, { 'x-admin-key': key });
const game = (p, b, t) => post(`http://127.0.0.1:${P.game}${p}/`, b ?? {}, t ? { authorization: 'Token ' + t } : {});
const guest = async n => (await game('/accounts/authenticate-guest', { guest_name: n, guest_id: 'g-' + n })).token;
let sv;
const beat = b => post(`http://127.0.0.1:${P.game}/dedicatedserver/heartbeat`, { ip: sv.ip, port: sv.port, secret: sv.secret, players: 0, joinable: true, custom: true, ...b });
const ticket = async (t, id) => (await game('/gamelift/describe-matchmaking', { ticket_id: id }, t)).TicketList[0];
const join_ = (p, name) => post(`http://127.0.0.1:${P.game}/dedicatedserver/verify-player`, { ip: sv.ip, port: sv.port, secret: sv.secret, name });

test('one click adds a custom-match server: every custom mode, its own flag-less Config, no warm spare', async () => {
    const box = (await adm('/boxes/add', { name: 'vps' })).box;
    const poll = () => post(`http://127.0.0.1:${P.game}/box/poll`, { box: box.id, key: box.key, agent: 't', supervisorUp: true, instances: [], host: { platform: 'linux', memTotalMb: 16000, addresses: ['203.0.113.25'] } });
    await poll();
    const q = await adm('/servers/quick-add', { mode: 'custom-match' });
    assert.equal(q.success, true, q.error);
    assert.equal(q.server.name, 'Custom matches');
    assert.equal(q.server.modes.length, 4);
    assert.equal(q.server.sparePort, null);
    const r = await poll();
    assert.equal(r.commands[0].mode, 'custom', 'the host starts it with -RVCustomMatch');
    assert.equal(r.modes.custom, true);
    sv = file().servers[0];
    assert.equal(sv.port, 7785);
});

test('create, join with the code, play, and the code ends with the match', async () => {
    const [a, b, c] = await Promise.all(['custA', 'custB', 'custC'].map(guest));
    const off = await game('/gamelift/start-matchmaking', { MatchConfig: 'battleroyale-trio-restricted', CreateRestrictedGameSession: true, RestrictedSessionGameCode: '123456', TicketId: 'tk-cust-none' }, a);
    assert.match(off.error, /not running/);
    assert.deepEqual((await beat({ flow: 1, lobbyTeamSize: 1, customCode: 0 })).customMatch, undefined);
    const made = await game('/gamelift/start-matchmaking', { MatchConfig: 'battleroyale-trio-restricted', CreateRestrictedGameSession: true, RestrictedSessionGameCode: '123456', TimeToRestrictGameSession: 180, TicketId: 'tk-cust-0001' }, a);
    assert.equal(made.success, true, made.error);
    assert.equal(made.ticket.CreateRestrictedGameSession, true);
    assert.equal(made.ticket.RestrictedSessionGameCode, '123456');
    const taken = await game('/gamelift/start-matchmaking', { MatchConfig: 'battleroyale-solo-restricted', CreateRestrictedGameSession: true, RestrictedSessionGameCode: '123456', TicketId: 'tk-cust-0009' }, c);
    assert.match(taken.error, /already in use/);
    const busy = await game('/gamelift/start-matchmaking', { MatchConfig: 'battleroyale-solo-restricted', CreateRestrictedGameSession: true, RestrictedSessionGameCode: '654321', TicketId: 'tk-cust-0010' }, c);
    assert.match(busy.error, /busy/);
    assert.match((await game('/gamelift/start-matchmaking', { RestrictedSessionGameCode: '999999', TicketId: 'tk-cust-0011' }, b)).error, /No custom match/);
    // the server learns its match and gets its lobby ready; nobody is sent before it is
    const reply = await beat({ flow: 1, lobbyTeamSize: 1, customCode: 0 });
    assert.deepEqual(reply.customMatch, { code: '123456', teamSize: 3, maxPlayers: 40, bots: 0, countdown: 180, launchWhenFull: true });
    await sleep(1500);
    assert.equal((await ticket(a, 'tk-cust-0001')).Status, 'SEARCHING');
    await beat({ flow: 1, lobbyTeamSize: 3, customCode: 123456 });
    const j = await game('/gamelift/start-matchmaking', { MatchConfig: 'battleroyale-solo', RestrictedSessionGameCode: '123456', TicketId: 'tk-cust-0002' }, b);
    assert.equal(j.success, true, j.error);
    await sleep(1500);
    for (const [t, id] of [[a, 'tk-cust-0001'], [b, 'tk-cust-0002']]) {
        const k = await ticket(t, id);
        assert.equal(k.Status, 'COMPLETED');
        assert.equal(k.GameSessionConnectionInfo.Port, 7785);
        assert.equal(k.ConfigurationName, 'battleroyale-trio-restricted');
    }
    assert.equal((await join_('', 'custA')).allowed, true);
    assert.equal((await join_('', 'custC')).allowed, false, 'no code, no entry');
    assert.equal((await adm('/custom-matches')).matches[0].code, '123456');
    await beat({ flow: 3, players: 2, lobbyTeamSize: 3, customCode: 123456 });
    assert.equal((await adm('/custom-matches')).matches[0].state, 'inmatch');
    const done = await beat({ flow: 4, players: 2, lobbyTeamSize: 3, customCode: 123456 });
    assert.equal(done.customMatch, undefined);
    assert.equal((await adm('/custom-matches')).matches.length, 0);
});

test('normal queues never land on the custom server; a host who stops frees the code', async () => {
    await sleep(100);
    const t = await guest('custD');
    await beat({ flow: 1, lobbyTeamSize: 1, customCode: 0 });
    await game('/gamelift/start-matchmaking', { MatchConfig: 'battleroyale-solo', TicketId: 'tk-cust-norm1' }, t);
    await sleep(1500);
    assert.equal((await ticket(t, 'tk-cust-norm1')).Status, 'SEARCHING');
    assert.match((await game('/gamelift/start-matchmaking', { MatchConfig: 'battleroyale-solo-restricted', TicketId: 'tk-cust-nocode' }, t)).error, /with its code/);
});

test('the admin page can create and end one', async () => {
    let r;
    for (let i = 0; i < 25; i++) { await beat({ flow: 1, lobbyTeamSize: 1, customCode: 0 }); r = await adm('/custom-matches/create', { mode: 'battleroyale-duo-restricted', bots: 10, maxPlayers: 20 }); if (r.success) break; await sleep(1000); }
    assert.equal(r.success, true, r.error);
    assert.match(r.code, /^\d{6}$/);
    const m = (await beat({ flow: 1, lobbyTeamSize: 1, customCode: 0 })).customMatch;
    assert.deepEqual([m.teamSize, m.bots, m.maxPlayers], [2, 10, 20]);
    assert.equal((await adm('/custom-matches/end', { code: r.code })).success, true);
    assert.equal((await beat({ flow: 1 })).customMatch, undefined);
});

test('the launcher: state of this community, create a match; another player never sees the code', async () => {
    const open = async name => {
        const ws = new WebSocket(`ws://127.0.0.1:${P.launcher}`), got = [], waits = [];
        ws.onmessage = e => { const m = JSON.parse(e.data); const i = waits.findIndex(w => w.type === m.type); if (i >= 0) waits.splice(i, 1)[0].done(m); else got.push(m); };
        const next = type => { const i = got.findIndex(m => m.type === type); if (i >= 0) return Promise.resolve(got.splice(i, 1)[0]);
            return new Promise((done, bad) => { waits.push({ type, done }); setTimeout(() => bad(new Error('no ' + type)), 4000).unref(); }); };
        const say = m => ws.send(JSON.stringify(m));
        await next('hello'); say({ type: 'register', username: name }); await next('register_ok');
        return { ws, next, say };
    };
    const a = await open('launchA'), b = await open('launchB');
    await beat({ flow: 1, lobbyTeamSize: 1, customCode: 0 });
    a.say({ type: 'get_custom' });
    let v = await a.next('custom');
    assert.deepEqual([v.state, v.modes.length, v.mine], ['ready', 4, null]);
    a.say({ type: 'custom_create', mode: 'battleroyale-duo-restricted', bots: 5, maxPlayers: 10, countdown: 60 });
    const made = await a.next('custom_created');
    assert.match(made.code, /^\d{6}$/);
    v = await a.next('custom');
    assert.deepEqual([v.state, v.mine.code, v.mine.bots, v.mine.maxPlayers, v.mine.countdown, v.mine.state], ['busy', made.code, 5, 10, 60, 'preparing']);
    b.say({ type: 'get_custom' });
    const other = await b.next('custom');
    assert.equal(other.mine, null);
    assert.ok(!JSON.stringify(other).includes(made.code));
    // Ending one is the admin page's alone: not even its creator can do it from a launcher.
    for (const who of [b, a]) { who.say({ type: 'custom_end', code: made.code }); assert.equal((await who.next('error')).error, 'Unavailable'); }
    assert.equal((await adm('/custom-matches')).matches[0].code, made.code);
    assert.equal((await adm('/custom-matches/end', { code: made.code })).success, true);
    a.ws.close(); b.ws.close();
});

test('ending a match that is being played: its server is told, and only freed once it has restarted', async () => {
    let r;
    for (let i = 0; i < 30; i++) { await beat({ flow: 1, lobbyTeamSize: 1, customCode: 0 }); r = await adm('/custom-matches/create', { mode: 'battleroyale-solo-restricted' }); if (r.success) break; await sleep(1000); }
    assert.equal(r.success, true, r.error);
    const on = { flow: 3, players: 2, lobbyTeamSize: 1, customCode: Number(r.code) };
    assert.equal((await beat(on)).endCustom, undefined);
    assert.equal((await adm('/custom-matches/end', { code: r.code })).success, true);
    const told = await beat(on);
    assert.equal(told.endCustom, Number(r.code));
    assert.equal(told.customMatch, undefined);
    assert.match((await adm('/custom-matches/create', { mode: 'battleroyale-solo-restricted' })).error, /busy/);
    assert.equal((await beat({ flow: 1, players: 0, lobbyTeamSize: 1, customCode: 0 })).endCustom, undefined);
});

test('everyone leaves the lobby: the code ends; a match nobody has joined yet stays', async () => {
    let r;
    for (let i = 0; i < 30; i++) { await beat({ flow: 1, lobbyTeamSize: 1, customCode: 0 }); r = await adm('/custom-matches/create', { mode: 'battleroyale-solo-restricted' }); if (r.success) break; await sleep(1000); }
    assert.equal(r.success, true, r.error);
    const lobby = n => beat({ flow: 2, players: n, lobbyTeamSize: 1, customCode: Number(r.code) });
    const live = async () => (await adm('/custom-matches')).matches.some(m => m.code === r.code);
    await lobby(0); await sleep(1200); await lobby(0);
    assert.equal(await live(), true, 'nobody came yet');
    await lobby(2); await sleep(1200); await lobby(1); await sleep(1200); await lobby(1);
    assert.equal(await live(), true, 'one is still there');
    await lobby(0); await sleep(300); await lobby(0);
    assert.equal(await live(), true, 'a moment to come back');
    await sleep(1000); await lobby(0);
    assert.equal(await live(), false);
});

test('a renamed player can still sign in with the launcher (by the name it knows or the new one)', async () => {
    const once = (first, want) => new Promise((done, bad) => { const ws = new WebSocket(`ws://127.0.0.1:${P.launcher}`); setTimeout(() => bad(new Error('no ' + want)), 4000).unref();
        ws.onmessage = e => { const m = JSON.parse(e.data); if (m.type === 'hello') ws.send(JSON.stringify(first)); else if (want.includes(m.type)) { ws.send(JSON.stringify({ type: 'get_party' })); done({ m, ws }); } }; });
    const { m: reg, ws } = await once({ type: 'register', username: 'beforeName' }, ['register_ok']);
    const changed = new Promise(r => { ws.onmessage = e => { const m = JSON.parse(e.data); if (m.type === 'username_changed') r(m); }; });
    ws.send(JSON.stringify({ type: 'change_username', username: 'afterName' }));
    assert.equal((await changed).username, 'afterName');
    ws.close();
    for (const name of ['beforeName', 'afterName']) { const a = await once({ type: 'login', username: name, token: reg.token }, ['login_ok', 'login_unknown', 'auth_error']); a.ws.close(); assert.equal(a.m.type, 'login_ok'); assert.equal(a.m.username, 'afterName'); }
    const bad = await once({ type: 'login', username: 'afterName', token: 'not-it' }, ['login_ok', 'login_unknown', 'auth_error']); bad.ws.close();
    assert.equal(bad.m.type, 'auth_error');
});

test('bots: one choice decides it', () => {
    const cfg = (options, mode = 'battleroyale-trio') => configFile({ id: 'x', name: 'x', ip: '1.2.3.4', port: 1, secret: 's', modes: [mode], options }, 'http://b');
    const lines = (o, m) => cfg(o, m).split('\r\n').filter(l => /^(SpawnBot|DynamicBots|MatchTarget|BotMode|CustomBots)=/.test(l)).join(' ');
    assert.equal(lines({ BotMode: 0, SpawnBot: 10, MatchTarget: 30 }), 'SpawnBot=0 DynamicBots=false MatchTarget=0');
    assert.equal(lines({ BotMode: 1, MatchTarget: 24 }), 'SpawnBot=0 DynamicBots=true MatchTarget=24');
    assert.equal(lines({ BotMode: 2, SpawnBot: 12 }), 'SpawnBot=12 DynamicBots=false MatchTarget=0');
    assert.equal(lines({}), 'SpawnBot=0 DynamicBots=true MatchTarget=0');
    assert.equal(lines({ DynamicBots: false, SpawnBot: 5 }), 'SpawnBot=5 DynamicBots=false MatchTarget=0', 'older settings keep their meaning');
    assert.equal(lines({ SpawnBot: 4 }, 'playground-playground'), 'SpawnBot=4');
});
