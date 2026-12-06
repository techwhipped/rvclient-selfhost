// Plays a game server (Server.dll) against the game-server API: plain-http JSON POSTs that always carry
// ip, port and secret. Server.dll reads replies by exact field spelling, so the kit checks spelling too.
export function gameServer(base, { ip, port, secret }) {
    base = base.replace(/\/+$/, '');
    async function post(route, body = {}, override = {}) {
        let res;
        try {
            res = await fetch(base + route, { method: 'POST', headers: { 'content-type': 'application/json' },
                body: JSON.stringify({ ip, port, ...(secret ? { secret } : {}), ...body, ...override }) });
        } catch (e) { throw new Error(`POST ${route}: can't reach the game-server API at ${base} (${e.cause?.code || e.message})`); }
        const text = await res.text();
        let json = null;
        try { json = JSON.parse(text); } catch { /* not JSON */ }
        return { status: res.status, body: json, text };
    }
    // What a lobby that's open for players reports (the fields Server.dll sends every few seconds).
    const lobby = (extra = {}) => ({ players: 0, gameMode: 1, mode: 'Solos', joinable: true, flow: 1, launchIn: 120,
        instance: 'conformance-01', slots: 40, maxPlayers: 40, joinsOpen: false, matchId: '', ...extra });
    return { post, heartbeat: (extra = {}, override = {}) => post('/dedicatedserver/heartbeat', lobby(extra), override), lobby };
}
