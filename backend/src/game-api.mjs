// The game API: sign-in, account basics, owned items, player data, title storage, presence, stats, friends and
// matchmaking over HTTP. Sessions are random tokens; only their digests are kept.
import { createHash } from 'node:crypto';
import { readFileSync, readdirSync, statSync, existsSync, writeFileSync, renameSync, openSync, fstatSync, closeSync } from 'node:fs';
import { join } from 'node:path';
import { ok, fail, baseUrl, callerAddress } from './http.mjs';
import { makeIngameNews } from './ingame-news.mjs';
import { newSecret, newId, digest, cleanName, text, isoNow, isPlainObject } from './util.mjs';

const SESSION_MS = 24 * 3600_000;
const SEASON_CLOCK = 1665792000;   // the clock the game's season logic expects (see the guide, 3.1)
const PUBLIC = new Set(['/health', '/login/get-preauth-info', '/login/get-login-ticket', '/accounts/authenticate-guest',
    '/accounts/authenticate-platform-token', '/version/version', '/test/ping', '/test/open-ping']);
const QUIET_OK = new Set(['/telemetry/post-events', '/touch/touch', '/test/ping', '/test/open-ping', '/stats/update-stats',
    '/playerpresence/touch-presence', '/accounts/accept-legal-doc', '/accounts/clear-accepted-legal-docs']);

