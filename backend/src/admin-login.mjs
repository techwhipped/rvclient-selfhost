// The admin page's own sign-in: a username and password the host picks the first time they open the page, instead of
// pasting the long adminKey (owner 12-06). The adminKey still works (manage.mjs, and as a fallback on the page).
//
// <data>/admin-login.json holds the username, a salted scrypt hash of the password and the digests of signed-in
// sessions - never the password or a session token itself. Forgot the password: `node backend/manage.mjs admin
// reset-login` (needs the adminKey) removes the account, and the page asks to create one again.
import { existsSync, readFileSync, writeFileSync, renameSync, rmSync } from 'node:fs';
import { join } from 'node:path';
import { randomBytes, scryptSync, timingSafeEqual, createHash } from 'node:crypto';

const SESSION_MS = 7 * 24 * 3600_000;
const MAX_SESSIONS = 20;
const SCRYPT = { N: 16384, r: 8, p: 1, maxmem: 64 * 1024 * 1024 };
export const USER_RE = /^[A-Za-z0-9_.-]{3,32}$/;
export const PASSWORD_MIN = 8;

const hashOf = (password, salt) => scryptSync(String(password).normalize('NFC'), Buffer.from(salt, 'hex'), 64, SCRYPT);
const digest = token => createHash('sha256').update(String(token)).digest('hex');

export function makeAdminLogin({ dataDir, log = () => {} }) {
    const file = join(dataDir, 'admin-login.json');
    let acct = null;
    try { if (existsSync(file)) acct = JSON.parse(readFileSync(file, 'utf8')); } catch (e) { log('error', 'admin-login.json unreadable', { error: e.message }); }
    if (acct && (!acct.user || !acct.salt || !acct.hash)) acct = null;
    // Wrong passwords: after 5 within 10 minutes, one try per 30 s (the page is only reachable from this PC, but a
    // tunnel or proxy can put it in front of others).
    let fails = [], nextTry = 0;

    function save() {
        const tmp = file + '.tmp';
        writeFileSync(tmp, JSON.stringify(acct, null, 2), { mode: 0o600 });
        renameSync(tmp, file);
    }
    function startSession() {
        const token = randomBytes(32).toString('base64url');
        const now = Date.now();
        acct.sessions = (acct.sessions ?? []).filter(s => s.until > now).slice(-(MAX_SESSIONS - 1));
        acct.sessions.push({ d: digest(token), until: now + SESSION_MS });
        save();
        return token;
    }
    const checkPassword = (password) => {
        const want = Buffer.from(acct.hash, 'hex'), got = hashOf(password, acct.salt);
        return want.length === got.length && timingSafeEqual(want, got);
    };
    const problem = (user, password) => !USER_RE.test(String(user ?? '')) ? 'Usernames are 3-32 letters, digits, dots, dashes or underscores'
        : String(password ?? '').length < PASSWORD_MIN ? `Use at least ${PASSWORD_MIN} characters for the password`
        : String(password).length > 200 ? 'That password is too long' : '';

    return {
        exists: () => !!acct,
        user: () => acct?.user ?? '',
        // First run only: creates the account and signs in. Returns { token } or { error }.
        setup(user, password) {
            if (acct) return { error: 'An admin account already exists - sign in' };
            const why = problem(user, password);
            if (why) return { error: why };
            const salt = randomBytes(16).toString('hex');
            acct = { user: String(user), salt, hash: hashOf(password, salt).toString('hex'), created: new Date().toISOString(), sessions: [] };
            return { token: startSession() };
        },
        login(user, password) {
            if (!acct) return { error: 'No admin account yet' };
            const now = Date.now();
            if (now < nextTry) return { error: `Too many wrong passwords - try again in ${Math.ceil((nextTry - now) / 1000)} s` };
            const good = String(user ?? '').toLowerCase() === acct.user.toLowerCase() && checkPassword(password ?? '');
            if (!good) {
                fails = fails.filter(t => now - t < 600_000); fails.push(now);
                if (fails.length >= 5) nextTry = now + 30_000;
                log('warn', 'admin sign-in failed', { user: String(user ?? '').slice(0, 32) });
                return { error: 'Wrong username or password' };
            }
            fails = [];
            return { token: startSession() };
        },
        sessionOk(token) {
            if (!acct || !token) return false;
            const d = digest(token), now = Date.now();
            return (acct.sessions ?? []).some(s => s.until > now && s.d.length === d.length && timingSafeEqual(Buffer.from(s.d), Buffer.from(d)));
        },
        logout(token) {
            if (!acct || !token) return;
            const d = digest(token);
            acct.sessions = (acct.sessions ?? []).filter(s => s.d !== d);
            save();
        },
        // Signs every other session out.
        changePassword(current, next, keepToken) {
            if (!acct) return { error: 'No admin account yet' };
            if (!checkPassword(current ?? '')) return { error: 'The current password is not right' };
            const why = problem(acct.user, next);
            if (why) return { error: why };
            acct.salt = randomBytes(16).toString('hex');
            acct.hash = hashOf(next, acct.salt).toString('hex');
            const keep = keepToken ? digest(keepToken) : '';
            acct.sessions = (acct.sessions ?? []).filter(s => s.d === keep);
            save();
            return { changed: true };
        },
        reset() { acct = null; fails = []; nextTry = 0; if (existsSync(file)) rmSync(file); },
    };
}
