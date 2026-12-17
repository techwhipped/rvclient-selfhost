#!/usr/bin/env node
// Manage a running reference backend from the same machine.
//
//   node backend/manage.mjs status
//   node backend/manage.mjs servers list
//   node backend/manage.mjs servers add --ip 203.0.113.10 --port 7777 --modes battleroyale-solo [--name "Solo 1"] [--region Home] [--max 40]
//   node backend/manage.mjs servers config --id <id>              (prints that server's whole Config file)
//   node backend/manage.mjs servers set --id <id> --option WarmSpare=false [--option SpawnBot=20 ...]
//   node backend/manage.mjs servers remove --id <id>
//   node backend/manage.mjs servers new-secret --id <id>
//   node backend/manage.mjs players [--find text]
//   node backend/manage.mjs players block --name <name>      (unblock: --unblock)
//   node backend/manage.mjs players rename --name <old> --to <new>
//   node backend/manage.mjs players host --name <name>       (host tools: debug console + admin commands in game; take away: --off)
//   node backend/manage.mjs news --title "Welcome" --message "Servers are up"
//   node backend/manage.mjs admin reset-login            (forgot the admin page password: removes the account, the page asks for a new one)
//
// Reads the admin port and key from <data>/settings.json (--data <folder>, default backend/data).
import { readFileSync } from 'node:fs';
import { join, dirname, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const args = process.argv.slice(2);
const flag = name => { const i = args.indexOf('--' + name); return i >= 0 ? args[i + 1] : undefined; };
const settings = JSON.parse(readFileSync(join(resolve(flag('data') ?? join(here, 'data')), 'settings.json'), 'utf8'));
const base = `http://127.0.0.1:${settings.adminPort}`;

async function call(method, path, body) {
    const r = await fetch(base + path, { method, headers: { 'x-admin-key': settings.adminKey, 'content-type': 'application/json' },
        ...(body ? { body: JSON.stringify(body) } : {}) }).catch(e => { console.error(`can't reach the backend's admin API at ${base} (is it running?) - ${e.cause?.code || e.message}`); process.exit(1); });
    const j = await r.json();
    if (!j.success) { console.error('failed: ' + j.error); process.exit(1); }
    return j;
}

const [what, action] = args.filter(a => !a.startsWith('--') && !args[args.indexOf(a) - 1]?.startsWith('--'));
if (what === 'status') {
    const s = await call('GET', '/status');
    console.log(`${s.players} players registered`);
    for (const sv of s.servers) console.log(`  ${sv.status.padEnd(7)} ${sv.name}  ${sv.ip}:${sv.port}  ${sv.configs.join(',')}  players ${sv.players}`);
} else if (what === 'servers' && (!action || action === 'list')) {
    for (const sv of (await call('GET', '/servers')).servers) console.log(`${sv.id}  ${sv.ip}:${sv.port}  ${sv.modes.join(',')}  region ${sv.region}${sv.box ? '  box ' + sv.box : ''}`);
} else if (what === 'servers' && action === 'add') {
    const { server: sv } = await call('POST', '/servers/add', { ip: flag('ip'), port: Number(flag('port')), modes: flag('modes'), name: flag('name'), region: flag('region'), maxPlayers: flag('max'), id: flag('id') });
    const c = await call('GET', '/servers/config?id=' + encodeURIComponent(sv.id));
    console.log(`added ${sv.id} (${sv.ip}:${sv.port}). Save this as that server's ${c.fileName}:\n\n${c.file}`);
} else if (what === 'servers' && action === 'config') {
    const c = await call('GET', '/servers/config?id=' + encodeURIComponent(flag('id') ?? ''));
    process.stdout.write(c.file);
} else if (what === 'servers' && action === 'set') {
    const options = {};
    args.forEach((a, i) => { if (a === '--option' && args[i + 1]?.includes('=')) { const [k, v] = args[i + 1].split('='); options[k] = v === 'true' ? true : v === 'false' ? false : Number(v); } });
    await call('POST', '/servers/update', { id: flag('id'), options });
    console.log(`saved - copy the new Config file to the server (servers config --id ${flag('id')}) and restart it`);
} else if (what === 'servers' && action === 'remove') {
    await call('POST', '/servers/remove', { id: flag('id') }); console.log('removed');
} else if (what === 'servers' && action === 'new-secret') {
    const { server: sv } = await call('POST', '/servers/new-secret', { id: flag('id') }); console.log(`new secret issued for ${sv.id} - copy its new Config file (servers config --id ${sv.id}) to the server and restart it`);
} else if (what === 'players' && !action) {
    for (const p of (await call('GET', '/players' + (flag('find') ? `?q=${encodeURIComponent(flag('find'))}` : ''))).players)
        console.log(`${String(p.number).padEnd(7)} ${p.name.padEnd(22)} ${p.launcher ? 'launcher' : 'game-only'} ${p.blocked ? 'BLOCKED ' : ''}${p.online ? 'online' : 'last seen ' + p.lastSeen}`);
} else if (what === 'players' && action === 'block') {
    const r = await call('POST', '/players/block', { name: flag('name'), blocked: !args.includes('--unblock') });
    console.log(`${r.name}: ${r.blocked ? 'blocked' : 'unblocked'}`);
} else if (what === 'players' && action === 'host') {
    const r = await call('POST', '/players/host', { name: flag('name'), host: !args.includes('--off') });
    console.log(`${r.name}: host tools ${r.host ? 'on' : 'off'}`);
} else if (what === 'players' && action === 'rename') {
    const r = await call('POST', '/players/rename', { name: flag('name'), to: flag('to') }); console.log(`renamed to ${r.name}`);
} else if (what === 'admin' && action === 'reset-login') {
    await call('POST', '/auth/reset-login', {});
    console.log('Admin account removed. Open the admin page to create a new username and password.');
} else if (what === 'news') {
    await call('POST', '/news', { items: [{ title: flag('title') ?? '', message: flag('message') ?? '', priority: flag('priority') }] }); console.log('news set');
} else {
    console.log(readFileSync(fileURLToPath(import.meta.url), 'utf8').split('\n').filter(l => l.startsWith('//')).map(l => l.slice(3)).join('\n'));
}
