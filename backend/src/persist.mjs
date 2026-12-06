// Small state files that let a backend restart (an update, or the OS restarting services) pick up where it left off:
// written a few seconds after a change, atomically (temp file + rename), and once more when the backend stops.
import { existsSync, readFileSync, writeFileSync, renameSync } from 'node:fs';

export function loadState(file, log = () => {}) {
    try { return existsSync(file) ? JSON.parse(readFileSync(file, 'utf8')) : null; }
    catch (e) { log('warn', `${file} unreadable - starting without it`, { error: e.message }); return null; }
}

// snapshot() -> a JSON-able value. touch() after every change; flush() when stopping.
export function makeSaver(file, snapshot, log = () => {}, delayMs = 2000) {
    let timer = null;
    const flush = () => {
        if (timer) { clearTimeout(timer); timer = null; }
        try {
            const tmp = file + '.tmp';
            writeFileSync(tmp, JSON.stringify(snapshot()), { mode: 0o600 });
            renameSync(tmp, file);
        } catch (e) { log('warn', `could not save ${file}`, { error: e.message }); }
    };
    const touch = () => { if (!timer) { timer = setTimeout(flush, delayMs); timer.unref?.(); } };
    return { touch, flush };
}
