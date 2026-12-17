// Which of a machine's IPv4 addresses players can use: shared by the backend's own address (admin.mjs) and a host's
// address (boxes.mjs).
//
// A PC often has more addresses than its real one: Radmin VPN (26.x), Hamachi (25.x), Tailscale (100.64-127.x), the
// VirtualBox host-only network (192.168.56.x by default), Hyper-V / WSL / Docker switches. Picked as "the address",
// they sent internet players and other machines' game servers to a network only this PC is on (a test 2026-12-17:
// a fresh backend chose its Radmin address 26.x as the public one). VPN addresses still matter for players who come in
// over that VPN - join-address.mjs gives them those - but never as the default.

const V4 = /^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/;
const parts = a => { const m = V4.exec(String(a ?? '')); return m ? m.slice(1).map(Number) : null; };

/** Adapters whose addresses are never the machine's own address (virtual switches, VPN overlays). */
export const VIRTUAL_ADAPTER = /^(docker|br-|veth|virbr|podman|cni|lxc|vEthernet|VirtualBox|VMware|Hyper-V|WSL|Radmin|Hamachi|ZeroTier|zt|Tailscale|tailscale|wg|WireGuard|utun|tun|tap)/i;

/** A VPN overlay players can only reach over that VPN: Tailscale / CGNAT, Hamachi, Radmin VPN. */
export function isOverlay(a) {
    const p = parts(a);
    return !!p && ((p[0] === 100 && p[1] >= 64 && p[1] <= 127) || p[0] === 25 || p[0] === 26);
}

/** A home / office network address (RFC 1918). */
export function isLan(a) {
    const p = parts(a);
    return !!p && (p[0] === 10 || (p[0] === 172 && p[1] >= 16 && p[1] <= 31) || (p[0] === 192 && p[1] === 168));
}

/** VirtualBox's default host-only network: on the machine itself only. */
export const isVirtualBoxDefault = a => /^192\.168\.56\./.test(String(a ?? ''));

/** An address someone on the internet can reach. */
export function isPublic(a) {
    const p = parts(a);
    if (!p || isLan(a) || isOverlay(a)) return false;
    return !(p[0] === 127 || p[0] === 0 || (p[0] === 169 && p[1] === 254) || p[0] >= 224);
}

/**
 * The best address of a machine for its players: a public one, else a home network one (not VirtualBox's), else
 * any other LAN one, else ''. VPN overlays, loopback and link-local never.
 */
export function bestAddress(addresses) {
    const v4 = (Array.isArray(addresses) ? addresses : []).filter(a => parts(a));
    return v4.find(isPublic) ?? v4.find(a => isLan(a) && !isVirtualBoxDefault(a)) ?? v4.find(isLan) ?? '';
}
