#!/usr/bin/env node
// Packs the self-host server kit zip (Windows + Linux in one) from your builds:
//
//   node server-kit/build-kit.mjs --version 2026.12.4 --server-dll RVServer/x64/Release/Server.dll \
//        --dxgi RVLoader/bin/dxgi.dll [--out dist]
//
// -> dist/rvclient-selfhost-server-<version>.zip, laid out as:
//    Win64/ (Server.dll, dxgi.dll, DList.ini)  RVSupervisor/  RVBoxAgent/  configs/  windows/  linux/  README.md
// Nothing from the game goes in; the setups copy the user's own game.
import { mkdirSync, rmSync, copyFileSync, writeFileSync, existsSync, readFileSync } from 'node:fs';
import { join, dirname, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { execFileSync } from 'node:child_process';
import { createHash } from 'node:crypto';

const here = dirname(fileURLToPath(import.meta.url));
const repo = resolve(here, '..');
const argv = process.argv.slice(2);
const arg = n => { const i = argv.indexOf('--' + n); return i >= 0 ? argv[i + 1] : undefined; };
const version = arg('version');
const serverDll = arg('server-dll'), dxgi = arg('dxgi');
const out = resolve(arg('out') || join(repo, 'dist'));
if (!version || !/^[0-9A-Za-z.-]{1,32}$/.test(version) || !serverDll || !dxgi) {
    console.error('usage: node server-kit/build-kit.mjs --version <v> --server-dll <Server.dll> --dxgi <dxgi.dll> [--out <dir>]');
    process.exit(2);
}
for (const f of [serverDll, dxgi]) if (!existsSync(f)) { console.error(`not found: ${f}`); process.exit(1); }

const name = `rvclient-selfhost-server-${version}`;
const stage = join(out, name);
rmSync(stage, { recursive: true, force: true });
const put = (src, rel) => { const d = join(stage, rel); mkdirSync(dirname(d), { recursive: true }); copyFileSync(src, d); };

put(serverDll, 'Win64/Server.dll');
put(dxgi, 'Win64/dxgi.dll');
put(join(repo, 'RVLoader/DList.ini'), 'Win64/DList.ini');
put(join(here, 'RVSupervisor/rv-supervisor.mjs'), 'RVSupervisor/rv-supervisor.mjs');
put(join(repo, 'box-agent/box-agent.mjs'), 'RVBoxAgent/box-agent.mjs');
put(join(repo, 'box-agent/README.md'), 'RVBoxAgent/README.md');
for (const f of ['Setup-Server.ps1', 'Setup-Server.bat']) put(join(here, 'windows', f), `windows/${f}`);
for (const f of ['install.sh', 'Containerfile', 'entrypoint.sh']) put(join(here, 'linux', f), `linux/${f}`);
put(join(here, 'README.md'), 'README.md');
mkdirSync(join(stage, 'configs'), { recursive: true });
writeFileSync(join(stage, 'configs/README.txt'),
    'Put the Config files from your admin panel here (Servers > a server > Config file), named as the panel shows\r\n' +
    '(Config.solo.ini, Config.duos.ini, ...). The setup copies them next to the servers. With the box agent set up you can\r\n' +
    'skip this: pick the box under "Runs on" in each server\'s settings and the panel sends the file.\r\n');
writeFileSync(join(stage, 'VERSION'), version + '\n');

const zip = join(out, name + '.zip');
rmSync(zip, { force: true });
if (process.platform === 'win32') execFileSync(join(process.env.SystemRoot || 'C:\\Windows', 'System32', 'tar.exe'), ['-a', '-c', '-f', name + '.zip', name], { cwd: out, stdio: 'inherit' });
else execFileSync('zip', ['-qr', zip, name], { cwd: out, stdio: 'inherit' });
const md5 = createHash('md5').update(readFileSync(zip)).digest('hex');
console.log(`${zip}\nmd5 ${md5}`);
