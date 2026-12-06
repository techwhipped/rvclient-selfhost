// Settings for a conformance run (run.mjs fills these in from its command line).
export const cfg = {
    game: process.env.RVC_GAME_URL || 'http://127.0.0.1:9977',              // game API base URL
    launcher: process.env.RVC_LAUNCHER_URL || 'ws://127.0.0.1:7778',        // launcher service
    serverApi: process.env.RVC_SERVER_API_URL || process.env.RVC_GAME_URL || 'http://127.0.0.1:9977', // game-server API
    serverIp: process.env.RVC_SERVER_IP || '127.0.0.1',                      // a game server on your list...
    serverPort: Number(process.env.RVC_SERVER_PORT || 7777),                 // ...its port...
    secret: process.env.RVC_SERVER_SECRET || '',                             // ...and its shared secret
    config: process.env.RVC_MATCH_CONFIG || '',                              // a matchmaking config served by that server
};

// assert-style helpers that explain the contract when they fail.
export function expect(cond, message) { if (!cond) throw new Error(message); }
export function expectOk(r, what) {
    expect(r.status >= 200 && r.status < 300, `${what}: expected HTTP 200, got ${r.status} ${String(r.text).slice(0, 300)}`);
    expect(r.body && typeof r.body === 'object', `${what}: the reply must be a JSON object; got ${String(r.text).slice(0, 300)}`);
    expect(r.body.success === true, `${what}: the reply must have "success": true; got ${String(r.text).slice(0, 300)}`);
}
export const isStr = v => typeof v === 'string';
export const sleep = ms => new Promise(r => setTimeout(r, ms));
