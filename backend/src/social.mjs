// Friends and blocks, shared by the game and the launcher: one set of friendships, told to both sides.
import { fail, ok } from './http.mjs';

const MAX_FRIENDS = 300, MAX_OUTGOING = 50;

export function makeSocial({ store, realtime, limits }) {
    let launcherNotify = () => {};   // (pid) -> push fresh friend sets to that player's launcher(s)

    const account = p => ({ id: p.pid, cozmo_id: p.pid, username: p.name, dev_name: p.name, eas_name: p.name,
        display_name: p.name, online: realtime.online(p.pid) });

    function tellBoth(a, b, eventA, dataA, eventB, dataB) {
        if (eventA) realtime.push(a, '/friends', eventA, dataA);
        if (eventB) realtime.push(b, '/friends', eventB, dataB);
        for (const pid of [a, b]) realtime.push(pid, '/friends', 'friends_list_updated', {});
        launcherNotify(a); launcherNotify(b);
    }

    return {
        account,
        onLauncherChange(fn) { launcherNotify = fn; },
        friendsView(pid) {
            const get = id => store.player(id);
            return {
                friends: store.friendsOf(pid).map(get).filter(Boolean).map(account),
                sent_requests: store.requestsFrom(pid).map(get).filter(Boolean).map(account),
                received_requests: store.requestsTo(pid).map(get).filter(Boolean).map(account),
            };
        },
        request(from, to) {
            if (!to || to.pid === from.pid) return fail('Unknown player');
            if (!limits.take('friendRequest', from.pid)) return fail('Too many friend requests - try again later');
            if (store.areFriends(from.pid, to.pid)) return ok({ status: 'accepted' });
            if (store.blocksOf(to.pid).includes(from.pid)) return ok({ status: 'pending' });   // silently ignored
            if (store.friendsOf(from.pid).length >= MAX_FRIENDS) return fail('Friend list is full');
            // A request back to someone who already asked = accept.
            if (store.hasRequest(to.pid, from.pid)) { store.befriend(from.pid, to.pid); tellBoth(from.pid, to.pid, null, null, null, null); return ok({ status: 'accepted' }); }
            if (store.countRequestsFrom(from.pid) >= MAX_OUTGOING) return fail('Too many open friend requests');
            if (store.addRequest(from.pid, to.pid)) tellBoth(from.pid, to.pid, null, null, 'friend_request_received', account(from));
            return ok({ status: 'pending' });
        },
        accept(me, other) {
            if (!other || !store.hasRequest(other.pid, me.pid)) return fail('No friend request from that player');
            store.befriend(me.pid, other.pid);
            tellBoth(me.pid, other.pid, null, null, null, null);
            return ok({ status: 'accepted' });
        },
        decline(me, other) {
            if (!other) return fail('Unknown player');
            store.dropRequest(other.pid, me.pid);
            tellBoth(me.pid, other.pid, null, null, null, null);
            return ok();
        },
        remove(me, other) {
            if (!other || !store.areFriends(me.pid, other.pid)) return fail('Not friends');
            store.unfriend(me.pid, other.pid);
            tellBoth(me.pid, other.pid, 'friend_removed', { player_id: other.pid }, 'friend_removed', { player_id: me.pid });
            return ok();
        },
        presenceToFriends(pid, data) { for (const f of store.friendsOf(pid)) realtime.push(f, '/friends', 'presence_updated', data); },
    };
}
