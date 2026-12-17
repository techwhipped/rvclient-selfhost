// Host keys: the in-game debug console and admin / debug commands are for the community's hosts only.
//
// The host marks their own account on the admin page (Players > Host tools) - the admin page only opens on the machine
// that runs the backend. When a marked account signs in with the Self-Host launcher it gets a fresh random key; the
// launcher hands it to the game, the game sends it to the game server over its own connection, and the game server asks
// this backend (POST /dedicatedserver/verify-host) whether it is a host's key. Only then does that one connection get the
// debug commands; everyone else's are dropped. The key is never shown to other players, lives only in this process
// (a backend restart = sign in again), is stored as a hash, and expires.

import { createHash, randomBytes } from 'node:crypto';

const digest = k => createHash('sha256').update(String(k)).digest('hex');

export function makeHostKeys({ ttlMs = 24 * 3600_000, now = () => Date.now() } = {}) {
    const keys = new Map();   // digest(key) -> { pid, exp }
    const drop = test => { for (const [d, v] of keys) if (test(v)) keys.delete(d); };
    return {
        /** A new key for this player; their older keys stop working. */
        issue(pid) {
            drop(v => v.pid === pid || v.exp < now());
            const key = randomBytes(24).toString('base64url');
            keys.set(digest(key), { pid, exp: now() + ttlMs });
            return key;
        },
        /** The player a key belongs to, or null (unknown, expired, malformed). */
        check(key) {
            if (typeof key !== 'string' || !/^[A-Za-z0-9_-]{20,100}$/.test(key)) return null;
            const v = keys.get(digest(key));
            if (!v || v.exp < now()) return null;
            return v.pid;
        },
        /** Host tools taken away: every key of that player stops working at once. */
        revoke(pid) { drop(v => v.pid === pid); },
        size: () => keys.size,
    };
}
