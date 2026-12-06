// Small shared helpers: ids, secrets, hashing, validation, logging.
import { randomBytes, createHash, timingSafeEqual } from 'node:crypto';

export const newSecret = (bytes = 32) => randomBytes(bytes).toString('base64url');
export const newId = (prefix, bytes = 9) => `${prefix}_${randomBytes(bytes).toString('hex')}`;
export const digest = text => createHash('sha256').update(String(text)).digest('hex');

// Constant-time comparison of two hex digests.
export function sameDigest(a, b) {
    if (typeof a !== 'string' || typeof b !== 'string' || a.length !== b.length) return false;
    return timingSafeEqual(Buffer.from(a, 'hex'), Buffer.from(b, 'hex'));
}

export const isPlainObject = v => v !== null && typeof v === 'object' && !Array.isArray(v);
export const text = (v, max = 256) => (typeof v === 'string' && v.length <= max ? v : null);

// Display names: 3-20 characters, letters, digits, space, dot, dash, underscore; no leading/trailing space.
export function cleanName(raw) {
    if (typeof raw !== 'string') return null;
    const name = raw.normalize('NFKC').trim();
    if (name.length < 3 || name.length > 20) return null;
    if (!/^[\p{L}\p{N} ._-]+$/u.test(name)) return null;
    return name;
}
export const nameKey = name => name.normalize('NFKC').trim().toLowerCase();

export const isoNow = () => new Date().toISOString();

export function makeLogger(quiet = false) {
    return (level, msg, extra) => {
        if (quiet && level !== 'error') return;
        const line = `${isoNow()} ${level.toUpperCase().padEnd(5)} ${msg}${extra ? ' ' + JSON.stringify(extra) : ''}`;
        (level === 'error' ? console.error : console.log)(line);
    };
}
