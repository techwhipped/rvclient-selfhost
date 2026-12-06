// Plays the game (with Client.dll) against the game API: HTTP routes and Socket.IO (Engine.IO v3 over WebSocket).
import { connectWs, waitMessage } from './ws.mjs';
import { randomBytes } from 'node:crypto';

export const uniqueName = prefix => `${prefix}${randomBytes(3).toString('hex')}`;

export function gameApi(base) {
    base = base.replace(/\/+$/, '');
    async function request(route, body = {}, token, { method = 'POST', slash = true } = {}) {
        // The game sends routes with a trailing slash; the kit does the same so your backend is tested the way it's used.
        const path = slash && method === 'POST' && !route.endsWith('/') ? route + '/' : route;
        let res;
        try {
            res = await fetch(base + path, { method, headers: { 'content-type': 'application/json',
                ...(token ? { authorization: `Token ${token}` } : {}) }, ...(method === 'GET' ? {} : { body: JSON.stringify(body) }) });
        } catch (e) { throw new Error(`${method} ${path}: can't reach the game API at ${base} (${e.cause?.code || e.message})`); }
        const text = await res.text();
        let json = null;
        try { json = JSON.parse(text); } catch { /* not JSON */ }
        return { status: res.status, body: json, text, headers: res.headers };
    }
    async function guest(name = uniqueName('rvc')) {
        const r = await request('/accounts/authenticate-guest', { guest_name: name, guest_id: 'conformance-' + name });
        if (r.status !== 200 || !r.body?.success || !r.body.token)
            throw new Error(`/accounts/authenticate-guest for "${name}" must answer 200 {success:true, token, cozmo_id}; got ${r.status} ${r.text.slice(0, 300)}`);
        return r.body;
    }
    return { base, request, guest };
}

// Socket.IO v2 / Engine.IO v3 client, the way the game talks: payloads are JSON *inside a string*.
export async function gameSocket(base, token) {
    const url = base.replace(/^http/, 'ws').replace(/\/+$/, '') + '/socket.io/?EIO=3&transport=websocket';
    const conn = await connectWs(url, { headers: token ? { authorization: `Token ${token}` } : {} });
    const open = await waitMessage(conn, m => m.startsWith('0'), { what: 'the Engine.IO open packet ("0{...}")' });
    let info;
    try { info = JSON.parse(open.slice(1)); } catch { throw new Error(`the open packet must be "0" + JSON; got ${open.slice(0, 200)}`); }
    let seq = 0;
    const api = {
        conn, info,
        async join(ns) {
            conn.send(`40${ns}`);
            await waitMessage(conn, m => m === `40${ns}` || m.startsWith(`40${ns},`), { what: `the namespace connect answer "40${ns}"` });
        },
        async emit(ns, event, payload = {}) {
            const id = ++seq;
            conn.send(`42${ns},${id}${JSON.stringify([event, JSON.stringify(payload)])}`);
            const ack = await waitMessage(conn, m => m.startsWith(`43${ns},${id}[`), { what: `the ack "43${ns},${id}[...]" for ${event}` });
            const arr = JSON.parse(ack.slice(ack.indexOf('[')));
            return typeof arr[0] === 'string' ? JSON.parse(arr[0]) : arr[0];
        },
        // A push "42<ns>,["event","<json string>"]" (optionally matching `pred` on its parsed data).
        async next(ns, event, pred = () => true, timeoutMs = 6000) {
            const prefix = `42${ns},["${event}"`;
            const raw = await waitMessage(conn, m => {
                if (!m.startsWith(prefix)) return false;
                try { return pred(decode(m)); } catch { return false; }
            }, { timeoutMs, what: `the push ${event} on ${ns}` });
            return decode(raw);
        },
        async ping() { conn.send('2'); await waitMessage(conn, m => m === '3' || m.startsWith('3'), { what: 'pong "3" after ping "2"' }); },
        close() { conn.close(); },
    };
    return api;
}

function decode(frame) {
    const arr = JSON.parse(frame.slice(frame.indexOf('[')));
    const data = arr[1];
    return typeof data === 'string' ? JSON.parse(data) : data;
}
