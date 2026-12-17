// Which address a player joins a game server on (src/join-address.mjs).
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { joinAddressFor } from '../src/join-address.mjs';

const PUBLIC = '203.0.113.9';
const HOST = ['192.168.1.50', '100.101.102.103', '26.10.20.30', '172.17.0.1'];

test('a player on the internet gets the server address as before', () => {
    assert.equal(joinAddressFor('198.51.100.7', PUBLIC, HOST), PUBLIC);
    assert.equal(joinAddressFor('', PUBLIC, HOST), PUBLIC);
    assert.equal(joinAddressFor('2001:db8::5', PUBLIC, HOST), PUBLIC);
    assert.equal(joinAddressFor('garbage', PUBLIC, HOST), PUBLIC);
});

test('a Tailscale friend gets the host\'s tailnet address', () => {
    assert.equal(joinAddressFor('100.88.1.2', PUBLIC, HOST), '100.101.102.103');
    assert.equal(joinAddressFor('::ffff:100.88.1.2', PUBLIC, HOST), '100.101.102.103');
    assert.equal(joinAddressFor('100.88.1.2', PUBLIC, ['192.168.1.50']), PUBLIC);   // host not on the tailnet
});

test('a player on the host\'s own home network gets its LAN address (same /24 only)', () => {
    assert.equal(joinAddressFor('192.168.1.23', PUBLIC, HOST), '192.168.1.50');
    assert.equal(joinAddressFor('192.168.7.23', PUBLIC, HOST), PUBLIC);
    assert.equal(joinAddressFor('172.17.0.5', PUBLIC, HOST), '172.17.0.1');
});

test('Hamachi / Radmin VPN players get the host\'s address on that network', () => {
    assert.equal(joinAddressFor('26.99.1.1', PUBLIC, HOST), '26.10.20.30');
    assert.equal(joinAddressFor('25.1.1.1', PUBLIC, HOST), PUBLIC);
});

test('the host playing on the PC that runs the backend and the servers', () => {
    assert.equal(joinAddressFor('127.0.0.1', PUBLIC, HOST, true), '127.0.0.1');
    assert.equal(joinAddressFor('127.0.0.1', PUBLIC, HOST, false), PUBLIC);   // servers on another machine
});

test('loopback and link-local host addresses are never handed out', () => {
    assert.equal(joinAddressFor('169.254.3.3', PUBLIC, ['169.254.9.9', '127.0.0.1']), PUBLIC);
});
