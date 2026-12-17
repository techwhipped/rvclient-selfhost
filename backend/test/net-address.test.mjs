// Which of a machine's addresses players can use (src/net-address.mjs).
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { bestAddress, isPublic, isOverlay, isLan, VIRTUAL_ADAPTER } from '../src/net-address.mjs';

test('VPN overlays are never a public address', () => {
    for (const a of ['26.102.189.7', '25.1.2.3', '100.64.0.1', '100.127.255.254']) {
        assert.equal(isPublic(a), false, a);
        assert.equal(isOverlay(a), true, a);
    }
    assert.equal(isPublic('203.0.113.9'), true);
    assert.equal(isPublic('100.128.0.1'), true, 'just outside 100.64.0.0/10');
    for (const a of ['127.0.0.1', '169.254.1.1', '0.0.0.0', '224.0.0.1', 'nope']) assert.equal(isPublic(a), false, a);
    assert.equal(isLan('172.16.0.1'), true);
    assert.equal(isLan('172.32.0.1'), false);
});

test('a PC with Radmin, VirtualBox and a home network picks the home network (a test 2026-12-17)', () => {
    assert.equal(bestAddress(['26.102.189.7', '169.254.83.107', '192.168.56.1', '192.168.1.67']), '192.168.1.67');
});

test('a VPS picks its public address, even listed after a private one', () => {
    assert.equal(bestAddress(['10.0.0.5', '100.90.1.1', '198.51.100.20']), '198.51.100.20');
});

test('only VirtualBox\'s network or nothing usable', () => {
    assert.equal(bestAddress(['192.168.56.1']), '192.168.56.1', 'better than nothing');
    assert.equal(bestAddress(['26.1.1.1', '169.254.1.1']), '');
    assert.equal(bestAddress(undefined), '');
});

test('virtual adapters are recognised by name', () => {
    for (const n of ['Radmin VPN', 'Hamachi', 'VirtualBox Host-Only Network', 'vEthernet (WSL)', 'Tailscale', 'tailscale0', 'docker0', 'ZeroTier One [abc]', 'wg0'])
        assert.ok(VIRTUAL_ADAPTER.test(n), n);
    for (const n of ['Ethernet', 'Wi-Fi', 'eth0', 'enp3s0', 'wlan0']) assert.ok(!VIRTUAL_ADAPTER.test(n), n);
});
