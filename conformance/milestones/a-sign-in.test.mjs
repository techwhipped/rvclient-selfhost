// Milestone A: a player signs in and reaches the main menu (BACKEND-AGENT-GUIDE.md section 3).
import { test } from 'node:test';
import { createHash } from 'node:crypto';
import { cfg, expect, expectOk, isStr } from '../lib/config.mjs';
import { gameApi, gameSocket, uniqueName } from '../lib/game.mjs';

const api = gameApi(cfg.game);

test('A1 GET /health answers 200', async () => {
    const r = await api.request('/health', {}, null, { method: 'GET' });
    expect(r.status === 200, `GET /health must answer 200; got ${r.status}`);
});

test('A2 /login/get-preauth-info opens the door and names the API URLs', async () => {
    const r = await api.request('/login/get-preauth-info', {});
    expectOk(r, 'get-preauth-info');
    const b = r.body;
    expect(b.allow === true, 'get-preauth-info: "allow" must be true (false shows the maintenance message)');
    for (const k of ['restapi_url', 'messageapi_url'])
        expect(isStr(b[k]) && /^https?:\/\//.test(b[k]), `get-preauth-info: "${k}" must be your game API base URL (http:// or https://); got ${JSON.stringify(b[k])}`);
    expect(Number.isInteger(b.seconds) && b.seconds > 1_000_000_000, `get-preauth-info: "seconds" must be the server clock in Unix seconds (use 1665792000); got ${JSON.stringify(b.seconds)}`);
    for (const k of ['encryption_enabled', 'use_redirect'])
        expect(b[k] === false, `get-preauth-info: "${k}" must be false`);
});

test('A3 /login/get-login-ticket lets the player straight through', async () => {
    const r = await api.request('/login/get-login-ticket', {});
    expectOk(r, 'get-login-ticket');
    expect(Number.isInteger(r.body.ticket_index) && Number.isInteger(r.body.serving_index) && r.body.serving_index >= r.body.ticket_index,
        `get-login-ticket: needs integers ticket_index and serving_index with serving_index >= ticket_index; got ${JSON.stringify(r.body)}`);
});

let me;
test('A4 /accounts/authenticate-guest signs a player in (trailing slash, as the game sends it)', async () => {
    const name = uniqueName('rvc');
    me = await api.guest(name);
    for (const k of ['cozmo_id', 'token', 'username', 'login_session_id'])
        expect(isStr(me[k]) && me[k].length > 0, `authenticate-guest: "${k}" must be a non-empty string; got ${JSON.stringify(me[k])}`);
    for (const k of ['dev_name', 'eas_name'])
        expect(isStr(me[k]) && me[k].length > 0, `authenticate-guest: "${k}" must carry the display name (the game builds its profile from it); got ${JSON.stringify(me[k])}`);
    expect(me.allow !== false, 'authenticate-guest: "allow" must not be false');
});

test('A5 signed-in routes reject a missing or wrong token', async () => {
    const r = await api.request('/entitlements/query-entitlements', {}, 'not-a-real-token');
    expect(!(r.status === 200 && r.body?.success === true), `a route that needs a session must refuse a made-up token; it answered ${r.status} ${r.text.slice(0, 200)}`);
});

test('A6 account basics: legal docs, account info, version', async () => {
    const legal = await api.request('/accounts/get-required-legal-docs', {}, me.token);
    expectOk(legal, 'get-required-legal-docs');
    expect(Array.isArray(legal.body.legal_docs), 'get-required-legal-docs: "legal_docs" must be an array ([] = nothing to accept)');
    expectOk(await api.request('/accounts/accept-legal-doc', { doc: 'x' }, me.token), 'accept-legal-doc');
    const info = await api.request('/accounts/get-account-info', {}, me.token);
    expectOk(info, 'get-account-info');
    expect(info.body.account && typeof info.body.account === 'object', 'get-account-info: needs an "account" object');
    const v = await api.request('/version/version', {}, me.token);
    expectOk(v, 'version/version');
    expect(isStr(v.body.version), '/version/version: needs a "version" string');
});

test('A7 entitlements and store categories', async () => {
    const e = await api.request('/entitlements/query-entitlements', {}, me.token);
    expectOk(e, 'query-entitlements');
    expect(Array.isArray(e.body.entitlements), 'query-entitlements: "entitlements" must be an array');
    for (const it of e.body.entitlements.slice(0, 50))
        for (const k of ['id', 'item_id', 'name_space', 'status'])
            expect(k in it, `query-entitlements: every entitlement needs "${k}"; this one doesn't: ${JSON.stringify(it).slice(0, 200)}`);
    const s = await api.request('/store/query-categories', {}, me.token);
    expectOk(s, 'store/query-categories');
    expect(Array.isArray(s.body.categories), 'store/query-categories: "categories" must be an array (empty is fine)');
    for (const c of s.body.categories) {
        expect(typeof c.category_name === 'string' && typeof c.enabled === 'boolean', `store category: needs "category_name" (string) and "enabled" (boolean); got ${JSON.stringify(c).slice(0, 200)}`);
        let d;
        try { d = JSON.parse(c.description); } catch { throw new Error(`store category ${c.category_name}: "description" must be a JSON *string*`); }
        expect(d.Type === 'Store', `store category ${c.category_name}: the description JSON needs "Type": "Store"`);
        for (const k of ['Num_Slots', 'Expiration_Date', 'Ui_Treatment', 'Release_Date', 'Notification_Id', 'Ui_Order'])
            expect(k in d, `store category ${c.category_name}: the description JSON needs the key "${k}"`);
        for (const k of ['Expiration_Date', 'Release_Date'])
            expect(/^\d{4}\.\d{2}\.\d{2}-\d{2}\.\d{2}\.\d{2}$/.test(d[k]), `store category ${c.category_name}: "${k}" must look like 2025.12.31-00.00.00`);
    }
});

test('A8 player data: a starting document per type, lowercase keys, data as a JSON string, uploads come back', async () => {
    const types = await api.request('/playerdata/list-types', {}, me.token);
    expectOk(types, 'playerdata/list-types');
    expect(Array.isArray(types.body.types), 'playerdata/list-types: needs a "types" array');
    // The types the game downloads at sign-in.
    const want = ['localStorage', 'playerData', 'characterProfile', 'characterSavedLoadouts', 'seenItems', 'titleCardLoadout', 'repsTracking', 'recentPlayers'];
    const dl = await api.request('/playerdata/download-player-data', { items: want.map(type => ({ type, id: me.cozmo_id })) }, me.token);
    expectOk(dl, 'download-player-data');
    expect(Array.isArray(dl.body.items) && dl.body.items.length === want.length,
        `download-player-data: "items" must hold one entry per requested item; got ${JSON.stringify(dl.body.items)?.slice(0, 300)}`);
    for (const it of dl.body.items) {
        for (const k of ['id', 'type', 'data', 'last_update', 'nested'])
            expect(k in it, `download-player-data: every item needs the lowercase key "${k}" (PascalCase signs the player out); got ${JSON.stringify(it).slice(0, 200)}`);
        expect(isStr(it.data), `download-player-data: "data" must be a JSON string; got ${typeof it.data}`);
        let doc;
        try { doc = JSON.parse(it.data); } catch { throw new Error(`download-player-data: "${it.type}" data must be valid JSON`); }
        expect(doc && typeof doc === 'object', `download-player-data: "${it.type}" data must be a JSON object`);
    }
    const profile = JSON.parse(dl.body.items.find(i => i.type === 'characterProfile').data);
    expect(profile.activeLoadout && isStr(profile.activeLoadout.bodyShapeId), "download-player-data: a new player's characterProfile needs an activeLoadout with a starting body (see backend/defaults/player-data.json)");
    const up = await api.request('/playerdata/upload-player-data', { items: [{ type: 'seenItems', id: me.cozmo_id, data: '{"SeenItems":["conformance"]}', nested: false }] }, me.token);
    expectOk(up, 'upload-player-data');
    const again = await api.request('/playerdata/download-player-data', { items: [{ type: 'seenItems', id: me.cozmo_id }] }, me.token);
    expectOk(again, 'download-player-data (after upload)');
    const seen = again.body.items.find(i => i.type === 'seenItems');
    expect(seen && seen.data === '{"SeenItems":["conformance"]}', `download-player-data must return what upload-player-data stored; got ${JSON.stringify(seen)?.slice(0, 200)}`);
});

test('A9 title storage: MD5 hashes, no filehash in get-file-url, Range requests', async () => {
    const list = await api.request('/titlestorage/list-files', {}, me.token);
    expectOk(list, 'titlestorage/list-files');
    expect(Array.isArray(list.body.files), 'titlestorage/list-files: "files" must be an array (empty is fine)');
    for (const f of list.body.files.slice(0, 3)) {
        expect(isStr(f.filename) && /^[0-9a-f]{32}$/.test(f.filehash), `list-files: each file needs "filename" and "filehash" (MD5 hex); got ${JSON.stringify(f)}`);
        const u = await api.request('/titlestorage/get-file-url', { filename: f.filename }, me.token);
        expectOk(u, 'titlestorage/get-file-url');
        expect(!('filehash' in u.body), 'get-file-url: must NOT include "filehash" (the game then rejects the file)');
        expect(isStr(u.body.url), 'get-file-url: needs a "url"');
        const full = await fetch(u.body.url);
        const bytes = Buffer.from(await full.arrayBuffer());
        expect(full.status === 200, `GET ${u.body.url}: expected 200, got ${full.status}`);
        expect(createHash('md5').update(bytes).digest('hex') === f.filehash, `the MD5 of ${f.filename}'s bytes must equal its filehash from list-files`);
        if (bytes.length > 2) {
            const part = await fetch(u.body.url, { headers: { range: 'bytes=0-1' } });
            expect(part.status === 206, `GET ${u.body.url} with "Range: bytes=0-1" must answer 206 Partial Content; got ${part.status}`);
        }
    }
});

test('A10 presence and stats', async () => {
    expectOk(await api.request('/playerpresence/set-presence', { presence: { state: 'FRONTEND', game_session_id: '', game_data: '', has_voice_support: false, is_joinable: false } }, me.token), 'set-presence');
    const g = await api.request('/playerpresence/get-presence', { player_ids: [me.cozmo_id] }, me.token);
    expectOk(g, 'get-presence');
    expect(Array.isArray(g.body.player_presence_list), 'get-presence: needs "player_presence_list"');
    const p = g.body.player_presence_list.find(x => x.player_id === me.cozmo_id);
    expect(p && p.presence && isStr(p.presence.state), `get-presence: the list needs an entry for each asked player_id with presence.state; got ${JSON.stringify(g.body.player_presence_list).slice(0, 300)}`);
    const st = await api.request('/stats/get-stats', { stat_names: ['Wins'], stat_fields: ['Total'], player_ids: [me.cozmo_id], default_value: 0 }, me.token);
    expectOk(st, 'stats/get-stats');
    let rows;
    try { rows = JSON.parse(st.body.stat_items); } catch { throw new Error('stats/get-stats: "stat_items" must be a JSON *string*'); }
    expect(Array.isArray(rows) && rows.length === 1 && rows[0][0] === me.cozmo_id, `stats/get-stats: stat_items must be rows [player_id, ...]; got ${st.body.stat_items}`);
    expectOk(await api.request('/playerpresence/touch-presence', {}, me.token), 'touch-presence');
});

test('A11 Socket.IO: open packet, ping/pong, and a solo party waiting on /party', async () => {
    const s = await gameSocket(cfg.game, me.token);
    try {
        expect(isStr(s.info.sid), 'Engine.IO open packet: needs "sid"');
        await s.ping();
        await s.join('/party');
        const lc = await s.next('/party', 'leader_changed', () => true, 6000)
            .catch(() => { throw new Error('on /party connect a player with no party must get a solo party and a "leader_changed" push - without it the Play button never works'); });
        expect(isStr(lc.party_id) && lc.player_id === me.cozmo_id, `leader_changed must carry party_id and player_id (the leader = this player); got ${JSON.stringify(lc)}`);
        for (const ns of ['/friends', '/matchmaking', '/messages']) await s.join(ns);
    } finally { s.close(); }
});
