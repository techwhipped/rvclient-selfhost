#!/usr/bin/env node
// Conformance kit runner. Plays the game, the launcher and a game server against YOUR backend and reports, in plain
// words, every place it doesn't answer the way they expect. Node.js 20+; no packages to install.
//
//   node conformance/run.mjs --game http://127.0.0.1:9977 --launcher ws://127.0.0.1:7778 --milestone B
//   node conformance/run.mjs --milestone D --server-ip 127.0.0.1 --server-port 7777 --secret <your secret> --config <mode>
//
// --milestone A|B|C|D runs that milestone and every one before it; --only C runs just one.
import { spawn } from 'node:child_process';
import { fileURLToPath } from 'node:url';
import { dirname, join } from 'node:path';

const here = dirname(fileURLToPath(import.meta.url));
const FILES = { A: 'a-sign-in.test.mjs', B: 'b-friends-parties.test.mjs', C: 'c-matchmaking.test.mjs', D: 'd-game-servers.test.mjs' };
const OPTS = { game: 'RVC_GAME_URL', launcher: 'RVC_LAUNCHER_URL', 'server-api': 'RVC_SERVER_API_URL', 'server-ip': 'RVC_SERVER_IP',
    'server-port': 'RVC_SERVER_PORT', secret: 'RVC_SERVER_SECRET', config: 'RVC_MATCH_CONFIG' };

const args = process.argv.slice(2);
const env = { ...process.env };
let milestone = 'D', only = null;
for (let i = 0; i < args.length; i++) {
    const a = args[i];
    const key = a.replace(/^--/, '');
    if (a === '--help' || a === '-h') { help(); process.exit(0); }
    if (key === 'milestone') { milestone = String(args[++i] || '').toUpperCase(); continue; }
    if (key === 'only') { only = String(args[++i] || '').toUpperCase(); continue; }
    if (OPTS[key]) { env[OPTS[key]] = String(args[++i] ?? ''); continue; }
    console.error(`unknown option ${a} (see --help)`); process.exit(2);
}
const order = ['A', 'B', 'C', 'D'];
const pick = only ? [only] : order.slice(0, order.indexOf(milestone) + 1);
if (!pick.length || pick.some(m => !FILES[m])) { console.error('--milestone / --only takes A, B, C or D'); process.exit(2); }

// The addresses are shown without any user:password@ or ?query part - those can hold a key (code scanning: clear-text logging).
const shown = u => { try { const x = new URL(String(u)); return `${x.protocol}//${x.host}${x.pathname === '/' ? '' : x.pathname}`; } catch { return '(not a URL)'; } };
// Only whether a server secret is set is shown - never the value.
const serverAuth = Object.hasOwn(env, 'RVC_SERVER_SECRET') && env.RVC_SERVER_SECRET !== '' ? ' (secret set)' : '';
console.log(`rVclient conformance - milestones ${pick.join(', ')}`);
console.log(`  game API      ${shown(env.RVC_GAME_URL || 'http://127.0.0.1:9977')}`);
if (pick.some(m => m !== 'A')) console.log(`  launcher      ${shown(env.RVC_LAUNCHER_URL || 'ws://127.0.0.1:7778')}`);
if (pick.some(m => m === 'C' || m === 'D')) console.log(`  game server   ${env.RVC_SERVER_IP || '127.0.0.1'}:${env.RVC_SERVER_PORT || 7777} via ${shown(env.RVC_SERVER_API_URL || env.RVC_GAME_URL || 'http://127.0.0.1:9977')}${serverAuth}`);
console.log('');

const files = pick.map(m => join(here, 'milestones', FILES[m]));
const child = spawn(process.execPath, ['--test', '--test-concurrency=1', '--test-reporter=spec', ...files], { env, stdio: 'inherit' });
child.on('exit', code => {
    console.log(code === 0 ? `\nAll checks passed for milestone${pick.length > 1 ? 's' : ''} ${pick.join(', ')}.`
        : '\nSome checks failed. Each failure above says what the game, launcher or game server expected - fix those and run again.');
    process.exit(code ?? 1);
});

function help() {
    console.log(`Usage: node conformance/run.mjs [options]
  --game <url>          your game API base URL              (default http://127.0.0.1:9977)
  --launcher <url>      your launcher service WebSocket URL (default ws://127.0.0.1:7778)
  --server-api <url>    your game-server API base URL       (default: the game API URL)
  --server-ip <ip>      a game server on your server list   (default 127.0.0.1)
  --server-port <port>  its port                            (default 7777)
  --secret <secret>     its shared secret
  --config <name>       a matchmaking config that server serves (default: the first enabled one)
  --milestone A|B|C|D   run up to and including this milestone (default D)
  --only A|B|C|D        run just this milestone`);
}
