// The launcher service: accounts (register / login with a saved token), friends, news, server list and status.
// One JSON object per WebSocket text frame; protocol 2. Parties live in the game (/party), not here.
import { acceptUpgrade } from './websocket.mjs';
import { callerAddress } from './http.mjs';
import { cleanCode } from './custom.mjs';
import { newSecret, digest, sameDigest, cleanName, text } from './util.mjs';

export function makeLauncherService({ settings, store, social, fleet, matchmaker, limits, log, custom = null, addressFor = (from, ip) => ip, hostKeys = null }) {
    const linksOf = new Map();   // pid -> Set(link)

    const send = (link, msg) => link.send(JSON.stringify(msg));
    const toAll = (pid, msg) => { for (const l of linksOf.get(pid) ?? []) send(l, msg); };
    const entry = (p, withOnline = true) => ({ id: p.number, username: p.name, ...(withOnline ? { online: linksOf.has(p.pid) } : {}) });

    const customView = p => ({ type: 'custom', ...custom.forPlayer(p.pid) });

    const regionKeys = v => [...new Set((Array.isArray(v) ? v : []).map(String))].filter(r => fleet.regions().includes(r)).slice(0, 50);
    function regionInfo(p) {
        const all = fleet.regions(), chosen = p.prefs?.region ?? 'auto';
        return { type: 'region_info', region: ['auto', 'preferred', ...all].includes(chosen) ? chosen : 'auto', regions: all.map(r => ({ key: r, name: r, hosted: 'official' })),
            privateServers: [], communityServers: [], officialOnly: false, requireUpdated: false, hiddenServers: regionKeys(p.prefs?.hidden), favoriteRegions: regionKeys(p.prefs?.favorites), leader: null };
    }

    function friendSets(pid) {
        const v = social.friendsView(pid);
        const asEntries = list => list.map(a => store.player(a.id)).filter(Boolean);
        toAll(pid, { type: 'friends_list', friends: asEntries(v.friends).map(p => entry(p)) });
        toAll(pid, { type: 'pending_requests', requests: asEntries(v.received_requests).map(p => entry(p, false)) });
    }
    social.onLauncherChange(friendSets);

    function welcome(link, p, kind, extra = {}) {
        // A launcher gets the community's ODIN key for the game's voice config ("" = none: no chat box or voice in game).
        const voice = link.rvGame ? {} : { voiceKey: settings.odinAccessKey || '' };
        send(link, { type: kind, id: p.number, username: p.name, ...voice, ...extra });
        send(link, { type: 'server_catalog', servers: fleet.catalog() });
        const wasOnline = linksOf.has(p.pid);
        if (!wasOnline) linksOf.set(p.pid, new Set());
        linksOf.get(p.pid).add(link);
        friendSets(p.pid);
        if (!wasOnline) for (const f of store.friendsOf(p.pid)) toAll(f, { type: 'friend_status', id: p.number, username: p.name, online: true });
    }

    function attach(req, socket, head) {
        const link = acceptUpgrade(req, socket, head, { maxMessage: 128 * 1024, idleMs: 180_000 });
        if (!link) return;
        const address = callerAddress(req, settings.trustProxy);
        const conn = { player: null, key: newSecret(9) };
        send(link, { type: 'hello', protocol: 2 });
        link.onClose(() => {
            const p = conn.player;
            if (!p) return;
            const set = linksOf.get(p.pid);
            set?.delete(link);
            if (set && !set.size) {
                linksOf.delete(p.pid);
                for (const f of store.friendsOf(p.pid)) toAll(f, { type: 'friend_status', id: p.number, username: p.name, online: false });
            }
        });
        link.onText(raw => {
            if (!limits.take('launcherMessage', conn.key)) { send(link, { type: 'error', error: 'Slow down' }); return; }
            let msg;
            try { msg = JSON.parse(raw); } catch { send(link, { type: 'error', error: 'Invalid message' }); return; }
            if (!msg || typeof msg !== 'object' || typeof msg.type !== 'string') { send(link, { type: 'error', error: 'Invalid message' }); return; }
            try { handle(link, conn, address, msg); }
            catch (e) { log('warn', 'launcher message failed', { type: msg.type, error: e.message }); send(link, { type: 'error', error: 'Something went wrong' }); }
        });
    }

    function handle(link, conn, address, msg) {
        if (msg.type === 'register') {
            if (conn.player) { send(link, { type: 'register_error', error: 'Already signed in' }); return; }
            if (!limits.take('register', address)) { send(link, { type: 'register_error', error: 'Too many new accounts from your network - try again later' }); return; }
            const name = cleanName(msg.username);
            if (!name) { send(link, { type: 'register_error', error: 'Names are 3-20 letters, digits, spaces, dots, dashes or underscores' }); return; }
            if (store.byName(name)) { send(link, { type: 'register_error', error: 'That name is taken' }); return; }
            const token = newSecret(32);
            const p = store.createPlayer(name, { launcherToken: token });
            conn.player = p;
            log('info', 'new launcher account', { name });
            welcome(link, p, 'register_ok', { token });
            return;
        }
        if (msg.type === 'login') {
            if (!limits.take('signIn', address)) { send(link, { type: 'auth_error', error: 'Too many sign-ins - wait a minute' }); return; }
            const token = text(msg.token, 200);
            // The token is the account: a player who was renamed (here or on the admin page) since that launcher last
            // signed in still gets in, and is told the new name.
            const p = (token && store.byToken(token)) || store.byName(text(msg.username, 64) ?? '');
            if (!p || !p.tokenDigest) { send(link, { type: 'login_unknown', username: text(msg.username, 64) ?? '' }); return; }
            if (!token || !sameDigest(digest(token), p.tokenDigest)) { send(link, { type: 'auth_error', error: 'Sign-in failed - this PC isn\'t signed in to that account' }); return; }
            if (p.blocked) { send(link, { type: 'auth_error', error: 'This account is blocked on this community' }); return; }
            conn.player = p;
            conn.game = msg.machine === 'rvclient-dll';   // the running game's Servers tab, not the launcher
            store.touch(p);
            // A host's launcher gets a fresh host key for the game it starts (host-keys.mjs). Never sent to the game itself.
            link.rvGame = conn.game;   // setHostTools: only launchers get host keys
            welcome(link, p, 'login_ok', p.host && !conn.game && hostKeys ? { hostKey: hostKeys.issue(p.pid) } : {});
            return;
        }
        const me = conn.player;
        if (!me) { send(link, { type: 'error', error: 'Sign in first' }); return; }
        const other = () => store.byNumber(Number(msg.id));
        switch (msg.type) {
            case 'change_username': {
                const name = cleanName(msg.username);
                if (!name) { send(link, { type: 'username_change_error', error: 'Names are 3-20 letters, digits, spaces, dots, dashes or underscores' }); return; }
                const taken = store.byName(name);
                if (taken && taken.pid !== me.pid) { send(link, { type: 'username_change_error', error: 'That name is taken' }); return; }
                store.rename(me, name);
                toAll(me.pid, { type: 'username_changed', username: name });
                return;
            }
            case 'send_friend_request': {
                const r = social.request(me, store.byName(text(msg.username, 64) ?? ''));
                send(link, r.success ? { type: 'friend_request_sent', username: text(msg.username, 64) ?? '' } : { type: 'error', error: r.error });
                return;
            }
            case 'accept_friend_request': {
                const o = other();
                const r = social.accept(me, o);
                send(link, r.success ? { type: 'friend_accepted', id: o.number, username: o.name } : { type: 'error', error: r.error });
                if (r.success) toAll(o.pid, { type: 'friend_accepted', id: me.number, username: me.name });
                return;
            }
            case 'decline_friend_request': { const r = social.decline(me, other()); if (!r.success) send(link, { type: 'error', error: r.error }); return; }
            case 'remove_friend': {
                const o = other();
                const r = social.remove(me, o);
                if (!r.success) { send(link, { type: 'error', error: r.error }); return; }
                send(link, { type: 'friend_removed', id: o.number });
                toAll(o.pid, { type: 'friend_removed', id: me.number });
                return;
            }
            case 'get_friends': case 'get_online_friends': friendSets(me.pid); return;
            case 'get_online_users':
                send(link, { type: 'online_users', users: [...linksOf.keys()].slice(0, 200).map(store.player).filter(Boolean).map(p => entry(p, false)) });
                return;
            case 'get_news':
                send(link, { type: 'news', items: (settings.news ?? []).slice(0, 20).map((n, i) => ({ id: String(n.id ?? i), title: String(n.title ?? ''),
                    message: String(n.message ?? ''), color: String(n.color ?? ''), priority: n.priority ?? 'ESNP_Medium', start: n.start ?? '', updated: 0 })) });
                return;
            case 'get_server_status': send(link, { type: 'server_status', servers: (conn.game ? fleet.gameStatus() : fleet.status()).map(s => ({ ...s, ip: addressFor(address, s.ip) })) }); return;   // the address on this player's network (join-address.mjs)
            case 'get_queue_status': send(link, { type: 'queue_status', waiting: matchmaker.waiting() }); return;
            // The game's Servers tab: which region to play in, preferred and hidden ones. Matchmaking follows it (fleet.pick).
            case 'get_region': send(link, regionInfo(me)); return;
            case 'set_region': {
                const r = text(msg.region, 64) ?? 'auto';
                if (r !== 'auto' && r !== 'preferred' && !fleet.regions().includes(r)) { send(link, { type: 'error', error: 'That server is not available right now' }); return; }
                store.setPrefs(me, { region: r });
                toAll(me.pid, regionInfo(me));
                return;
            }
            case 'set_favorite_order': store.setPrefs(me, { favorites: regionKeys(msg.keys) }); toAll(me.pid, regionInfo(me)); return;
            case 'set_server_hidden': {
                const k = text(msg.key, 64), hidden = new Set(me.prefs?.hidden ?? []);
                if (msg.hidden === true) for (const x of regionKeys([k])) hidden.add(x); else hidden.delete(k);
                if (fleet.regions().every(r => hidden.has(r))) { send(link, { type: 'error', error: 'The last one can\'t be hidden' }); send(link, regionInfo(me)); return; }
                store.setPrefs(me, { hidden: [...hidden].slice(0, 50) });
                toAll(me.pid, regionInfo(me));
                return;
            }
            case 'get_private_servers': send(link, { type: 'private_servers', servers: [] }); return;
            // Its pings, and choices that only matter where several hosts' servers are mixed.
            case 'server_pings': case 'region_pings': case 'set_official_only': case 'set_require_updated': case 'set_max_ping': case 'set_join_in_progress': return;
            // Custom matches: the launcher's page (only offered when this backend answers).
            case 'get_custom': if (custom) send(link, customView(me)); else send(link, { type: 'error', error: 'Unavailable' }); return;
            case 'custom_create': {
                if (!custom) { send(link, { type: 'error', error: 'Unavailable' }); return; }
                if (!limits.take('matchmaking', me.pid)) { send(link, { type: 'custom_error', error: 'Slow down' }); return; }
                const code = text(msg.code, 16) ? cleanCode(msg.code) : custom.newCode();
                const r = custom.create({ code, mode: text(msg.mode, 64) ?? '', owner: me.pid, host: me.name, asked: { bots: msg.bots, maxPlayers: msg.maxPlayers, countdown: msg.countdown, launchWhenFull: msg.launchWhenFull } });
                send(link, r.error ? { type: 'custom_error', error: r.error } : { type: 'custom_created', code: r.match.code, mode: r.match.mode });
                toAll(me.pid, customView(me));
                return;
            }
            // No message ends a match: only the admin page does (POST /custom-matches/end).
            case 'get_party': return;   // parties live in the game
            default:
                send(link, { type: 'error', error: 'Unavailable' });
        }
    }

    // Console access changed on the admin page: the player's launcher hears at once and tells the running game, which turns
    // its console on or off without a restart (a new key on, "" off). One key for all their launchers.
    function setHostTools(pid, on) {
        const launchers = [...(linksOf.get(pid) ?? [])].filter(l => !l.rvGame);
        if (!launchers.length) return 0;
        const hostKey = on && hostKeys ? hostKeys.issue(pid) : '';
        for (const l of launchers) send(l, { type: 'host_tools', hostKey });
        return launchers.length;
    }
    return { attach, setHostTools, online: pid => linksOf.has(pid), kick(pid, reason) { for (const l of linksOf.get(pid) ?? []) { send(l, { type: 'force_disconnect', reason }); l.close(); } } };
}
