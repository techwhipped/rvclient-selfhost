// Which address a player should join a game server on.
//
// A server has one address in the panel (usually the host's public address). A friend who reaches this community over
// Tailscale, a LAN, Hamachi / Radmin VPN or from the host's own PC often can't use that one: a home router may not loop
// its own public address back (NAT hairpin), and a tailnet friend has no route to the host's home network. The host's box
// reports every address it has, and the backend sees where each player comes from, so a player gets the host's address
// on the network they came in on. Nothing matching = the server's own address, exactly as before.

const V4 = /^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/;
const parts = a => { const m = V4.exec(String(a ?? '')); return m ? m.slice(1).map(Number) : null; };
const tailnet = p => p[0] === 100 && p[1] >= 64 && p[1] <= 127;            // Tailscale / CGNAT 100.64.0.0/10
const lan = p => p[0] === 10 || (p[0] === 172 && p[1] >= 16 && p[1] <= 31) || (p[0] === 192 && p[1] === 168);
const overlay = p => p[0] === 25 || p[0] === 26;                            // Hamachi 25/8, Radmin VPN 26/8
const loopback = p => p[0] === 127;

/**
 * @param {string} player   the player's address as this backend sees it ("::ffff:" already removed is fine either way)
 * @param {string} server   the server's address in the panel
 * @param {string[]} host   every IPv4 address the server's host (box) reports
 * @param {boolean} hostIsLocal  the box connects to this backend from 127.0.0.1 (same PC as the backend)
 * @returns {string} the address to give this player
 */
export function joinAddressFor(player, server, host = [], hostIsLocal = false) {
    const p = parts(String(player ?? '').replace(/^::ffff:/, ''));
    if (!p) return server;
    const own = (Array.isArray(host) ? host : []).filter(a => { const q = parts(a); return q && !loopback(q) && !(q[0] === 169 && q[1] === 254); });
    const pick = test => own.find(a => test(parts(a)));
    if (loopback(p)) return hostIsLocal ? '127.0.0.1' : server;                // playing on the PC that runs everything
    if (tailnet(p)) return pick(tailnet) ?? server;
    if (overlay(p)) return pick(q => q[0] === p[0]) ?? server;
    if (lan(p)) return pick(q => q[0] === p[0] && q[1] === p[1] && q[2] === p[2]) ?? server;   // same /24 only
    return server;
}
