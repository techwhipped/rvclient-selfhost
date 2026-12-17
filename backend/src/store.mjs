// Persistent data: players, friendships, friend requests, blocks, player data and match results.
// Kept in memory and written to one JSON file (atomically: write a temp file, then rename), at most once a second.
import { readFileSync, writeFileSync, renameSync, existsSync, mkdirSync } from 'node:fs';
import { dirname } from 'node:path';
import { digest, newId, nameKey, isoNow } from './util.mjs';

const MAX_RESULTS = 500;

export function openStore(file, { log = () => {} } = {}) {
    const db = { nextNumber: 1000, players: {}, friends: [], requests: [], blocks: [], playerDocs: {}, results: [] };
    if (file && existsSync(file)) Object.assign(db, JSON.parse(readFileSync(file, 'utf8')));

    // Indexes rebuilt on load: by number, by name, by launcher token digest.
    const byNumber = new Map(), byName = new Map(), byToken = new Map();
    const friendSet = new Set(db.friends.map(([a, b]) => pairKey(a, b)));
    function index(p) {
        byNumber.set(p.number, p);
        byName.set(nameKey(p.name), p);
        if (p.tokenDigest) byToken.set(p.tokenDigest, p);
    }
    for (const p of Object.values(db.players)) index(p);

    let timer = null;
    function persist() {
        if (!file || timer) return;
        timer = setTimeout(() => {
            timer = null;
            try {
                mkdirSync(dirname(file), { recursive: true });
                writeFileSync(file + '.tmp', JSON.stringify(db));
                renameSync(file + '.tmp', file);
            } catch (e) { log('error', 'could not save data', { error: e.message }); }
        }, 1000);
        timer.unref?.();
    }
    function flush() {
        if (!file) return;
        clearTimeout(timer); timer = null;
        mkdirSync(dirname(file), { recursive: true });
        writeFileSync(file + '.tmp', JSON.stringify(db));
        renameSync(file + '.tmp', file);
    }

    return {
        flush,
        // ---- players ----
        player: pid => db.players[pid] ?? null,
        byNumber: n => byNumber.get(Number(n)) ?? null,
        byName: name => byName.get(nameKey(name)) ?? null,
        byToken: token => byToken.get(digest(token)) ?? null,
        allPlayers: () => Object.values(db.players),
        createPlayer(name, { launcherToken = null, guestProof = null } = {}) {
            const p = { pid: newId('pl'), number: db.nextNumber++, name, createdAt: isoNow(), lastSeen: isoNow(), blocked: false,
                tokenDigest: launcherToken ? digest(launcherToken) : null, guestProofDigest: guestProof ? digest(guestProof) : null };
            db.players[p.pid] = p;
            index(p);
            persist();
            return p;
        },
        rename(p, name) {
            byName.delete(nameKey(p.name));
            p.name = name;
            byName.set(nameKey(name), p);
            persist();
        },
        setToken(p, token) {
            if (p.tokenDigest) byToken.delete(p.tokenDigest);
            p.tokenDigest = digest(token);
            byToken.set(p.tokenDigest, p);
            persist();
        },
        setPrefs(p, prefs) { p.prefs = { ...p.prefs, ...prefs }; persist(); },
        touch(p) { p.lastSeen = isoNow(); persist(); },
        setBlocked(p, blocked) { p.blocked = !!blocked; persist(); },
        // Host tools (host-keys.mjs): the debug console and admin commands in game.
        setHost(p, on) { if (on) p.host = true; else delete p.host; persist(); },
        // ---- friends ----
        areFriends: (a, b) => friendSet.has(pairKey(a, b)),
        friendsOf: pid => db.friends.filter(([a, b]) => a === pid || b === pid).map(([a, b]) => (a === pid ? b : a)),
        befriend(a, b) {
            if (friendSet.has(pairKey(a, b))) return;
            friendSet.add(pairKey(a, b)); db.friends.push([a, b]);
            db.requests = db.requests.filter(r => !((r.from === a && r.to === b) || (r.from === b && r.to === a)));
            persist();
        },
        unfriend(a, b) {
            friendSet.delete(pairKey(a, b));
            db.friends = db.friends.filter(([x, y]) => pairKey(x, y) !== pairKey(a, b));
            persist();
        },
        addRequest(from, to) {
            if (db.requests.some(r => r.from === from && r.to === to)) return false;
            db.requests.push({ from, to, at: isoNow() }); persist(); return true;
        },
        dropRequest(from, to) { db.requests = db.requests.filter(r => !(r.from === from && r.to === to)); persist(); },
        hasRequest: (from, to) => db.requests.some(r => r.from === from && r.to === to),
        requestsTo: pid => db.requests.filter(r => r.to === pid).map(r => r.from),
        requestsFrom: pid => db.requests.filter(r => r.from === pid).map(r => r.to),
        countRequestsFrom: pid => db.requests.filter(r => r.from === pid).length,
        // ---- blocks ----
        blocksOf: pid => db.blocks.filter(([a]) => a === pid).map(([, b]) => b),
        block(a, b) { if (!db.blocks.some(([x, y]) => x === a && y === b)) { db.blocks.push([a, b]); persist(); } },
        unblock(a, b) { db.blocks = db.blocks.filter(([x, y]) => !(x === a && y === b)); persist(); },
        // ---- player documents (playerdata) ----
        doc: (pid, type, id) => db.playerDocs[pid]?.[`${type}\u0000${id}`] ?? null,
        docTypes: pid => [...new Set(Object.keys(db.playerDocs[pid] ?? {}).map(k => k.split('\u0000')[0]))],
        putDoc(pid, type, id, data, nested) {
            const docs = (db.playerDocs[pid] ??= {});
            const key = `${type}\u0000${id}`;
            if (!(key in docs) && Object.keys(docs).length >= 64) return false;   // a player keeps at most 64 documents
            docs[key] = { data, nested: !!nested, at: isoNow() };
            persist();
            return true;
        },
        // ---- match results ----
        addResult(r) { db.results.push(r); if (db.results.length > MAX_RESULTS) db.results.splice(0, db.results.length - MAX_RESULTS); persist(); },
        results: () => db.results,
    };
}

const pairKey = (a, b) => (a < b ? `${a}|${b}` : `${b}|${a}`);
