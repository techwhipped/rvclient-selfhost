// Milestone C: matchmaking into one of your game servers (BACKEND-AGENT-GUIDE.md section 5).
// Needs one game server on your list: --server-ip/--server-port/--secret and the config it serves (--config).
import { test } from 'node:test';
import { cfg, expect, expectOk, isStr, sleep } from '../lib/config.mjs';
import { gameApi, gameSocket, uniqueName } from '../lib/game.mjs';
import { gameServer } from '../lib/server.mjs';
import { launcherClient } from '../lib/launcher.mjs';

const api = gameApi(cfg.game);
const srv = gameServer(cfg.serverApi, { ip: cfg.serverIp, port: cfg.serverPort, secret: cfg.secret });
const open = [];
let beating = null;
test.after(() => { clearInterval(beating); for (const x of open) try { x.close(); } catch { /* gone */ } });

let me, config;
test('C1 matchmaking configurations and regions', async () => {
    me = await api.guest(uniqueName('rvm'));
    const r = await api.request('/gamelift/list-matchmaking-configurations', {}, me.token, { method: 'GET' });
    expectOk(r, 'GET /gamelift/list-matchmaking-configurations');
    const list = r.body.Configurations;
    expect(Array.isArray(list) && list.length > 0, 'list-matchmaking-configurations: needs a non-empty "Configurations" array');
    for (const c of list) expect(isStr(c.ConfigName) && typeof c.Enabled === 'boolean', `each configuration needs "ConfigName" (string) and "Enabled" (boolean); got ${JSON.stringify(c).slice(0, 200)}`);
    config = cfg.config || list.find(c => c.Enabled)?.ConfigName;
    expect(list.some(c => c.ConfigName === config && c.Enabled), `the config to test ("${config}") must be listed and Enabled - pass --config <name>`);
    const g = await api.request('/gamelift/get-regions', {}, me.token, { method: 'GET' });
    expectOk(g, 'GET /gamelift/get-regions');
    expect(Array.isArray(g.body.regions), 'get-regions: needs a "regions" array');
});

test('C2 a ticket reaches COMPLETED with your server\'s address, and /matchmaking is told', async () => {
    const hb = await srv.heartbeat();
    expect(hb.body?.success === true, `the test server's heartbeat must be accepted first (is ${cfg.serverIp}:${cfg.serverPort} on your server list with this secret, serving "${config}"?); got ${hb.status} ${hb.text.slice(0, 200)}`);
    beating = setInterval(() => srv.heartbeat().catch(() => {}), 2000);
    const s = await gameSocket(cfg.game, me.token);
    open.push(s);
    await s.join('/party');
    await s.next('/party', 'leader_changed', m => m.player_id === me.cozmo_id);
    await s.join('/matchmaking');
    const start = await api.request('/gamelift/start-matchmaking', { MatchConfig: config }, me.token);
    expectOk(start, 'start-matchmaking {MatchConfig}');
    const id = start.body.TicketId ?? start.body.ticket_id;
    expect(isStr(id) && id, `start-matchmaking: answer the ticket id as "TicketId" (and/or "ticket_id"); got ${start.text.slice(0, 200)}`);
    let ticket = null;
    for (let i = 0; i < 30 && ticket?.Status !== 'COMPLETED'; i++) {
        const d = await api.request('/gamelift/describe-matchmaking', { ticket_id: id }, me.token);
        expectOk(d, 'describe-matchmaking {ticket_id}');
        const tl = d.body.TicketList ?? d.body.ticketList;
        expect(Array.isArray(tl), 'describe-matchmaking: needs "TicketList" (an array of tickets)');
        ticket = tl.find(t => t.TicketId === id) ?? null;
        expect(ticket, `describe-matchmaking: the player's own ticket ${id} must be in TicketList`);
        expect(['QUEUED', 'SEARCHING', 'REQUIRES_ACCEPTANCE', 'PLACING', 'COMPLETED'].includes(ticket.Status), `ticket Status must be a GameLift status (QUEUED, SEARCHING, PLACING, COMPLETED...); got ${ticket.Status} ${ticket.StatusMessage ?? ''}`);
        if (ticket.Status !== 'COMPLETED') await sleep(1000);
    }
    expect(ticket?.Status === 'COMPLETED', `the ticket must reach COMPLETED within 30 s while your server is joinable; it stayed ${ticket?.Status}`);
    for (const k of ['TicketId', 'ConfigurationName', 'Status', 'Players', 'GameSessionConnectionInfo'])
        expect(k in ticket, `a ticket needs "${k}" (PascalCase, AWS GameLift shape)`);
    expect(ticket.Players.some(p => p.PlayerId === me.cozmo_id), 'ticket.Players must list the player as {PlayerId, ...}');
    const gi = ticket.GameSessionConnectionInfo;
    expect(gi.IpAddress === cfg.serverIp && Number(gi.Port) === cfg.serverPort, `GameSessionConnectionInfo must point at your server (IpAddress "${cfg.serverIp}", Port ${cfg.serverPort}); got ${JSON.stringify(gi).slice(0, 200)}`);
    expect(Array.isArray(gi.MatchedPlayerSessions) && gi.MatchedPlayerSessions.some(m => m.PlayerId === me.cozmo_id && isStr(m.PlayerSessionId) && m.PlayerSessionId),
        'GameSessionConnectionInfo.MatchedPlayerSessions must hold {PlayerId, PlayerSessionId} for the player');
    await s.next('/matchmaking', 'matchmaking_updated', () => true, 8000)
        .catch(() => { throw new Error('while a ticket changes, push "matchmaking_updated" (the full ticket) on /matchmaking'); });
});

