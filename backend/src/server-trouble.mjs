// Why a game server isn't running, in plain words, with what the host can do about it. The admin panel shows these as
// notifications; nothing here changes anything.
// Memory is the usual one: a game server takes about 2.7 GB under Wine (2.2 GB on Windows), and a machine without room
// for one more has its servers killed by the system, one after the other.

const SIZES_GB = [4, 8, 12, 16, 24, 32, 48, 64, 96, 128];
const SYSTEM_MB = 1000;
const gb = mb => Math.round(mb / 1024);
const servers = n => `${n} game server${n === 1 ? '' : 's'}`;

// Room on a machine: `used` game servers already on, `need` more. Null = it hasn't said how much memory it has.
export function memoryFor(host, used, need) {
    if (!host?.memTotalMb) return null;
    const per = /win/i.test(host.platform ?? '') && !/darwin/i.test(host.platform ?? '') ? 2200 : 2700;
    const fits = Math.max(0, Math.floor((host.memTotalMb - SYSTEM_MB) / per));
    const wantMb = (used + need) * per + SYSTEM_MB;
    return { totalMb: host.memTotalMb, usedMb: host.memUsedMb ?? null, per, fits, used, need, fitsAll: used + need <= fits,
        wantGb: SIZES_GB.find(g => g * 1024 * 0.96 >= wantMb) ?? Math.ceil(wantMb / 1024) };
}

export const memoryProblem = (mem, hostName, label) => `${hostName} has ${gb(mem.totalMb)} GB of memory, room for about ${servers(mem.fits)} at ${(mem.per / 1000).toFixed(1)} GB each. `
    + (mem.need ? `${mem.used} ${mem.used === 1 ? 'is' : 'are'} switched on already${label ? `, and ${label} needs ${mem.need} more${mem.need > 1 ? ' (with its warm spare)' : ''}` : ''}.` : `${mem.used} are switched on.`);

// spares: names of servers with a warm spare; modesOn: names of the servers switched on there.
export function memoryTips(mem, { spares = [], modesOn = [] } = {}) {
    const tips = [], each = `${(mem.per / 1000).toFixed(1)} GB`;
    if (spares.length) tips.push(`Turn Warm spare off for ${spares.join(', ')} (Servers > the server > Settings): frees about ${each} each.`);
    if (modesOn.length > 1 || (modesOn.length && mem.need)) tips.push(`Switch off a mode you don't need on the Matchmaking page (on now: ${modesOn.join(', ')}). Its server stops once nobody is playing.`);
    tips.push(`Move to a machine with ${mem.wantGb > gb(mem.totalMb) ? `at least ${mem.wantGb} GB` : 'more'} of memory, or add a second one under Hosts.`);
    tips.push('Close other programs running on that machine.');
    return tips;
}

const MEMORY_RECENT_SEC = 15 * 60;

// main / all: what the host runs on this server's port(s), as its agent last reported. Null = nothing to say.
export function whyNotRunning({ sv, box, modeOn, online, main, all = [], pending, lastResult, backendUrl = '', mem, memTips = [] }) {
    if (!modeOn) return null;                                   // switched off on purpose
    if (main?.held) return null;                                // stopped from the panel
    const name = sv.name;
    // Killed by the system (SIGKILL) lately: out of memory. Also said while it happens to be up between two kills.
    const killed = all.find(i => i.lastCrash?.signal === 'SIGKILL' && i.lastCrash.agoSec < MEMORY_RECENT_SEC);
    if (killed && box?.online)
        return { level: 'crit', code: 'memory', title: online ? `${name} keeps being stopped` : `${name} didn't start`, short: 'not enough memory',
            why: `${box.name} ran out of memory and stopped it. ${mem ? memoryProblem(mem, 'It', '').replace(/^It has/, 'The machine has') : ''}`.trim(),
            tips: memTips.length ? memTips : ['Switch off a mode you don\'t need on the Matchmaking page.', 'Use a machine with more memory.'] };
    if (online) return null;
    if (!box) return { level: 'warn', code: 'nohost', title: `${name} has no host`, short: 'pick a host',
        why: 'No machine is set to run it.', tips: ['Pick its host: Servers > the server > Settings. It is added and started there by itself.', 'No host yet? Add one under Hosts.'] };
    if (!box.online) return { level: 'crit', code: 'hostoff', title: `${name} is waiting for its host`, short: `${box.name} is not connected`,
        why: `${box.name} is not connected${box.lastSeenSec ? '' : ' yet'}, so nothing can start there. The server starts by itself once it is.`,
        tips: ['Check that the machine is on and has internet.', 'Linux: run "docker ps" there - "rvserver" should be listed. If not: "docker start rvserver".', 'Windows: start the server kit again (the box agent window must be open).'] };
    if (!box.supervisorUp) return { level: 'crit', code: 'nosup', title: `${name} can't start`, short: 'the supervisor is not running',
        why: `${box.name} is connected, but the program that starts its game servers isn't running.`, tips: ['Linux: "docker restart rvserver" on that machine.', 'Windows: start the server kit again.'] };
    if (!main) {
        if (lastResult && !lastResult.ok && !pending) return { level: 'crit', code: 'addfail', title: `${name} couldn't be added`, short: 'its host refused it',
            why: `${box.name} answered: ${lastResult.message || 'no reason given'}.`, tips: /unknown command|no server on port|404/.test(lastResult.message || '')
                ? ['That machine runs an older server kit: unpack the newest one there and run its update (Linux: "sh linux/install.sh update").'] : ['It is tried again by itself every minute.', 'Check the port is free on that machine.'] };
        return { level: 'info', code: 'adding', title: `${name} is being added`, why: `${box.name} is setting it up. This takes about a minute.`, tips: [] };
    }
    // Short of memory but not killed yet: say it before it happens.
    if (mem && !mem.fitsAll && !(main.running && main.uptimeSec < 180)) return { level: 'crit', code: 'memory', title: `${name} didn't start`, short: 'not enough memory', why: memoryProblem(mem, box.name, ''), tips: memTips };
    if (main.recentCrashes >= 2) return { level: 'crit', code: 'crashing', title: `${name} keeps crashing`, short: 'it stops during start-up',
        why: `It stopped ${main.recentCrashes} times in a row${main.lastCrash ? `, the last time after ${main.lastCrash.ranSec} seconds` : ''}. Its host keeps trying.`,
        tips: [`Read crash_trace_${main.id}.log on that machine (next to the game's .exe).`, 'Check the game copy there is complete, and that Server.dll is the kit\'s own.', 'Nothing in the log? Restart the machine once.'] };
    if (main.running && main.uptimeSec > 180) return { level: 'warn', code: 'silent', title: `${name} runs but doesn't report`, short: 'it can\'t reach this backend',
        why: `It has been running on ${box.name} for ${Math.round(main.uptimeSec / 60)} minutes without reaching this backend.`,
        tips: [`The machine must be able to open ${backendUrl} - check "Address your game servers use" on the Settings page.`, 'A firewall in between must let that port through.', 'Its settings were sent again by itself; they apply at its next restart.'] };
    return null;                                                // starting
}
