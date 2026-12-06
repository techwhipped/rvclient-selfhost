// The game's live channel: Socket.IO v2 / Engine.IO v3 over WebSocket. Payloads travel as JSON *inside a string*.
// Each player can have several links (reconnects); a push goes to every link that joined the namespace.
import { acceptUpgrade } from './websocket.mjs';
import { newSecret } from './util.mjs';

export const NAMESPACES = new Set(['/party', '/friends', '/matchmaking', '/messages', '/dedicated-server']);

export function makeRealtime({ log }) {
    const links = new Map();   // pid -> Set of { link, joined:Set }
    const handlers = { join: () => {}, event: async () => ({ success: false, error: 'Unimplemented event' }) };

    function attach(req, socket, head, pid) {
        const link = acceptUpgrade(req, socket, head, { maxMessage: 64 * 1024, idleMs: 90_000 });
        if (!link) return;
        const conn = { link, joined: new Set() };
        if (!links.has(pid)) links.set(pid, new Set());
        links.get(pid).add(conn);
        link.onClose(() => { links.get(pid)?.delete(conn); if (!links.get(pid)?.size) links.delete(pid); });
        link.send('0' + JSON.stringify({ sid: newSecret(12), upgrades: [], pingInterval: 25000, pingTimeout: 60000 }));
        link.send('40');
        link.onText(frame => onFrame(pid, conn, frame).catch(e => log('warn', 'socket frame failed', { error: e.message })));
    }

    async function onFrame(pid, conn, frame) {
        if (frame === '2') { conn.link.send('3'); return; }
        if (frame.startsWith('40')) {
            const ns = frame.slice(2).replace(/,$/, '') || '/';
            if (ns !== '/' && !NAMESPACES.has(ns)) { conn.link.send(`44${ns},"Invalid namespace"`); return; }
            conn.joined.add(ns);
            conn.link.send(ns === '/' ? '40' : `40${ns}`);
            await handlers.join(pid, ns);
            return;
        }
        if (frame.startsWith('41')) { conn.joined.delete(frame.slice(2).replace(/,$/, '')); return; }
        if (!frame.startsWith('42')) return;
        // 42/ns,<ackId>["event","<json string>"]
        let rest = frame.slice(2), ns = '/';
        if (rest.startsWith('/')) { const c = rest.indexOf(','); if (c < 0) return; ns = rest.slice(0, c); rest = rest.slice(c + 1); }
        if (!conn.joined.has(ns)) return;
        const m = /^(\d{0,9})(\[[\s\S]*\])$/.exec(rest);
        if (!m) return;
        let arr;
        try { arr = JSON.parse(m[2]); } catch { return; }
        if (!Array.isArray(arr) || typeof arr[0] !== 'string' || arr[0].length > 64) return;
        let data = arr[1];
        if (typeof data === 'string') { try { data = JSON.parse(data); } catch { data = {}; } }
        if (!data || typeof data !== 'object' || Array.isArray(data)) data = {};
        const result = await handlers.event(pid, ns, arr[0], data);
        if (m[1] !== '') conn.link.send(`43${ns},${m[1]}${JSON.stringify([JSON.stringify(result.reply ?? result)])}`);
        if (typeof result.after === 'function') result.after();
    }

    function push(pid, ns, event, data) {
        const frame = `42${ns},${JSON.stringify([event, JSON.stringify(data)])}`;
        for (const conn of links.get(pid) ?? []) if (conn.joined.has(ns)) conn.link.send(frame);
    }

    return {
        attach, push,
        online: pid => links.has(pid),
        listening: (pid, ns) => [...(links.get(pid) ?? [])].some(c => c.joined.has(ns)),
        onJoin(fn) { handlers.join = fn; },
        onEvent(fn) { handlers.event = fn; },
        dropPlayer(pid) { for (const c of links.get(pid) ?? []) c.link.close(); },
    };
}
