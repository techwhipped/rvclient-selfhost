// Milestone B: friends and parties, in the game and in the launcher (BACKEND-AGENT-GUIDE.md section 4).
import { test } from 'node:test';
import { cfg, expect, expectOk, isStr, sleep } from '../lib/config.mjs';
import { gameApi, gameSocket, uniqueName } from '../lib/game.mjs';
import { launcherClient } from '../lib/launcher.mjs';

const api = gameApi(cfg.game);
const open = [];
const track = x => (open.push(x), x);
test.after(() => { for (const x of open) try { x.close(); } catch { /* gone */ } });

// ---- in the game ----
let a, b, sa, sb, partyA;
test('B1 two players in the game, each with a solo party', async () => {
    a = await api.guest(uniqueName('rva'));
    b = await api.guest(uniqueName('rvb'));
    sa = track(await gameSocket(cfg.game, a.token));
    sb = track(await gameSocket(cfg.game, b.token));
    for (const [s, p] of [[sa, a], [sb, b]]) {
        await s.join('/party'); await s.join('/friends'); await s.join('/messages');
        const lc = await s.next('/party', 'leader_changed', m => m.player_id === p.cozmo_id);
        if (p === a) partyA = lc.party_id;
    }
    expect(isStr(partyA), 'leader_changed on /party connect must carry party_id');
});

test('B2 friend request, accept, and both friend lists', async () => {
    const sent = await api.request('/friends/send-request', { player_id: b.cozmo_id }, a.token);
    expectOk(sent, 'friends/send-request {player_id}');
    await sb.next('/friends', 'friend_request_received', () => true, 6000)
        .catch(() => { throw new Error('after send-request the other player must get a "friend_request_received" push on /friends'); });
    const pending = await api.request('/friends/get-friend-requests', {}, b.token);
    const list = Array.isArray(pending.body) ? pending.body : null;
    expect(pending.status === 200 && list, `friends/get-friend-requests must answer a bare JSON array of accounts (not an object); got ${pending.text.slice(0, 200)}`);
    expectOk(await api.request('/friends/accept-request', { player_id: a.cozmo_id }, b.token), 'friends/accept-request {player_id}');
    await sa.next('/friends', 'friends_list_updated', () => true, 6000)
        .catch(() => { throw new Error('after an accept both players must get "friends_list_updated" on /friends'); });
    const fa = await api.request('/friends/get-friends', {}, a.token);
    expectOk(fa, 'friends/get-friends');
    for (const k of ['friends', 'sent_requests', 'received_requests'])
        expect(Array.isArray(fa.body[k]), `friends/get-friends: needs the array "${k}"`);
    expect(fa.body.friends.some(f => JSON.stringify(f).includes(b.cozmo_id)), `friends/get-friends: the new friend must be listed (an account object carrying their id); got ${JSON.stringify(fa.body.friends).slice(0, 300)}`);
});

test('B3 invite, join, leader change and leave in a party', async () => {
    const inv = await sa.emit('/party', 'invite_player', { invite_player_id: b.cozmo_id });
    expect(inv.success !== false, `invite_player must be acknowledged with success; got ${JSON.stringify(inv)}`);
    const got = await sb.next('/party', 'player_invited', m => m.party_id === partyA, 6000)
        .catch(() => { throw new Error('the invited player must get a "player_invited" push on /party carrying party_id'); });
    const join = await sb.emit('/party', 'join_party', { party_id: got.party_id });
    expect(join.success !== false && join.party_id === partyA, `join_party must answer the party (party_id, leader_id, max_players, members); got ${JSON.stringify(join).slice(0, 300)}`);
    expect(Array.isArray(join.members) && join.members.length === 2, `after join_party the party must list 2 members; got ${JSON.stringify(join.members)}`);
    for (const m of join.members)
        for (const k of ['party_id', 'player_id', 'slot', 'player_metadata', 'player_data'])
            expect(k in m, `party members need "${k}"; got ${JSON.stringify(m)}`);
    await sa.next('/party', 'player_joined', m => m.player_id === b.cozmo_id)
        .catch(() => { throw new Error('the members already in the party must get "player_joined" for the newcomer'); });
    const md = await sb.emit('/party', 'update_member_data', { player_metadata: '{"ready":true}' });
    expect(md.success !== false, `update_member_data must be acknowledged; got ${JSON.stringify(md)}`);
    await sa.next('/party', 'member_data_updated', m => m.player_id === b.cozmo_id)
        .catch(() => { throw new Error('the others must get "member_data_updated" when a member changes their data'); });
    const lead = await sa.emit('/party', 'change_leader', { player_id: b.cozmo_id });
    expect(lead.success !== false, `change_leader must be acknowledged; got ${JSON.stringify(lead)}`);
    await sb.next('/party', 'leader_changed', m => m.player_id === b.cozmo_id)
        .catch(() => { throw new Error('everyone must get "leader_changed" with the new leader'); });
    const left = await sa.emit('/party', 'leave_party', {});
    expect(left.success !== false, `leave_party must be acknowledged; got ${JSON.stringify(left)}`);
    await sb.next('/party', 'player_left', m => m.player_id === a.cozmo_id)
        .catch(() => { throw new Error('the members left behind must get "player_left"'); });
});

