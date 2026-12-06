// A small WebSocket client (RFC 6455) with no dependencies. Node's built-in WebSocket can't send request headers,
// and the game sends `Authorization: Token ...` on its Socket.IO upgrade, so the kit speaks the protocol itself.
import http from 'node:http';
import https from 'node:https';
import { randomBytes } from 'node:crypto';

export function connectWs(url, { headers = {}, timeoutMs = 8000 } = {}) {
    const u = new URL(url);
    const secure = u.protocol === 'wss:';
    const lib = secure ? https : http;
    const key = randomBytes(16).toString('base64');
    return new Promise((resolve, reject) => {
        const req = lib.request({
            host: u.hostname, port: u.port || (secure ? 443 : 80), path: u.pathname + u.search, method: 'GET',
            headers: { Connection: 'Upgrade', Upgrade: 'websocket', 'Sec-WebSocket-Version': '13', 'Sec-WebSocket-Key': key, ...headers },
        });
        const timer = setTimeout(() => { req.destroy(); reject(new Error(`no WebSocket upgrade from ${url} within ${timeoutMs} ms`)); }, timeoutMs);
        req.on('error', e => { clearTimeout(timer); reject(new Error(`can't connect to ${url}: ${e.message}`)); });
        req.on('response', res => { clearTimeout(timer); reject(new Error(`${url} answered HTTP ${res.statusCode} instead of switching to WebSocket (101)`)); });
        req.on('upgrade', (res, socket, head) => {
            clearTimeout(timer);
            resolve(wrap(socket, head));
        });
        req.end();
    });
}

function wrap(socket, head) {
    const listeners = new Set();
    const messages = [];
    let buf = head && head.length ? Buffer.from(head) : Buffer.alloc(0);
    let fragments = [], fragOpcode = 0, closed = false;
    const closeWaiters = [];

    function frame(opcode, payload) {
        const data = Buffer.isBuffer(payload) ? payload : Buffer.from(String(payload), 'utf8');
        const mask = randomBytes(4);
        let header;
        if (data.length < 126) header = Buffer.from([0x80 | opcode, 0x80 | data.length]);
        else if (data.length < 65536) { header = Buffer.alloc(4); header[0] = 0x80 | opcode; header[1] = 0x80 | 126; header.writeUInt16BE(data.length, 2); }
        else { header = Buffer.alloc(10); header[0] = 0x80 | opcode; header[1] = 0x80 | 127; header.writeBigUInt64BE(BigInt(data.length), 2); }
        const masked = Buffer.alloc(data.length);
        for (let i = 0; i < data.length; i++) masked[i] = data[i] ^ mask[i & 3];
        return Buffer.concat([header, mask, masked]);
    }
    function deliver(text) {
        messages.push(text);
        for (const fn of listeners) { try { fn(text); } catch { /* a listener's problem */ } }
    }
    function parse() {
        for (;;) {
            if (buf.length < 2) return;
            const fin = (buf[0] & 0x80) !== 0, opcode = buf[0] & 0x0f;
            const masked = (buf[1] & 0x80) !== 0;
            let len = buf[1] & 0x7f, off = 2;
            if (len === 126) { if (buf.length < 4) return; len = buf.readUInt16BE(2); off = 4; }
            else if (len === 127) { if (buf.length < 10) return; len = Number(buf.readBigUInt64BE(2)); off = 10; }
            const maskKey = masked ? buf.subarray(off, off + 4) : null;
            if (masked) off += 4;
            if (buf.length < off + len) return;
            let payload = Buffer.from(buf.subarray(off, off + len));
            if (maskKey) for (let i = 0; i < payload.length; i++) payload[i] ^= maskKey[i & 3];
            buf = buf.subarray(off + len);
            if (opcode === 0x9) { socket.write(frame(0xA, payload)); continue; }
            if (opcode === 0xA) continue;
            if (opcode === 0x8) { finish(); continue; }
            if (opcode === 0x0) { fragments.push(payload); if (fin) { const all = Buffer.concat(fragments); fragments = []; if (fragOpcode === 0x1) deliver(all.toString('utf8')); } continue; }
            if (!fin) { fragOpcode = opcode; fragments = [payload]; continue; }
            if (opcode === 0x1) deliver(payload.toString('utf8'));
        }
    }
    function finish() {
        if (closed) return;
        closed = true;
        try { socket.end(); } catch { /* gone */ }
        for (const w of closeWaiters.splice(0)) w();
    }
    socket.on('data', d => { buf = Buffer.concat([buf, d]); parse(); });
    socket.on('close', finish);
    socket.on('error', finish);
    if (buf.length) setImmediate(parse);

    return {
        messages,
        get closed() { return closed; },
        send(text) { if (!closed) socket.write(frame(0x1, text)); },
        onMessage(fn) { listeners.add(fn); return () => listeners.delete(fn); },
        closedPromise() { return closed ? Promise.resolve() : new Promise(r => closeWaiters.push(r)); },
        close() { if (!closed) { try { socket.write(frame(0x8, Buffer.alloc(0))); } catch { /* gone */ } } finish(); },
    };
}

// Waits until a message matching `test` is in `messages` (already received or arriving later), removes and returns it.
export async function waitMessage(conn, test, { timeoutMs = 5000, what = 'a message' } = {}) {
    const take = () => { const i = conn.messages.findIndex(test); return i >= 0 ? conn.messages.splice(i, 1)[0] : undefined; };
    const now = take();
    if (now !== undefined) return now;
    return new Promise((resolve, reject) => {
        const timer = setTimeout(() => { off(); reject(new Error(`waited ${timeoutMs} ms for ${what}; got instead: ${JSON.stringify(conn.messages.slice(-6)).slice(0, 600)}`)); }, timeoutMs);
        const off = conn.onMessage(() => { const m = take(); if (m !== undefined) { clearTimeout(timer); off(); resolve(m); } });
    });
}
