// Rate limits: N actions per window, per key (an account, an address, or both). Fixed windows, memory only.
export function makeLimiter(rules) {
    const buckets = new Map();   // `${rule}|${key}` -> { start, count }
    const sweep = setInterval(() => {
        const now = Date.now();
        for (const [k, b] of buckets) if (now - b.start > (rules[k.split('|')[0]]?.windowMs ?? 0)) buckets.delete(k);
    }, 60_000);
    sweep.unref?.();
    return {
        // true = allowed (and counted); false = over the limit.
        take(rule, key) {
            const r = rules[rule];
            if (!r) return true;
            const id = `${rule}|${key}`, now = Date.now();
            let b = buckets.get(id);
            if (!b || now - b.start > r.windowMs) buckets.set(id, b = { start: now, count: 0 });
            if (b.count >= r.max) return false;
            b.count++;
            return true;
        },
        stop() { clearInterval(sweep); },
    };
}

export const DEFAULT_LIMITS = {
    register: { max: 5, windowMs: 3600_000 },        // new launcher accounts per address per hour
    signIn: { max: 30, windowMs: 60_000 },           // sign-ins per address per minute
    gameRequest: { max: 600, windowMs: 60_000 },     // game API calls per session per minute
    friendRequest: { max: 20, windowMs: 600_000 },   // friend requests per player per 10 min
    partyAction: { max: 120, windowMs: 60_000 },     // party events per player per minute
    message: { max: 60, windowMs: 60_000 },          // chat messages per player per minute
    matchmaking: { max: 30, windowMs: 60_000 },      // matchmaking starts per player per minute
    launcherMessage: { max: 300, windowMs: 60_000 }, // launcher messages per connection per minute
    serverCall: { max: 1200, windowMs: 60_000 },     // game-server calls per server per minute
};
