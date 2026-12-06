// Plays the launcher against the launcher service: JSON objects with a "type" field over WebSocket, protocol 2.
import { connectWs } from './ws.mjs';

export async function launcherClient(url) {
    const conn = await connectWs(url);
    const parsed = [];
    conn.onMessage(text => { try { parsed.push(JSON.parse(text)); } catch { parsed.push({ type: '(not JSON)', raw: text }); } });
    for (const t of conn.messages.splice(0)) { try { parsed.push(JSON.parse(t)); } catch { parsed.push({ type: '(not JSON)', raw: t }); } }
    const api = {
        conn, messages: parsed,
        send(msg) { conn.send(JSON.stringify(msg)); },
        async next(type, pred = () => true, timeoutMs = 6000) {
            const take = () => { const i = parsed.findIndex(m => m && m.type === type && pred(m)); return i >= 0 ? parsed.splice(i, 1)[0] : undefined; };
            const now = take();
            if (now) return now;
            return new Promise((resolve, reject) => {
                const timer = setTimeout(() => { off(); reject(new Error(`waited ${timeoutMs} ms for launcher message "${type}"; got: ${JSON.stringify(parsed.map(m => m.type).slice(-10))}`)); }, timeoutMs);
                const off = conn.onMessage(() => setImmediate(() => { const m = take(); if (m) { clearTimeout(timer); off(); resolve(m); } }));
            });
        },
        // Sends msg and waits for the first of `types` (e.g. ['register_ok','register_error']).
        async ask(msg, types, timeoutMs = 6000) {
            api.send(msg);
            return Promise.any(types.map(t => api.next(t, () => true, timeoutMs))).catch(() => {
                throw new Error(`sent ${msg.type} and waited ${timeoutMs} ms for ${types.join(' / ')}; got: ${JSON.stringify(parsed.map(m => m.type).slice(-10))}`);
            });
        },
        close() { conn.close(); },
    };
    return api;
}
