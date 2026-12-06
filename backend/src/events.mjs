// Recent activity for the admin panel: servers coming and going, matches, box commands, refused calls, admin actions.
// Memory only (the last few hundred); levels: info, warn, error.
export function makeEvents({ max = 300 } = {}) {
    const list = [];
    let seq = 0;
    const lastOf = new Map();   // dedupe key -> time (noisy repeats, e.g. a server with a wrong secret every few seconds)
    return {
        add(level, kind, text, { dedupe = null, everyMs = 600_000, ...extra } = {}) {
            if (dedupe) {
                const t = lastOf.get(dedupe) ?? 0;
                if (Date.now() - t < everyMs) return;
                lastOf.set(dedupe, Date.now());
                if (lastOf.size > 2000) lastOf.clear();
            }
            list.unshift({ id: ++seq, at: Date.now(), level, kind, text: String(text).slice(0, 300), ...extra });
            if (list.length > max) list.length = max;
        },
        list({ limit = 100, level = null, since = 0 } = {}) {
            return list.filter(e => (!level || (Array.isArray(level) ? level.includes(e.level) : e.level === level)) && e.at >= since).slice(0, limit);
        },
        counts(sinceMs) {
            const from = Date.now() - sinceMs, c = { info: 0, warn: 0, error: 0 };
            for (const e of list) { if (e.at < from) break; c[e.level] = (c[e.level] ?? 0) + 1; }
            return c;
        },
    };
}
