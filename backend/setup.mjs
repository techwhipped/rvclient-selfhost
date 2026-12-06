#!/usr/bin/env node
// The installers' helper (setup/): does what a host would otherwise click through in the admin panel. Runs on the backend's
// own machine, against its running admin API.
//
//   node backend/setup.mjs host --data <folder> [--name "This machine"] [--community "My community"]
//       Adds this machine as a host (or gives it a new key when it is already there) and prints, one per line:
//       BOX=<id>  KEY=<key>  BACKEND=<address the game servers use>
//   node backend/setup.mjs servers --data <folder> --ip <address players use> [--modes solo,playground,custom]
//       Waits for this machine's host to connect, then adds a game server for each mode, in order, as long as the
//       machine has the memory for it. Prints what was added and the invite link.
import { readFileSync } from 'node:fs';
import { join, dirname, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const args = process.argv.slice(2);
const flag = name => { const i = args.indexOf('--' + name); return i >= 0 ? args[i + 1] : undefined; };
const dataDir = resolve(flag('data') ?? join(here, 'data'));
const sleep = ms => new Promise(r => setTimeout(r, ms));
const die = msg => { console.error('ERROR: ' + msg); process.exit(1); };
const MODES = { solo: 'battleroyale-solo', duos: 'battleroyale-duo', trios: 'battleroyale-trio', squads: 'battleroyale-quad',
    playground: 'playground-playground', custom: 'custom-match' };

let settings = null;
async function api(method, path, body) {
    for (let i = 0; ; i++) {
        try {
            settings ??= JSON.parse(readFileSync(join(dataDir, 'settings.json'), 'utf8'));
            const r = await fetch(`http://127.0.0.1:${settings.adminPort}${path}`, { method,
                headers: { 'x-admin-key': settings.adminKey, 'content-type': 'application/json' }, ...(body ? { body: JSON.stringify(body) } : {}) });
            return await r.json();
        } catch (e) {
            // The backend was just started: wait for it (and for its settings.json) up to a minute.
            if (i >= 60) die(`the backend is not answering (${e.cause?.code || e.message}) - is it running?`);
            settings = null;
            await sleep(1000);
        }
    }
}

const what = args[0];
if (what === 'host') {
    const name = flag('name') || 'This machine';
    // Its game servers run on this same machine, so they reach the backend locally.
    const local = `http://127.0.0.1:${(await api('GET', '/settings')).settings.gamePort}`;
    const community = (flag('community') ?? '').trim();
    const s = await api('POST', '/settings', { serverBackendUrl: local, ...(community ? { regionName: community } : {}) });
    if (!s.success) die(s.error);
    const list = (await api('GET', '/boxes')).boxes ?? [];
    const had = list.find(b => b.name === name);
    const r = had ? await api('POST', '/boxes/new-key', { id: had.id }) : await api('POST', '/boxes/add', { name });
    if (!r.success) die(r.error);
    console.log(`BOX=${r.box.id}\nKEY=${r.box.key}\nBACKEND=${local}`);
} else if (what === 'servers') {
    const ip = flag('ip');
    if (!ip) die('--ip is needed');
    const want = (flag('modes') || 'solo,playground,custom').split(',').map(m => m.trim().toLowerCase()).filter(Boolean);
    for (const m of want) if (!MODES[m]) die(`unknown mode ${m} (${Object.keys(MODES).join(', ')})`);
    const set = await api('POST', '/settings', { inviteAddress: ip });
    if (!set.success) die(set.error);

    process.stdout.write('Waiting for this machine to connect to the backend');
    let box = null;
    for (let i = 0; i < 150 && !box; i++) {
        const boxes = (await api('GET', '/boxes')).boxes ?? [];
        box = boxes.find(b => b.online && b.supervisorUp && b.host?.memTotalMb) ?? null;
        if (!box) { if (i % 5 === 4) process.stdout.write('.'); await sleep(2000); }
    }
    console.log('');
    if (!box) die('this machine did not connect within 5 minutes. Check the server kit is running, then add servers in the admin panel (Matchmaking > Add server).');
    console.log(`Connected: ${box.name}, ${Math.round(box.host.memTotalMb / 1024)} GB of memory`);

    const have = (await api('GET', '/servers')).servers ?? [];
    for (const m of want) {
        const name = MODES[m];
        if (have.some(sv => name === 'custom-match' ? sv.modes?.every(x => x.endsWith('-restricted')) : sv.modes?.includes(name))) { console.log(`  ${m}: already there`); continue; }
        // No warm spares here: more modes fit. The panel offers a spare once there is memory for one.
        const r = await api('POST', '/servers/quick-add', { mode: name, box: box.id, ip, noSpare: true });
        if (r.success) { console.log(`  ${m}: added on port ${r.port}`); continue; }
        console.log(`  ${m}: not added - ${r.error}`);
        if (r.code === 'memory') { console.log('  (no memory left for more game servers on this machine)'); break; }
    }
    const st = (await api('GET', '/settings')).settings;
    console.log(`INVITE=${st.inviteLink}\nADDRESS=${st.inviteAddress}\nADMIN=http://127.0.0.1:${st.adminPort}/`);
} else {
    console.log('usage: node backend/setup.mjs host|servers --data <folder> [...] (see the top of this file)');
    process.exit(2);
}