test('B4 a non-member can\'t join a party without an invite', async () => {
    const c = await api.guest(uniqueName('rvc'));
    const sc = track(await gameSocket(cfg.game, c.token));
    await sc.join('/party');
    await sc.next('/party', 'leader_changed', m => m.player_id === c.cozmo_id);
    const r = await sc.emit('/party', 'join_party', { party_id: partyA });
    expect(r.success === false, `join_party without an invite must be refused (success:false); got ${JSON.stringify(r).slice(0, 200)}`);
});

// ---- in the launcher ----
let la, lb, accA, accB;
test('B5 launcher: hello protocol 2, then register', async () => {
    la = track(await launcherClient(cfg.launcher));
    const hello = await la.next('hello', () => true, 5000).catch(() => { throw new Error('the launcher service must send {"type":"hello","protocol":2} as soon as a client connects'); });
    expect(hello.protocol === 2, `hello must say protocol 2 (the launcher refuses anything else); got ${JSON.stringify(hello)}`);
    accA = await la.ask({ type: 'register', username: uniqueName('rva'), pc: 'conformance-pc-a', machine: 'conformance', version: '0.0.0' }, ['register_ok', 'register_error', 'register_challenge', 'register_pending']);
    expect(accA.type === 'register_ok', `register must answer register_ok for a fresh name; got ${JSON.stringify(accA).slice(0, 300)}`);
    for (const k of ['id', 'username', 'token']) expect(accA[k] !== undefined && accA[k] !== '', `register_ok needs "${k}"`);
    await la.next('server_catalog', () => true, 5000).then(c => expect(Array.isArray(c.servers), 'server_catalog needs a "servers" array'))
        .catch(e => { throw new Error(`after register_ok send {"type":"server_catalog","servers":[...]}: ${e.message}`); });
});

test('B6 launcher: sign in again with the saved token', async () => {
    lb = track(await launcherClient(cfg.launcher));
    await lb.next('hello');
    accB = await lb.ask({ type: 'register', username: uniqueName('rvb'), pc: 'conformance-pc-b', machine: 'conformance', version: '0.0.0' }, ['register_ok', 'register_error']);
    expect(accB.type === 'register_ok', `register (second player) must succeed; got ${JSON.stringify(accB).slice(0, 200)}`);
    const again = track(await launcherClient(cfg.launcher));
    await again.next('hello');
    const r = await again.ask({ type: 'login', username: accA.username, token: accA.token, pc: 'conformance-pc-a', machine: 'conformance', version: '0.0.0' }, ['login_ok', 'login_unknown', 'auth_error']);
    expect(r.type === 'login_ok' && String(r.id) === String(accA.id), `login with the token from register_ok must answer login_ok for the same id; got ${JSON.stringify(r).slice(0, 200)}`);
    const bad = track(await launcherClient(cfg.launcher));
    await bad.next('hello');
    const no = await bad.ask({ type: 'login', username: accA.username, token: 'wrong-token', pc: 'x', machine: 'conformance', version: '0.0.0' }, ['login_ok', 'login_unknown', 'auth_error']);
    expect(no.type !== 'login_ok', 'login with a wrong token must NOT answer login_ok');
});

test('B7 launcher: friend request by name, accept by id, both lists', async () => {
    la.send({ type: 'send_friend_request', username: accB.username });
    await la.next('friend_request_sent', () => true, 5000).catch(() => { throw new Error('send_friend_request {username} must answer friend_request_sent'); });
    const pend = await lb.next('pending_requests', m => Array.isArray(m.requests) && m.requests.length > 0, 6000)
        .catch(() => { throw new Error('the other player must get pending_requests {requests:[...]} with the new request'); });
    const from = pend.requests[0];
    lb.send({ type: 'accept_friend_request', id: from.id ?? from.from_id ?? accA.id });
    await lb.next('friend_accepted', () => true, 5000).catch(() => { throw new Error('accept_friend_request {id} must answer friend_accepted'); });
    await la.next('friends_list', m => Array.isArray(m.friends) && m.friends.some(f => String(f.id) === String(accB.id)), 6000)
        .catch(() => { throw new Error('after an accept, push friends_list {friends:[{id, username, ...}]} including the new friend'); });
});

test('B8 the launcher account and the game sign-in are the same player', async () => {
    // Client.dll appends "#rvt:<launcher token>" to guest_name; the backend signs that game session in as the launcher
    // account. (Parties themselves live in the game, over /party - the launcher keeps no party state.)
    const ga = await api.guest(`${accA.username}#rvt:${accA.token}`);
    expect(ga.username === accA.username, `a game sign-in carrying "#rvt:<launcher token>" must sign in as that launcher account ("${accA.username}"); got ${JSON.stringify(ga.username)}`);
    const again = await api.guest(`${accA.username}#rvt:${accA.token}`);
    expect(again.cozmo_id === ga.cozmo_id, 'signing in to the game again with the same launcher token must give the same cozmo_id');
    const gb = await api.guest(`${accB.username}#rvt:${accB.token}`);
    const fr = await api.request('/friends/get-friends', {}, ga.token);
    expectOk(fr, 'friends/get-friends (linked account)');
    expect(fr.body.friends.some(f => JSON.stringify(f).includes(gb.cozmo_id)),
        'friends made in the launcher (B7) must be the same friends in the game: get-friends of the linked account must list the other player');
    const steal = await api.request('/accounts/authenticate-guest', { guest_name: `${accA.username}#rvt:not-the-token`, guest_id: 'x' });
    expect(!(steal.body?.success === true && steal.body?.username === accA.username),
        "a game sign-in with a launcher account's name but a wrong token must not sign in as that account");
    await sleep(20);
});