export function makeGameApi({ settings, store, social, groups, matchmaker, realtime, limits, dir, dataDir, log, noteAddress = () => {} }) {
    // Game sign-ins: token digest -> { pid, expires }. Kept in <data>/game-sessions.json (digests only, never a token) so
    // a backend restart doesn't sign every running game out - found 12-06: a restart mid-match gave the player LN-210
    // ("error communicating with Epic Online Services") when the match ended. Ubuntu's own updates restart services too.
    const sessionsFile = join(dataDir, 'game-sessions.json');
    const sessions = new Map();
    try {
        if (existsSync(sessionsFile)) for (const [k, v] of JSON.parse(readFileSync(sessionsFile, 'utf8')))
            if (typeof k === 'string' && v && typeof v.pid === 'string' && v.expires > Date.now()) sessions.set(k, { pid: v.pid, expires: Number(v.expires) });
    } catch (e) { log('warn', 'game-sessions.json unreadable - players sign in again', { error: e.message }); }
    let sessionsDirty = false, sessionsTimer = null;
    function saveSessions() {
        sessionsTimer = null; sessionsDirty = false;
        try {
            const tmp = sessionsFile + '.tmp';
            writeFileSync(tmp, JSON.stringify([...sessions]), { mode: 0o600 });
            renameSync(tmp, sessionsFile);
        } catch (e) { log('warn', 'could not save game sign-ins', { error: e.message }); }
    }
    const sessionsChanged = () => { sessionsDirty = true; sessionsTimer ??= setTimeout(saveSessions, 3000); sessionsTimer.unref?.(); };
    // Each request moves a session's expiry on; that is saved with the next minute's sweep, not on every call.
    setInterval(() => { if (sessionsDirty || sessions.size) saveSessions(); }, 60_000).unref?.();
    const presence = new Map();   // pid -> { last_update, presence }
    // Starting documents for new players: the built-in ones, overridden per type by <data folder>/player-data-defaults.json.
    const defaults = JSON.parse(readFileSync(join(dir, 'defaults', 'player-data.json'), 'utf8'));
    const ownDefaults = join(dataDir, 'player-data-defaults.json');
    // Every item unlocked (owner 12-06: the locker was empty on a new community) unless settings.json lists its own.
    const defaultEntitlements = JSON.parse(readFileSync(join(dir, 'defaults', 'entitlements.json'), 'utf8'));
    if (existsSync(ownDefaults)) Object.assign(defaults, JSON.parse(readFileSync(ownDefaults, 'utf8')));
    // Title storage (the menu's tiles, notices, challenges and battle pass data): the built-in files in
    // backend/defaults/title-storage, and a host's own <data folder>/title-storage file of the same name replaces one.
    const titleDirs = [join(dataDir, 'title-storage'), join(dir, 'defaults', 'title-storage')];

    setInterval(() => { const now = Date.now(); for (const [k, s] of sessions) if (s.expires < now) { sessions.delete(k); sessionsDirty = true; } }, 60_000).unref?.();

    function openSession(p) {
        const token = newSecret(32);
        sessions.set(digest(token), { pid: p.pid, expires: Date.now() + SESSION_MS });
        sessionsChanged();
        store.touch(p);
        return token;
    }
    function sessionFrom(req) {
        const m = /^Token\s+(\S{10,200})$/.exec(String(req.headers.authorization || ''));
        if (!m) return null;
        const s = sessions.get(digest(m[1]));
        if (!s || s.expires < Date.now()) return null;
        s.expires = Date.now() + SESSION_MS;
        return s;
    }
    const signedIn = (p, token) => ok({ cozmo_id: p.pid, token, username: p.name, login_session_id: newId('ls'),
        dev_name: p.name, eas_name: p.name, psn_name: p.name, xbl_name: p.name, nn_name: p.name,
        last_login: isoNow(), enable_telemetry: true, enable_heartbeat: true, telemetry_filter_list: [], message: '', allow: true, is_redirected: false });

    // guest_name = "<name>[#rvt:<launcher token>][#rvk:<pc key>]"
    function guestSignIn(body, address) {
        if (!limits.take('signIn', address)) return [429, fail('Too many sign-ins - wait a minute')];
        const raw = text(body.guest_name, 600);
        if (!raw) return [400, fail('Missing name')];
        const [first, ...tags] = raw.split('#');
        const tag = k => tags.find(t => t.startsWith(k + ':'))?.slice(k.length + 1) ?? '';
        const launcherToken = tag('rvt');
        let p;
        if (launcherToken) {
            p = launcherToken.length <= 200 ? store.byToken(launcherToken) : null;
            if (!p) return [401, fail('Your launcher sign-in has expired - restart the launcher')];
        } else {
            if (!settings.allowGameOnlyGuests) return [403, fail('Start the game from the launcher')];
            const name = cleanName(first);
            if (!name) return [400, fail('Names are 3-20 letters, digits, spaces, dots, dashes or underscores')];
            const proof = `${text(body.guest_id, 200) ?? ''}|${tag('rvk')}`;
            p = store.byName(name);
            if (p?.tokenDigest) return [403, fail('That name belongs to a launcher account - start the game from the launcher')];
            if (p && p.guestProofDigest !== digest(proof)) return [403, fail('That name is taken')];
            p ??= store.createPlayer(name, { guestProof: proof });
        }
        if (p.blocked) return [403, fail('This account is blocked on this community')];
        return [200, signedIn(p, openSession(p))];
    }

    function playerDoc(p, type, id) {
        const saved = store.doc(p.pid, type, id);
        if (saved) return { id, type, data: saved.data, last_update: saved.at, nested: saved.nested };
        const base = defaults[type];
        const data = base === undefined ? '{}' : JSON.stringify(base).replaceAll('{name}', p.name.replace(/["\\]/g, ''));
        return { id, type, data, last_update: isoNow(), nested: false };
    }

    // Every .json under data/title-storage, with one level of subfolders as the game names them ("GameModeModule/DT_...json").
    function titleFiles() {
        const out = new Map();   // filename -> entry; the data folder's file wins over the built-in one
        for (const titleDir of titleDirs) {
            if (!existsSync(titleDir)) continue;
            for (const f of readdirSync(titleDir)) {
                const full = join(titleDir, f);
                const names = statSync(full).isDirectory() ? readdirSync(full).map(x => `${f}/${x}`) : [f];
                for (const name of names) {
                    if (out.has(name)) continue;
                    if (!/^[A-Za-z0-9_.-]+(\/[A-Za-z0-9_.-]+)?$/.test(name) || name.length > 128 || !name.endsWith('.json') || name.endsWith('.disabled.json')) continue;
                    const path = join(titleDir, ...name.split('/'));
                    // One handle for the check and the read, so the file cannot be swapped in between (file-system race).
                    let bytes;
                    try { const fd = openSync(path, 'r'); try { if (!fstatSync(fd).isFile()) continue; bytes = readFileSync(fd); } finally { closeSync(fd); } }
                    catch { continue; }
                    out.set(name, { filename: name, filehash: createHash('md5').update(bytes).digest('hex'), size: bytes.length, storage: 'remote', path });
                }
            }
        }
        // In-game news edited on the admin page: served instead of the notice tables on disk.
        for (const [name, f] of out) {
            const bytes = ingameNews.override(name);
            if (bytes) out.set(name, { ...f, filehash: createHash('md5').update(bytes).digest('hex'), size: bytes.length, bytes });
        }
        return [...out.values()];
    }
    // The notice tables as they are on disk (the host's copy, else the built-in one) - the editor's starting point.
    const ingameNews = makeIngameNews({ dataDir, dir, log, readOriginal: name => {
        for (const d of titleDirs) { const f = join(d, ...name.split('/')); if (existsSync(f)) return readFileSync(f); }
        return null;
    } });

    // Serves GET /titlestorage/file/<name> with Range support.
    function serveTitleFile(req, res, name) {
        let wanted = '';
        try { wanted = decodeURIComponent(name); } catch { wanted = ''; }
        const known = titleFiles().find(f => f.filename === wanted);   // only a file list-files offers - never a path the caller made up
        const file = known ? known.path : '';
        if (!known || !existsSync(file)) { res.writeHead(404); res.end(); return; }
        const bytes = known.bytes ?? readFileSync(file);
        const m = /^bytes=(\d*)-(\d*)$/.exec(String(req.headers.range || ''));
        if (m && bytes.length) {
            let start = m[1] === '' ? Math.max(0, bytes.length - Number(m[2])) : Number(m[1]);
            let end = m[1] === '' || m[2] === '' ? bytes.length - 1 : Math.min(Number(m[2]), bytes.length - 1);
            if (start > end || start >= bytes.length) { res.writeHead(416, { 'content-range': `bytes */${bytes.length}` }); res.end(); return; }
            res.writeHead(206, { 'content-type': 'application/octet-stream', 'content-range': `bytes ${start}-${end}/${bytes.length}`, 'content-length': end - start + 1, 'accept-ranges': 'bytes' });
            res.end(bytes.subarray(start, end + 1));
            return;
        }
        res.writeHead(200, { 'content-type': 'application/octet-stream', 'content-length': bytes.length, 'accept-ranges': 'bytes' });
        res.end(bytes);
    }

    // Returns [status, body] for one game API call.
    async function call(route, body, req) {
        const address = callerAddress(req, settings.trustProxy);
        if (route === '/health') return [200, ok({ status: 'ok' })];
        if (route === '/version/version') return [200, ok({ version: '1.59.1' })];
        if (route === '/login/get-preauth-info') {
            const base = baseUrl(req, settings);
            return [200, ok({ message: '', allow: true, api_key: 'self-hosted', data_encryption_key: '', dedicated_server_key: '',
                iso: 'US', public_ip: address, restapi_url: base, messageapi_url: base, seconds: SEASON_CLOCK, encryption_enabled: false, use_redirect: false })];
        }
        if (route === '/login/get-login-ticket') return [200, ok({ ticket_index: 1, serving_index: 1, polling_interval: 1 })];
        if (route === '/accounts/authenticate-guest') return guestSignIn(body, address);

        const session = sessionFrom(req);
        if (route === '/accounts/authenticate-platform-token') {
            if (!session) return [401, fail('Session expired')];
            const p = store.player(session.pid);
            return p && !p.blocked ? [200, signedIn(p, String(req.headers.authorization).slice(6).trim())] : [403, fail('Not allowed')];
        }
        if (PUBLIC.has(route)) return [200, ok()];
        if (!session) return [401, fail('Not signed in')];
        const me = store.player(session.pid);
        if (!me || me.blocked) return [403, fail('Not allowed')];
        if (!limits.take('gameRequest', me.pid)) return [429, fail('Too many requests')];
        noteAddress(me.pid, address);
        if (QUIET_OK.has(route)) return [200, ok()];
        const target = () => store.player(text(body.player_id ?? body.cozmo_id ?? body.playerId ?? body.id) ?? '');

        switch (route) {
            case '/accounts/get-required-legal-docs': return [200, ok({ legal_docs: [] })];
            case '/accounts/get-account-info': return [200, ok({ account: social.account(me) })];
            case '/accounts/get-accounts-info': {
                const ids = (Array.isArray(body.player_ids) ? body.player_ids : Array.isArray(body.cozmo_ids) ? body.cozmo_ids : []).slice(0, 100);
                return [200, ok({ accounts: ids.map(id => store.player(String(id))).filter(Boolean).map(social.account) })];
            }
            case '/accounts/get-blocked-players': return [200, ok({ blocked_players: store.blocksOf(me.pid).map(store.player).filter(Boolean).map(social.account) })];
            case '/accounts/block-player': { const t = target(); if (!t || t.pid === me.pid) return [400, fail('Unknown player')]; store.block(me.pid, t.pid); return [200, ok()]; }
            case '/accounts/unblock-player': { const t = target(); if (t) store.unblock(me.pid, t.pid); return [200, ok()]; }
            case '/accounts/query-ban-info': return [200, ok({ banned: false })];
            case '/entitlements/query-entitlements':
                return [200, ok({ entitlements: (settings.entitlements?.length ? settings.entitlements : defaultEntitlements).slice(0, 5000).map(e => (typeof e === 'string' ? { item_id: e, name: e } : e))
                    .filter(e => e && typeof e.item_id === 'string').map(({ item_id: item, name }) => ({ id: `ent_${item}`, name: String(name ?? item), item_id: String(item), name_space: '',
                    status: 'ACTIVE', consumable: false, consumed_count: 0, remaining_count: 1, start_date: '', end_date: '', player_id: me.pid, source_id: '', source_type: '', is_exclusive: false })) })];
            case '/store/query-categories': return [200, ok({ categories: settings.storeCategories ?? [] })];
            case '/store/get-coin-balance': case '/entitlements/get-coin-balance':
                return [200, ok({ count: 0, itemized_coin_info: { debt: 0, complimentary: 0, earned: 0, platforms: [] } })];
            case '/store/query-offers-by-filter': case '/store/query-offers-by-id': return [200, ok({ offers: [] })];
            case '/playerdata/list-types': return [200, ok({ types: [...new Set(['LocalStorage', 'RemoteStorage', 'CharacterProfile', 'SeenItems', 'TitleCardLoadoutIds', ...Object.keys(defaults).filter(k => !k.startsWith('_')), ...store.docTypes(me.pid)])] })];
            case '/playerdata/download-player-data': {
                const items = (Array.isArray(body.items) ? body.items : []).slice(0, 32);
                return [200, ok({ items: items.map(i => playerDoc(me, text(i?.type ?? i?.Type, 64) ?? '', text(i?.id ?? i?.ID, 128) ?? '')) })];
            }
            case '/playerdata/upload-player-data': {
                for (const i of (Array.isArray(body.items) ? body.items : []).slice(0, 32)) {
                    const type = text(i?.type, 64), id = text(i?.id, 128), data = text(i?.data, 64 * 1024);
                    if (!type || id === null || data === null) return [400, fail('Invalid player data item')];
                    if (!store.putDoc(me.pid, type, id, data, i.nested)) return [400, fail('Too many player data documents')];
                }
                return [200, ok()];
            }
            case '/titlestorage/list-files': return [200, ok({ files: titleFiles().map(({ path, bytes, ...f }) => f) })];
            case '/titlestorage/get-file-url': {
                const f = titleFiles().find(x => x.filename === text(body.filename ?? body.file_name, 128));
                const name = text(body.filename ?? body.file_name, 128) ?? '';
                return [200, ok({ url: `${baseUrl(req, settings)}/titlestorage/file/${encodeURIComponent(name)}`, size: String(f?.size ?? 0) })];
            }
            case '/playerpresence/set-presence': {
                const p = isPlainObject(body.presence) ? body.presence : {};
                const rec = { last_update: isoNow(), presence: { state: text(p.state, 32) ?? 'FRONTEND', game_session_id: text(p.game_session_id, 128) ?? '',
                    game_data: text(p.game_data, 4096) ?? '', has_voice_support: !!p.has_voice_support, is_joinable: !!p.is_joinable } };
                presence.set(me.pid, rec);
                social.presenceToFriends(me.pid, { player_id: me.pid, ...rec });
                return [200, ok()];
            }
            case '/playerpresence/get-presence': {
                const ids = (Array.isArray(body.player_ids) ? body.player_ids : [body.player_id]).filter(v => typeof v === 'string').slice(0, 200);
                return [200, ok({ player_presence_list: ids.map(id => ({ player_id: id, ...(presence.get(id) ?? { last_update: isoNow(),
                    presence: { state: realtime.online(id) ? 'FRONTEND' : 'OFFLINE', game_session_id: '', game_data: '', has_voice_support: false, is_joinable: false } }) })) })];
            }
            case '/stats/get-stats': {
                const names = (Array.isArray(body.stat_names) ? body.stat_names : []).slice(0, 256);
                const fields = (Array.isArray(body.stat_fields) ? body.stat_fields : []).slice(0, 32);
                const ids = (Array.isArray(body.player_ids) ? body.player_ids : []).filter(v => typeof v === 'string').slice(0, 64);
                const dv = Number.isFinite(Number(body.default_value)) ? Number(body.default_value) : 0;
                return [200, ok({ stat_names: names, stat_fields: fields, stat_items: JSON.stringify(ids.map(id => [id, ...names.map(() => fields.map(() => dv))])) })];
            }
            case '/leaderboards/get-leaderboard': case '/leaderboards/get-leaderboard-around-player': return [200, ok({ entries: [] })];
            // ---- friends ----
            case '/friends/get-friends': return [200, ok(social.friendsView(me.pid))];
            case '/friends/get-friend-requests': return [200, social.friendsView(me.pid).received_requests];
            case '/friends/get-outgoing-friend-requests': return [200, social.friendsView(me.pid).sent_requests];
            case '/friends/send-request': case '/friends/send-friend-request': return wrap(social.request(me, target()));
            case '/friends/accept-request': case '/friends/accept-friend-request': return wrap(social.accept(me, target()));
            case '/friends/decline-request': case '/friends/decline-friend-request': return wrap(social.decline(me, target()));
            case '/friends/remove-friend': return wrap(social.remove(me, target()));
            // ---- matchmaking ----
            case '/gamelift/list-matchmaking-configurations': return [200, ok({ Configurations: matchmaker.configurations() })];
            case '/gamelift/get-regions': return [200, ok({ regions: [{ name: settings.regionName, display_name: settings.regionName, description: '', enabled: true }] })];
            case '/matchmaking/get-region': case '/matchmaking/set-region':
                return [200, ok({ region: settings.regionName, regions: [{ key: settings.regionName, name: settings.regionName }], latency: {} })];
            case '/gamelift/start-matchmaking': return wrap(matchmaker.start(me.pid, body));
            case '/gamelift/describe-matchmaking': return wrap(matchmaker.describe(me.pid, body));
            case '/gamelift/stop-matchmaking': return wrap(matchmaker.stop(me.pid, body));
            case '/gamelift/get-current-build-info': return [200, ok({ build_version: '1.59.1', sdk_version: '1.0.0', environment: 'self-hosted' })];
            default:
                return [200, ok()];   // optional services the game calls (purchases, telemetry...)
        }
    }
    const wrap = r => [200, r];

    return { call, serveTitleFile, sessionFrom, ingameNews, flushSessions: saveSessions, signedInPlayer: req => { const s = sessionFrom(req); return s ? store.player(s.pid) : null; }, log };
}
