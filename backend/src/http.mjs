// HTTP helpers: bounded JSON bodies, compact JSON replies, the caller's address and the public base URL.

export const MAX_BODY = 256 * 1024;

export function readBody(req, max = MAX_BODY) {
    return new Promise((resolve, reject) => {
        let size = 0;
        const chunks = [];
        req.on('data', c => {
            size += c.length;
            if (size > max) { reject(Object.assign(new Error('body too large'), { status: 413 })); req.destroy(); return; }
            chunks.push(c);
        });
        req.on('end', () => resolve(Buffer.concat(chunks)));
        req.on('error', reject);
    });
}

export async function readJson(req, max = MAX_BODY) {
    const raw = await readBody(req, max);
    if (!raw.length) return {};
    try {
        const v = JSON.parse(raw.toString('utf8'));
        return v && typeof v === 'object' && !Array.isArray(v) ? v : {};
    } catch { throw Object.assign(new Error('invalid JSON'), { status: 400 }); }
}

// Compact JSON on purpose: game servers search the raw text for "success":true (no spaces).
export function sendJson(res, status, value) {
    const body = JSON.stringify(value);
    res.writeHead(status, { 'content-type': 'application/json; charset=utf-8', 'content-length': Buffer.byteLength(body), 'cache-control': 'no-store' });
    res.end(body);
}
export const ok = (extra = {}) => ({ success: true, error: '', ...extra });
export const fail = error => ({ success: false, error });

export function callerAddress(req, trustProxy) {
    if (trustProxy) {
        const fwd = String(req.headers['x-forwarded-for'] || '').split(',')[0].trim();
        if (fwd) return fwd;
    }
    return (req.socket.remoteAddress || '').replace(/^::ffff:/, '');
}

// The base URL the caller reached us on (what the game must use for every later call).
export function baseUrl(req, { publicGameUrl, trustProxy }) {
    if (publicGameUrl) return publicGameUrl.replace(/\/+$/, '');
    const proto = trustProxy && req.headers['x-forwarded-proto'] === 'https' ? 'https' : 'http';
    const host = String(req.headers.host || '127.0.0.1').replace(/[^A-Za-z0-9.:\-[\]]/g, '');
    return `${proto}://${host}`;
}
