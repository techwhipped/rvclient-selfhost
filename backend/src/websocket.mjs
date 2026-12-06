// A WebSocket server endpoint (RFC 6455, text frames only) with no dependencies. Frames from clients must be masked;
// oversized frames or messages close the connection.
import { createHash } from 'node:crypto';

const GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11';

// Completes the upgrade on `socket` and returns a Link, or null when the request isn't a valid WebSocket upgrade.
export function acceptUpgrade(req, socket, head, { maxMessage = 128 * 1024, idleMs = 120_000 } = {}) {
    const key = req.headers['sec-websocket-key'];
    if (String(req.headers.upgrade || '').toLowerCase() !== 'websocket' || typeof key !== 'string' || key.length > 64) {
        socket.end('HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n');
        return null;
    }
    const accept = createHash('sha1').update(key + GUID).digest('base64');
    socket.write(`HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ${accept}\r\n\r\n`);
    socket.setNoDelay(true);
    return makeLink(socket, head, maxMessage, idleMs);
}

function encode(opcode, payload) {
    const data = Buffer.isBuffer(payload) ? payload : Buffer.from(String(payload), 'utf8');
    let header;
    if (data.length < 126) header = Buffer.from([0x80 | opcode, data.length]);
    else if (data.length < 65536) { header = Buffer.alloc(4); header[0] = 0x80 | opcode; header[1] = 126; header.writeUInt16BE(data.length, 2); }
    else { header = Buffer.alloc(10); header[0] = 0x80 | opcode; header[1] = 127; header.writeBigUInt64BE(BigInt(data.length), 2); }
    return Buffer.concat([header, data]);
}

function makeLink(socket, head, maxMessage, idleMs) {
    const onText = new Set(), onClose = new Set();
    let buffer = head?.length ? Buffer.from(head) : Buffer.alloc(0);
    let pieces = [], piecesSize = 0, pieceOp = 0, open = true;
    let idle = setTimeout(() => shut(), idleMs);
    const keepAlive = setInterval(() => { if (open) socket.write(encode(0x9, Buffer.alloc(0))); }, 30_000);

    function shut() {
        if (!open) return;
        open = false;
        clearTimeout(idle); clearInterval(keepAlive);
        try { socket.write(encode(0x8, Buffer.alloc(0))); } catch { /* gone */ }
        socket.destroy();
        for (const fn of onClose) { try { fn(); } catch { /* listener */ } }
    }
    function deliver(textValue) { for (const fn of onText) { try { fn(textValue); } catch { /* listener */ } } }
    function pump() {
        while (open && buffer.length >= 2) {
            const fin = (buffer[0] & 0x80) !== 0, op = buffer[0] & 0x0f, masked = (buffer[1] & 0x80) !== 0;
            let len = buffer[1] & 0x7f, at = 2;
            if (!masked) { shut(); return; }
            if (len === 126) { if (buffer.length < 4) return; len = buffer.readUInt16BE(2); at = 4; }
            else if (len === 127) { if (buffer.length < 10) return; const big = buffer.readBigUInt64BE(2); if (big > BigInt(maxMessage)) { shut(); return; } len = Number(big); at = 10; }
            if (len > maxMessage) { shut(); return; }
            if (buffer.length < at + 4 + len) return;
            const mask = buffer.subarray(at, at + 4);
            const data = Buffer.alloc(len);
            for (let i = 0; i < len; i++) data[i] = buffer[at + 4 + i] ^ mask[i & 3];
            buffer = buffer.subarray(at + 4 + len);
            clearTimeout(idle); idle = setTimeout(() => shut(), idleMs);
            if (op === 0x8) { shut(); return; }
            if (op === 0x9) { socket.write(encode(0xA, data)); continue; }
            if (op === 0xA) continue;
            if (op === 0x0) {
                piecesSize += len;
                if (piecesSize > maxMessage) { shut(); return; }
                pieces.push(data);
                if (fin) { const all = Buffer.concat(pieces); pieces = []; piecesSize = 0; if (pieceOp === 0x1) deliver(all.toString('utf8')); }
                continue;
            }
            if (!fin) { pieceOp = op; pieces = [data]; piecesSize = len; continue; }
            if (op === 0x1) deliver(data.toString('utf8'));
        }
    }
    socket.on('data', chunk => {
        buffer = Buffer.concat([buffer, chunk]);
        if (buffer.length > maxMessage + 16) { /* a frame can't be larger than the cap; pump decides */ }
        pump();
    });
    socket.on('close', shut);
    socket.on('error', shut);
    if (buffer.length) setImmediate(pump);

    return {
        get open() { return open; },
        send(textValue) { if (open) socket.write(encode(0x1, textValue)); },
        onText(fn) { onText.add(fn); },
        onClose(fn) { onClose.add(fn); },
        close: shut,
    };
}
