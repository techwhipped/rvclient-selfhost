// Milestone D: your game servers (Server.dll) talk to your backend (BACKEND-AGENT-GUIDE.md section 6).
// Server.dll searches the raw reply text for "success":true / "allowed":true / "allowed":false - WITHOUT spaces.
import { test } from 'node:test';
import { cfg, expect } from '../lib/config.mjs';
import { gameServer } from '../lib/server.mjs';

const srv = gameServer(cfg.serverApi, { ip: cfg.serverIp, port: cfg.serverPort, secret: cfg.secret });
const compact = (r, needle, what) => expect(r.text.includes(needle),
    `${what}: the raw reply must contain ${needle} exactly (no space after the colon - Server.dll searches the text); got ${r.text.slice(0, 200)}`);

test('D1 a heartbeat from a listed server is accepted', async () => {
    const r = await srv.heartbeat();
    expect(r.status === 200, `heartbeat: expected HTTP 200; got ${r.status} ${r.text.slice(0, 200)}`);
    compact(r, '"success":true', 'heartbeat');
});

test('D2 a heartbeat from an address that isn\'t on your list is refused', async () => {
    const r = await srv.heartbeat({}, { port: cfg.serverPort + 1111 });
    expect(!r.text.includes('"success":true'), `heartbeat from ${cfg.serverIp}:${cfg.serverPort + 1111} (not on your list) must not be accepted; got ${r.text.slice(0, 200)}`);
});

test('D3 a heartbeat with the wrong secret is refused', { skip: !cfg.secret && 'no --secret given' }, async () => {
    const r = await srv.heartbeat({}, { secret: cfg.secret + '-wrong' });
    expect(!r.text.includes('"success":true'), `heartbeat with a wrong secret must not be accepted; got ${r.text.slice(0, 200)}`);
});

test('D4 verify-player answers "allowed" for a player joining', async () => {
    const r = await srv.post('/dedicatedserver/verify-player', { name: 'conformance-player', clientIp: '198.51.100.7' });
    expect(r.status === 200, `verify-player: expected HTTP 200; got ${r.status}`);
    expect(r.text.includes('"allowed":true') || r.text.includes('"allowed":false'),
        `verify-player: the reply must contain "allowed":true or "allowed":false (no spaces); got ${r.text.slice(0, 200)}`);
});

test('D5 verify-join answers "allowed" for a party', async () => {
    const r = await srv.post('/dedicatedserver/verify-join', { partyId: 'conformance-party' });
    expect(r.status === 200, `verify-join: expected HTTP 200; got ${r.status}`);
    expect(r.text.includes('"allowed":true') || r.text.includes('"allowed":false'), `verify-join: the reply must contain "allowed":true or "allowed":false; got ${r.text.slice(0, 200)}`);
});

test('D6 match results are accepted', async () => {
    const r = await srv.post('/dedicatedserver/match-stats', {
        humans: 2, bots: 0, match: { key: 'conformance-match', ended: true },
        players: [
            { name: 'conformance-a', placement: 1, left: false, team: 0, stats: { knockouts: 1 } },
            { name: 'conformance-b', placement: 2, left: false, team: 1, stats: { knockouts: 0 } },
        ],
        events: [{ t: 120, killer: 'conformance-a', victim: 'conformance-b' }],
    });
    expect(r.status >= 200 && r.status < 300, `match-stats: expected a 2xx answer; got ${r.status} ${r.text.slice(0, 200)}`);
});