test('C3 stop-matchmaking cancels the player\'s own ticket only', async () => {
    const p = await api.guest(uniqueName('rvs'));
    const other = await api.guest(uniqueName('rvo'));
    clearInterval(beating);   // no joinable heartbeats now, so the ticket can't complete before it's stopped
    const start = await api.request('/gamelift/start-matchmaking', { MatchConfig: config }, p.token);
    expectOk(start, 'start-matchmaking');
    const id = start.body.TicketId ?? start.body.ticket_id;
    const foreign = await api.request('/gamelift/stop-matchmaking', { ticket_id: id }, other.token);
    expect(foreign.body?.success === false, `stop-matchmaking for someone else's ticket must be refused; got ${foreign.text.slice(0, 200)}`);
    expectOk(await api.request('/gamelift/stop-matchmaking', { ticket_id: id }, p.token), 'stop-matchmaking {ticket_id}');
    const d = await api.request('/gamelift/describe-matchmaking', { ticket_id: id }, p.token);
    const t = (d.body?.TicketList ?? []).find(x => x.TicketId === id);
    expect(!t || ['CANCELLED', 'COMPLETED'].includes(t.Status), `after stop-matchmaking the ticket must be CANCELLED (or gone); got ${t?.Status}`);
});

test('C4 launcher: queue status and server status', async () => {
    const l = await launcherClient(cfg.launcher);
    open.push(l);
    await l.next('hello');
    const reg = await l.ask({ type: 'register', username: uniqueName('rvq'), pc: 'conformance-pc-q', machine: 'conformance', version: '0.0.0' }, ['register_ok', 'register_error']);
    expect(reg.type === 'register_ok', 'register must succeed');
    const q = await l.ask({ type: 'get_queue_status' }, ['queue_status']).catch(() => { throw new Error('get_queue_status must answer {"type":"queue_status", ...}'); });
    expect(q && typeof q === 'object', 'queue_status must be an object');
    const st = await l.ask({ type: 'get_server_status' }, ['server_status']).catch(() => { throw new Error('get_server_status must answer {"type":"server_status","servers":[...]}'); });
    expect(Array.isArray(st.servers), 'server_status needs a "servers" array');
});
