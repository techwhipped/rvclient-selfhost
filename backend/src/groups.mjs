// Parties ("groups" here). Every signed-in player is always in exactly one group - alone, until someone joins.
// The game drives everything over Socket.IO /party; this module answers its events and pushes the changes.
import { newId, isPlainObject, text } from './util.mjs';
import { fail, ok } from './http.mjs';
import { join } from 'node:path';
import { loadState, makeSaver } from './persist.mjs';

const INVITE_MS = 120_000;
const REPUSH_MS = [4000, 12000, 30000, 60000];

export function makeGroups({ store, realtime, limits, log, dataDir = null }) {
    const groups = new Map();      // gid -> { gid, leader, size, seats: [pid|null], info: Map(pid -> {metadata, data}), invites: Map(pid -> expires) }
    const memberOf = new Map();    // pid -> gid
    let changed = () => {};        // (group, reason) -> the matchmaker cancels that group's waiting tickets
    // Kept in <data>/parties.json so a backend restart keeps everyone's party (and so their party's matchmaking ticket).
    const saver = dataDir ? makeSaver(join(dataDir, 'parties.json'), () => [...groups.values()].map(g => ({ gid: g.gid, leader: g.leader, size: g.size,
        seats: g.seats, info: [...g.info] }))) : { touch() {}, flush() {} };
    for (const g of (dataDir && loadState(join(dataDir, 'parties.json'), log)) || []) {
        if (!g || typeof g.gid !== 'string' || !Array.isArray(g.seats)) continue;
        const seats = g.seats.map(p => typeof p === 'string' && store.player(p) && !memberOf.has(p) ? p : null);
        if (!seats.some(Boolean)) continue;
        const r = { gid: g.gid, leader: seats.includes(g.leader) ? g.leader : seats.find(Boolean), size: Number(g.size) || seats.length, seats,
            info: new Map((Array.isArray(g.info) ? g.info : []).filter(([p]) => seats.includes(p))), invites: new Map() };
        for (const p of seats.filter(Boolean)) { memberOf.set(p, r.gid); if (!r.info.has(p)) r.info.set(p, { metadata: '', data: {} }); }
        groups.set(r.gid, r);
    }

    const memberView = (g, pid) => ({ party_id: g.gid, player_id: pid, slot: g.seats.indexOf(pid),
        player_metadata: g.info.get(pid)?.metadata ?? '', player_data: g.info.get(pid)?.data ?? {} });
    const groupView = g => ok({ party_id: g.gid, leader_id: g.leader, max_players: g.size,
        members: g.seats.filter(Boolean).map(pid => memberView(g, pid)) });
    const members = g => g.seats.filter(Boolean);
    const others = (g, pid) => members(g).filter(m => m !== pid);
    const everyone = (g, event, data, except = null) => { for (const m of members(g)) if (m !== except) realtime.push(m, '/party', event, data); };

    function openSolo(pid, size = 4) {
        const g = { gid: newId('grp'), leader: pid, size, seats: Array(size).fill(null), info: new Map([[pid, { metadata: '', data: {} }]]), invites: new Map() };
        g.seats[0] = pid;
        groups.set(g.gid, g);
        memberOf.set(pid, g.gid);
        saver.touch();
        return g;
    }
    const groupOf = pid => groups.get(memberOf.get(pid)) ?? null;

    function detach(pid) {
        const g = groupOf(pid);
        if (!g) return null;
        g.seats[g.seats.indexOf(pid)] = null;
        g.info.delete(pid);
        memberOf.delete(pid);
        saver.touch();
        if (!members(g).length) { groups.delete(g.gid); return null; }
        if (g.leader === pid) g.leader = members(g)[0];
        return g;
    }

    // On /party connect: make sure the player has a group, then replay it to them.
    function greet(pid) {
        const g = groupOf(pid) ?? openSolo(pid);
        for (const m of others(g, pid)) realtime.push(pid, '/party', 'player_joined', memberView(g, m));
        realtime.push(pid, '/party', 'leader_changed', { party_id: g.gid, player_id: g.leader });
    }

    function leave(pid, kickedBy = null) {
        const g = groupOf(pid);
        if (!g) return;
        changed(g, kickedBy ? 'a member was removed' : 'a member left');
        const before = memberView(g, pid);
        const wasLeader = g.leader === pid;
        const rest = detach(pid);
        if (rest) {
            everyone(rest, kickedBy ? 'player_kicked' : 'player_left', before);
            if (wasLeader) everyone(rest, 'leader_changed', { party_id: rest.gid, player_id: rest.leader });
        }
        const solo = openSolo(pid);
        if (kickedBy) realtime.push(pid, '/party', 'player_kicked', before);
        realtime.push(pid, '/party', 'leader_changed', { party_id: solo.gid, player_id: pid });
    }

    function handle(pid, event, d) {
        if (!limits.take('partyAction', pid)) return fail('Slow down');
        saver.touch();   // leader, member data and joins change here
        let g = groupOf(pid) ?? openSolo(pid);
        switch (event) {
            case 'create_party': {
                const size = Number(d.max_players);
                if (members(g).length > 1) return groupView(g);
                if (!Number.isInteger(size) || size < 1 || size > 4) return fail('Invalid party capacity');
                detach(pid);
                g = openSolo(pid, size);
                return { reply: groupView(g), after: () => realtime.push(pid, '/party', 'leader_changed', { party_id: g.gid, player_id: pid }) };
            }
            case 'invite_player': {
                const target = store.player(text(d.invite_player_id));
                if (!target || target.pid === pid) return fail('Unknown player');
                if (store.blocksOf(target.pid).includes(pid)) return fail('That player can\'t be invited');
                if (g.invites.size >= 16) return fail('Too many open invites');
                if (members(g).includes(target.pid)) return fail('Already in your party');
                g.invites.set(target.pid, Date.now() + INVITE_MS);
                const note = { party_id: g.gid, from_player_id: pid, player_id: target.pid, inviter_name: store.player(pid)?.name ?? '' };
                const gid = g.gid;
                return { reply: ok(), after: () => {
                    realtime.push(target.pid, '/party', 'player_invited', note);
                    for (const ms of REPUSH_MS) setTimeout(() => {
                        const now = groups.get(gid);
                        if (now && (now.invites.get(target.pid) ?? 0) > Date.now() && !members(now).includes(target.pid))
                            realtime.push(target.pid, '/party', 'player_invited', note);
                    }, ms).unref?.();
                } };
            }
            case 'join_party': {
                const t = groups.get(text(d.party_id));
                if (!t) return fail('Party not found');
                if (members(t).includes(pid)) return groupView(t);
                if ((t.invites.get(pid) ?? 0) < Date.now()) return fail('Invitation required');
                if (members(g).length > 1) return fail('Leave your party first');
                const free = t.seats.indexOf(null);
                if (free < 0) return fail('Party full');
                changed(t, 'a member joined');
                detach(pid);
                t.invites.delete(pid);
                t.seats[free] = pid;
                t.info.set(pid, { metadata: text(d.player_metadata, 8192) ?? '', data: isPlainObject(d.player_data) ? d.player_data : {} });
                memberOf.set(pid, t.gid);
                return { reply: groupView(t), after: () => {
                    everyone(t, 'player_joined', memberView(t, pid), pid);
                    realtime.push(pid, '/party', 'leader_changed', { party_id: t.gid, player_id: t.leader });
                    for (const m of others(t, pid)) realtime.push(pid, '/party', 'player_joined', memberView(t, m));
                } };
            }
            case 'leave_party':
                if (members(g).length <= 1) return groupView(g);
                return { reply: ok(), after: () => leave(pid) };
            case 'kick_player': {
                const who = text(d.kick_player_id);
                if (g.leader !== pid) return fail('Only the party leader can do that');
                if (!who || who === pid || !members(g).includes(who)) return fail('Not in your party');
                return { reply: ok(), after: () => leave(who, pid) };
            }
            case 'change_leader': {
                const who = text(d.player_id);
                if (g.leader !== pid) return fail('Only the party leader can do that');
                if (!who || !members(g).includes(who)) return fail('Not in your party');
                g.leader = who;
                return { reply: ok(), after: () => everyone(g, 'leader_changed', { party_id: g.gid, player_id: who }) };
            }
            case 'update_member_data': {
                const meta = d.player_metadata === undefined ? undefined : text(d.player_metadata, 8192);
                if (d.player_metadata !== undefined && meta === null) return fail('Invalid member metadata');
                if (d.player_data !== undefined && !isPlainObject(d.player_data)) return fail('Invalid member data');
                if (d.player_data !== undefined && JSON.stringify(d.player_data).length > 8192) return fail('Member data too large');
                const info = g.info.get(pid);
                if (meta !== undefined) info.metadata = meta;
                if (d.player_data !== undefined) info.data = d.player_data;
                const to = text(d.to_player_id);
                if (to && !members(g).includes(to)) return fail('Not in your party');
                return { reply: ok(), after: () => (to ? realtime.push(to, '/party', 'member_data_updated', memberView(g, pid)) : everyone(g, 'member_data_updated', memberView(g, pid), pid)) };
            }
            case 'send_party_message': case 'broadcast_message': {
                const content = text(d.content ?? d.message, 1000);
                if (!content) return fail('Invalid party message');
                if (!limits.take('message', pid)) return fail('Slow down');
                return { reply: ok(), after: () => everyone(g, 'broadcast_message', { party_id: g.gid, from_player_id: pid, content }, pid) };
            }
            case 'game_session_connection_info': case 'send_game_connection_info': {
                if (g.leader !== pid) return fail('Only the party leader can do that');
                const info = d.connection_info ?? d.game_session_connection_info;
                if (info === undefined || JSON.stringify(info).length > 4096) return fail('Missing connection_info');
                return { reply: ok(), after: () => everyone(g, 'game_session_connection_info', { party_id: g.gid, from_player_id: pid, connection_info: info }, pid) };
            }
            case 'matchmaking_started': case 'matchmaking_stopped': {
                if (g.leader !== pid) return fail('Only the party leader can do that');
                const note = event === 'matchmaking_started'
                    ? { matchmaking_config: text(d.matchmaking_config, 128) ?? '', ticket_id: text(d.ticket_id) ?? '', restricted_game_code: text(d.restricted_game_code) ?? '' }
                    : {};
                return { reply: ok(), after: () => everyone(g, event, note, pid) };
            }
            case 'request_join_party': case 'join_party_requested': {
                const t = groups.get(text(d.party_id));
                if (!t || members(t).includes(pid)) return fail('Party not found');
                return { reply: ok(), after: () => realtime.push(t.leader, '/party', 'join_requested', { party_id: t.gid, player_id: pid, player_name: store.player(pid)?.name ?? '' }) };
            }
            default:
                return fail('Unimplemented event');
        }
    }

    // A player whose every game link closed for good: free their seat so friends can re-invite them.
    function forget(pid) { if (groupOf(pid) && members(groupOf(pid)).length > 1) leave(pid); }

    log('info', 'parties ready');
    return { greet, handle, groupOf, members, forget, onChange(fn) { changed = fn; }, flush: () => saver.flush() };
}
