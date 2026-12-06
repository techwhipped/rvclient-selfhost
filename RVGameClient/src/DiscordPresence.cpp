#include "pch.h"
#include "DiscordPresence.h"
#include "Voice.h"      // VoiceConfig::ReadLine, VoiceBridge::GameServer
#include "Logger.h"

#include <atomic>
#include <mutex>
#include <string>
#include <windows.h>

// Set to 1 to log the full SET_ACTIVITY JSON on every presence change - see the
// note at its use site. Off in shipping builds.
//
// BEFORE DEBUGGING PRESENCE OR JOIN, CHECK DISCORD ITSELF FIRST. Three separate
// symptoms this session looked exactly like client bugs and were not:
//
//   1. Artwork never appearing            -> Discord's asset cache.
//   2. "This invite has expired"          -> Discord's activity cache. A restart
//                                            fixed it; two payload fields were
//                                            added chasing it, neither helped.
//   3. "Launch Game" instead of "Join",   -> Discord's ACTIVITY PRIVACY settings
//      or a Join button that did nothing     (User Settings > Activity Privacy).
//                                            Nothing in the payload can override
//                                            them, and they are per-user, so one
//                                            machine works while another does not.
//
// The tell for all three is the same: Discord ACCEPTS every frame (no ERROR
// reply, flags:3 echoed back) and yet the UI does not behave. When the payload is
// provably accepted, the fault is in Discord's state or settings - not here.
// Restarting Discord and checking Activity Privacy costs a minute and rules out
// the overwhelmingly likely cause.
#define RVCLIENT_DISCORD_PAYLOAD_LOG 0

using std::string;

namespace
{
    // ---- cached game state, written by the GAME thread, read by our thread ----
    std::atomic<int>  gModeType{ 0 };
    std::atomic<int>  gTeamMode{ 0 };
    std::atomic<bool> gInMatch{ false };

    std::atomic<bool> gRunning{ false };
    HANDLE            gThread = nullptr;
    HANDLE            gPipe   = INVALID_HANDLE_VALUE;

    // Whether ACTIVITY_JOIN is subscribed on the CURRENT connection. Reset on every
    // (re)connect, because a subscription belongs to a pipe - a reconnect starts
    // over and must subscribe again or Join goes quiet after Discord restarts.
    bool gSubscribed = false;

    // Distinguishes one stint in a match from the next, so the Discord party id
    // changes every time the player re-enters a game.
    //
    // Discord records which party ids a user has joined and will not offer Join
    // for one it thinks they are already in. With a party id derived only from the
    // server address, that id never changed - so leaving a match and coming back
    // left the invite reading "already joined" with no way to rejoin.
    //
    // Regenerated on each menus -> in-match transition (see SendPresence), NOT on
    // every publish: it has to stay fixed for the whole stint, or every presence
    // update would look like a brand new party to Discord and to anyone reading
    // the profile.
    unsigned long long gSessionTag = 0;

    string gAppId;
    // PRIVATE vs PUBLIC - one switch, because these two things must never disagree.
    //
    // Showing the server address and offering a Join button are the same decision:
    // a Join button IS the address, handed to anyone who can see your profile. So
    // rather than two settings that could be set inconsistently (address hidden but
    // join enabled would leak it anyway), there is a single mode:
    //
    //   discord_server_visibility=private   (default)
    //       Nothing about the server is published. Presence shows the mode and
    //       "Private Server" - no address, no Join button. Someone reading your
    //       profile learns you are playing, not where.
    //
    //   discord_server_visibility=public
    //       The address is shown AND a Join button appears, so friends can drop
    //       into your server in one click.
    //
    // Defaulting to private is deliberate: presence is visible to a user's entire
    // friends list, and publishing a private server's address is not something to
    // opt people into silently. Going public is a choice the server owner makes.
    bool   gPublicServer = false;

    // Live on/off from the launcher. Separate from gRunning (which tracks whether
    // the thread exists) so the feature can be switched off without tearing the
    // thread down and back up.
    std::atomic<bool> gEnabled{ true };

    // Set when a setting changes, to make the next tick publish even if the text is
    // identical. Without it the "only send on change" guard would swallow the update
    // and a toggle would appear to do nothing until the game mode happened to change.
    std::atomic<bool> gForceResend{ false };

    // Wakes the presence thread out of its 5s sleep.
    //
    // Polling alone loses fast changes entirely. The thread samples the server
    // address once per tick, so two switches inside one sleep window look like no
    // change at all: measured live, a switch away and back within 1.4s produced no
    // republish, and the profile kept showing the old server for 25 seconds until
    // some unrelated change happened to trigger one.
    //
    // Signalling this on a server change makes the update immediate rather than
    // "within five seconds, if it is still different by then".
    HANDLE gWakeEvent = nullptr;

    // The server's NAME as the launcher looked it up in the server list ("a live server"),
    // with the address it belongs to. Presence shows the name, never the address; a name
    // for a different address than the one the game is on now is stale and not used.
    std::mutex gNameMx;
    string     gNameAddr, gNameText;

    string ServerNameFor(const string& addr)
    {
        std::lock_guard<std::mutex> lk(gNameMx);
        return (!addr.empty() && addr == gNameAddr) ? gNameText : string();
    }

    void DLog(const string& s) { RVLog::Line("DISCORD", s); }

    // The Discord application id ships EMBEDDED in the DLL, XOR-scrambled, exactly
    // the same way the ODIN voice access key does (see DecodeEmbeddedAccessKey in
    // Voice.cpp - same technique, same reasoning, different pad).
    //
    // Why bother for an "app id": on its own it is not a secret the way the voice
    // key is - it identifies the application rather than authorising anything. But
    // shipping it as a plain string in the binary or, worse, in a config file in the
    // game folder invites someone to lift it and publish presence that looks like it
    // came from RVClient. Scrambling it costs nothing and keeps it out of a strings
    // dump, which is the same bar the voice key is held to.
    //
    // As with the voice key, a config line still overrides this, so the id can be
    // changed without a rebuild:  discord_app_id=<id>
    //
    // TO FILL IN: replace the placeholder below with the scrambled bytes for your
    // application id. Generate them with the same pad string used here - the helper
    // in tools/ (or any XOR of id[i] ^ pad[i % padLen]) produces them. Leaving it
    // empty is SAFE: the feature simply stays dormant until an id is supplied.
    string DecodeEmbeddedAppId() { return string(); }

    // ---- tiny JSON string escaper -------------------------------------------
    // Presence strings are player/server derived, so they must not be able to
    // break the frame by containing a quote or backslash.
    string JsonEscape(const string& in)
    {
        string out;
        out.reserve(in.size() + 8);
        for (char c : in)
        {
            switch (c)
            {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                // Drop control characters rather than emitting raw bytes.
                if ((unsigned char)c >= 0x20) out += c;
                break;
            }
        }
        return out;
    }

    // ---- Discord IPC framing -------------------------------------------------
    // Every message is: int32 opcode, int32 length, then the JSON payload.
    // op 0 = HANDSHAKE, op 1 = FRAME.
    bool SendFrame(int op, const string& payload)
    {
        if (gPipe == INVALID_HANDLE_VALUE)
            return false;

        std::vector<char> buf(8 + payload.size());
        const int32_t opcode = op;
        const int32_t len    = (int32_t)payload.size();
        memcpy(buf.data(),     &opcode, 4);
        memcpy(buf.data() + 4, &len,    4);
        memcpy(buf.data() + 8, payload.data(), payload.size());

        DWORD wrote = 0;
        return WriteFile(gPipe, buf.data(), (DWORD)buf.size(), &wrote, nullptr) != FALSE;
    }

    bool TryConnect()
    {
        if (gPipe != INVALID_HANDLE_VALUE)
            return true;

        // Discord exposes up to 10 pipes (0-9) when several clients are installed
        // (stable / PTB / canary). Try each; the first that opens is the live one.
        for (int i = 0; i < 10; ++i)
        {
            char name[64];
            _snprintf_s(name, sizeof(name), _TRUNCATE, "\\\\.\\pipe\\discord-ipc-%d", i);

            HANDLE h = CreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                   OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE)
                continue;

            gPipe = h;
            // HANDSHAKE must be the first frame or Discord closes the pipe.
            const string hs = "{\"v\":1,\"client_id\":\"" + JsonEscape(gAppId) + "\"}";
            if (!SendFrame(0, hs))
            {
                CloseHandle(gPipe);
                gPipe = INVALID_HANDLE_VALUE;
                continue;
            }

            // NOT subscribed here. Discord ignores commands sent before the
            // handshake has completed, and the handshake is not complete when
            // SendFrame returns - it is complete when Discord's DISPATCH/READY
            // reply comes back. Firing SUBSCRIBE immediately after the handshake
            // frame (which is what this did) meant the subscription was silently
            // dropped: presence published perfectly, the Join button appeared,
            // and clicking it did nothing at all, because Discord had nobody
            // registered to receive ACTIVITY_JOIN.
            //
            // PumpIncoming sends it once the READY reply actually lands.
            gSubscribed = false;

            DLog("connected to Discord (pipe " + std::to_string(i) + ")");
            return true;
        }
        return false;
    }

    void Disconnect()
    {
        if (gPipe != INVALID_HANDLE_VALUE)
        {
            CloseHandle(gPipe);
            gPipe = INVALID_HANDLE_VALUE;
        }
    }

    // ---- what to display -----------------------------------------------------
    // Mirrors the names the in-game diagnostic already used, so what a player sees
    // on their profile matches what the logs call it.
    //   CurrentGameModeType: 0 None, 1 BR, 2 Playground, 3 Deathmatch, 4 Snowball, 5 CTF
    string ModeLabel(int mode)
    {
        switch (mode)
        {
        case 1: return "Battle Royale";
        case 2: return "Playground";
        case 3: return "Deathmatch";
        case 4: return "Snowball Fight";
        case 5: return "Capture the Flag";
        default: return "";
        }
    }

    //   CurrentTeamMode: 1 Solo, 2 Duo, 3 Trio, 4 Quad
    string TeamLabel(int team)
    {
        switch (team)
        {
        case 1: return "Solo";
        case 2: return "Duos";
        case 3: return "Trios";
        case 4: return "Quads";
        default: return "";
        }
    }

    // Where to send people who see the presence and want the mod. Not a link -
    // Discord does not linkify presence text - so it is written as something
    // short enough to read off a profile and type.
    const char   kSite[]        = "rVclient";
    const char   kSiteSuffix[]  = "";
    const size_t kSiteSuffixLen = sizeof(kSiteSuffix) - 1;

    // Discord truncates the state line around 128 chars; staying well under keeps
    // the useful part (mode, team, address) visible rather than pushing it into an
    // ellipsis to make room for the site.
    const size_t kMaxStateLen = 60;

    // The two presence lines. `details` is the bold first line, `state` the second.
    void BuildPresenceText(string& details, string& state)
    {
        const int  mode   = gModeType.load();
        const int  team   = gTeamMode.load();
        const bool inGame = gInMatch.load();

        const string modeName = ModeLabel(mode);

        if (!inGame || modeName.empty())
        {
            details = "In the Menus";
            // Nothing competing for this line in the menus, so the site gets it
            // outright rather than as a suffix.
            state = kSite;
            return;
        }

        details = modeName;

        // Team size only means something in BR - Playground is always free-roam,
        // so appending "Solo" there would be noise rather than information.
        const string teamName = (mode == 1) ? TeamLabel(team) : string();

        // Server NAME from the launcher's server list ("on a live server") - never the
        // ip:port, which used to show here in public mode. A listed server's name says
        // nothing private, so it shows in both modes; an unlisted one (a private server)
        // stays "Private Server". The address only travels in the Join secret (public).
        string server;
        const string name = ServerNameFor(VoiceBridge::GameServer());
        if (!name.empty())
            server = "on " + name;

        if (!teamName.empty() && !server.empty()) state = teamName + " - " + server;
        else if (!teamName.empty())               state = teamName;
        else if (!server.empty())                 state = server;
        else                                      state = "Private Server";

        // Point people at the site in the text itself.
        //
        // This has to live in the TEXT rather than in a proper button: Discord
        // rejects an activity that carries both secrets and buttons outright -
        // "secrets cannot currently be sent with buttons" (error 5005), which
        // would leave the whole presence blank rather than degrading. So the Join
        // button and a clickable link cannot coexist, and Join is the more useful
        // of the two.
        //
        // Only appended when the line has room. On a public BR server `state` is
        // already carrying team size AND the address, and crowding a third thing
        // in makes all of it harder to read - the site also appears in the logo's
        // hover text on every single presence, so nothing is lost by skipping it
        // here.
        if (state.size() + kSiteSuffixLen <= kMaxStateLen)
            state += kSiteSuffix;
    }

    void SendPresence()
    {
        string details, state;
        BuildPresenceText(details, state);

        // Only talk to Discord when something actually changed. It rate-limits
        // updates and silently drops the extras, so resending identical text every
        // tick would be pure waste.
        // The SERVER ADDRESS is part of the change test, not just the visible text.
        //
        // In private mode the address never appears in details/state, so switching
        // from one server to another produces identical text - and this guard would
        // swallow the update. The payload still carries the address in the party id
        // and the join secret, so it would keep advertising the OLD server: a friend
        // clicking Join would be sent somewhere the player is no longer playing.
        //
        // Comparing the address as well means a switch always republishes, whether
        // or not the player has made their server public.
        //
        // IN-MATCH is compared for the same reason: it decides whether a party is
        // published at all, so a change in it must reach Discord even if the text
        // happened to come out the same. Today the text does change ("In the Menus"
        // vs the mode name), so this is belt-and-braces - but the party gate must
        // not silently depend on that coincidence, or leaving a match could leave a
        // stale joinable party advertised behind you.
        static string s_LastDetails, s_LastState, s_LastServer;
        static int    s_LastInGame = -1;   // -1 = nothing published yet
        const string  serverNow = VoiceBridge::GameServer();
        const int     inGameNow = gInMatch.load() ? 1 : 0;

        // A new stint in a match = a new party, so Discord has no record of this
        // player having joined it and offers Join again.
        //
        // Keyed on the menus -> in-match EDGE rather than on every publish: the tag
        // must hold for the whole stint. Regenerating it per update would make each
        // presence change look like a different party.
        //
        // A server switch counts as a new stint too - it is a different session by
        // any reasonable reading, and it keeps the id honest when the address in it
        // changes.
        if ((inGameNow == 1 && s_LastInGame != 1) ||
            (inGameNow == 1 && serverNow != s_LastServer))
        {
            gSessionTag = GetTickCount64();
            DLog("new match session - party id refreshed so Join is offered again");
        }

        const bool forced = gForceResend.exchange(false);
        if (!forced &&
            details == s_LastDetails &&
            state   == s_LastState &&
            serverNow == s_LastServer &&
            inGameNow == s_LastInGame)
            return;

        if (serverNow != s_LastServer && !s_LastServer.empty())
            DLog("server changed - republishing presence (join target updated)");

        s_LastDetails = details;
        s_LastState   = state;
        s_LastServer  = serverNow;
        s_LastInGame  = inGameNow;

        // A stable start timestamp makes Discord show a live "elapsed" counter.
        static const long long startedAt = (long long)time(nullptr);

        string payload =
            "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":" + std::to_string((int)GetCurrentProcessId()) +
            ",\"activity\":{"
            "\"details\":\"" + JsonEscape(details) + "\"";

        if (!state.empty())
            payload += ",\"state\":\"" + JsonEscape(state) + "\"";

        // Artwork. large_image is the RVClient logo (always shown); small_image is a
        // little badge in its corner saying which mode you are in, so someone
        // glancing at your profile sees "Battle Royale" without reading the text.
        //
        // These keys must match the asset names uploaded under the Discord
        // application's Rich Presence > Art Assets. If a key is missing there,
        // Discord just omits that image - it does not error - so a partial upload
        // degrades quietly rather than breaking presence.
        // In the MENUS the large logo is shown on its own - no mode badge.
        //
        // The badge is gated on gInMatch as well as the mode value, not the mode
        // alone. BuildPresenceText above already treats "not in a game" as the
        // menus regardless of what CurrentGameModeType happens to read, and the two
        // must agree: keying the badge off the mode by itself meant a stale mode
        // value left over from the last match could paint a "BR" badge next to text
        // that says "In the Menus". Reading the same two inputs keeps the picture
        // and the words describing the same thing.
        const int  mode   = gModeType.load();
        const bool inGame = gInMatch.load();
        string smallKey;
        if (inGame)
        {
            switch (mode)
            {
            case 1: smallKey = "mode_br";         break;
            case 2: smallKey = "mode_playground"; break;
            case 3: smallKey = "mode_deathmatch"; break;
            case 4: smallKey = "mode_snowball";   break;
            default: break;   // unknown mode - logo only
            }
        }

        // large_image is ALWAYS the RVClient logo, in every state including the
        // menus - it is the app's identity on the profile, not a per-mode picture.
        //
        // large_text is what shows on hover, and it always carries the site. This
        // is the one place the address is guaranteed to appear: the state line has
        // to give way to team size and the server address when those are present,
        // whereas nothing else competes for the tooltip.
        string assets = "\"large_image\":\"logo\",\"large_text\":\"" +
                        JsonEscape((inGame ? "RVClient - " + details : string("RVClient")) +
                                   " - " + kSite) + "\"";
        if (!smallKey.empty())
            assets += ",\"small_image\":\"" + smallKey + "\",\"small_text\":\"" +
                      JsonEscape(details) + "\"";

        payload +=
            ",\"timestamps\":{\"start\":" + std::to_string(startedAt) + "}"
            ",\"assets\":{" + assets + "}";

        // JOIN BUTTON - public servers only.
        //
        // Discord shows a "Join" button when the activity carries BOTH a party
        // (with an id and a size that is not full) and secrets.join. Clicking it
        // sends the secret back to whoever is running the app; we put the server
        // address in the secret and connect to it - see the ACTIVITY_JOIN handler.
        //
        // This is gated on gPublicServer for the reason in that variable's comment:
        // the join secret IS the server address. Offering the button on a private
        // server would hand out the very thing "private" is supposed to withhold,
        // regardless of what the text says.
        //
        // The party id is the address PLUS a per-session suffix (see gSessionTag).
        //
        // The address alone was the obvious choice - everyone on one server shares
        // one party, so Discord groups them instead of showing separate lobbies -
        // but it made the id permanent, and Discord remembers which parties a user
        // has already joined BY ID. Leave a match and come back and the id is
        // identical, so Discord still considers you a member: the invite reads as
        // already joined and there is no way to rejoin.
        //
        // A per-session suffix makes each stint its own party. Rejoining produces
        // an id Discord has never seen, so the invite is fresh every time. The
        // grouping loss is real but minor - players in one match still share an id
        // for as long as that match lasts, which is the window that matters.
        //
        // ALSO gated on actually being in a match (inGame), not just on knowing a
        // server address. A party is a claim that there is a live session to join,
        // and Discord acts on that claim immediately: publishing one while the
        // player sits in the menus made Discord announce "joined the party" to the
        // channel when nothing had been joined at all. The address is known as soon
        // as the launcher connects, which is long before the player is in a mode -
        // so the address alone is not evidence of a session.
        //
        // This is the same pairing BuildPresenceText uses for its text and the mode
        // badge: inGame decides whether there is a session, the mode says which. The
        // party has to agree with them, or the profile advertises a lobby while the
        // words next to it say "In the Menus".
        //
        // NOT in Battle Royale (mode 1): Solos/Duos/Trios/Squads servers refuse anyone
        // matchmaking didn't place there, so a Join to one could only fail. Friends
        // join a BR player through the party instead.
        if (gPublicServer && inGame && mode != 1)
        {
            const string addr = VoiceBridge::GameServer();
            if (!addr.empty())
            {
                // Party size is nominal: this build has no way to ask the server how
                // many players are connected, so a fixed "1 of 8" is used purely to
                // satisfy Discord's requirement that a joinable party not be full.
                // It is not a real player count and is deliberately not presented as
                // one anywhere in the UI.
                //
                // instance:true marks this as a live, joinable session rather than a
                // general "playing this app" status. Measured against the real IPC
                // pipe: without it Discord echoes flags:2, with it flags:3 - the
                // INSTANCE bit. That is the only field here that changes anything.
                //
                // A "privacy":1 was once sent inside the party object too, on the
                // theory that a party defaults to private and Join therefore needed
                // it. That was wrong and it has been removed: Discord strips the
                // field entirely, echoing back a party identical to one sent without
                // it. It never did anything, in either direction.
                //
                // The pair that actually produces a Join button is party + secrets.
                //
                // The session tag is what makes a rejoin work - see gSessionTag.
                // The join SECRET stays the bare address: it is what the receiving
                // client connects to, and it must not carry the tag.
                payload +=
                    ",\"party\":{\"id\":\"rv-" + JsonEscape(addr) + "-" +
                    std::to_string(gSessionTag) + "\""
                    ",\"size\":[1,8]}"
                    ",\"secrets\":{\"join\":\"" + JsonEscape(addr) + "\"}"
                    ",\"instance\":true";
            }
        }

        payload += "}},\"nonce\":\"" + std::to_string(GetTickCount64()) + "\"}";

        if (!SendFrame(1, payload))
        {
            DLog("presence write failed - Discord likely closed; will reconnect");
            Disconnect();
            return;
        }
        DLog("presence: " + details + (state.empty() ? "" : " | " + state));

        // Full-payload logging lives behind this switch rather than being deleted.
        // It was what settled "is our JSON wrong, or is Discord caching?" in one
        // read - the payload was provably correct, so the missing artwork had to be
        // Discord's asset cache. Worth keeping for the next time presence looks
        // wrong; off by default so the log stays readable.
#if RVCLIENT_DISCORD_PAYLOAD_LOG
        DLog("payload: " + payload);
#endif
    }

    // A join address waiting to be acted on, set by the presence thread and consumed
    // by the GAME thread.
    //
    // The connect itself must not happen here: issuing a console command means
    // touching UObjects, and doing that from a background thread is what corrupted
    // the heap when the voice threads tried it. So this only parks the address; the
    // game thread picks it up on its next tick (see DiscordPresence::TickGameThread,
    // called from LoadingHookDetour).
    std::mutex  gJoinMx;
    string      gPendingJoin;

    void RequestJoinServer(const string& addr)
    {
        std::lock_guard<std::mutex> lk(gJoinMx);
        gPendingJoin = addr;
    }

    // Drain anything Discord has sent us and act on a join request.
    //
    // The pipe is opened in blocking mode, so this PEEKS first and only reads when
    // bytes are actually waiting - otherwise the thread would stall here and stop
    // publishing presence.
    void PumpIncoming()
    {
        if (gPipe == INVALID_HANDLE_VALUE)
            return;

        for (;;)
        {
            DWORD avail = 0;
            if (!PeekNamedPipe(gPipe, nullptr, 0, nullptr, &avail, nullptr))
            {
                Disconnect();
                return;
            }
            if (avail < 8)
                return;                       // no complete frame header yet

            char header[8] = {};
            DWORD got = 0;
            if (!ReadFile(gPipe, header, 8, &got, nullptr) || got != 8)
            {
                Disconnect();
                return;
            }
            int32_t op = 0, len = 0;
            memcpy(&op,  header,     4);
            memcpy(&len, header + 4, 4);
            if (len < 0 || len > 64 * 1024)   // sanity: never trust a length blindly
            {
                Disconnect();
                return;
            }

            string body;
            body.resize((size_t)len);
            if (len > 0)
            {
                DWORD readTotal = 0;
                while (readTotal < (DWORD)len)
                {
                    DWORD r = 0;
                    if (!ReadFile(gPipe, &body[readTotal], (DWORD)len - readTotal, &r, nullptr) || r == 0)
                    {
                        Disconnect();
                        return;
                    }
                    readTotal += r;
                }
            }

            // Surface anything Discord reports as an error. These were being
            // discarded silently along with the routine acks, which meant a rejected
            // payload looked identical to a working one from our side - the only
            // symptom being artwork that never appeared.
            if (body.find("\"evt\":\"ERROR\"") != string::npos ||
                body.find("\"code\":") != string::npos)
            {
                DLog("discord replied: " + body.substr(0, 400));
            }

            // The handshake reply. THIS is when the connection is actually usable -
            // anything sent before it arrives is discarded by Discord, which is why
            // the SUBSCRIBE lives here rather than next to the handshake frame.
            if (!gSubscribed && body.find("\"evt\":\"READY\"") != string::npos)
            {
                gSubscribed = true;
                SendFrame(1,
                    "{\"cmd\":\"SUBSCRIBE\",\"evt\":\"ACTIVITY_JOIN\",\"nonce\":\"sub-join\"}");
                DLog("handshake complete - subscribed to ACTIVITY_JOIN");
                // The first SET_ACTIVITY goes out right after the pipe connects -
                // BEFORE this READY - and Discord discards it. Presence is only
                // re-sent on a change, so a player who stayed in the menus never
                // showed anything (this PC: READY arrived 5s after connect).
                // Re-publish the current presence now that it will be accepted.
                gForceResend.store(true);
                if (gWakeEvent) SetEvent(gWakeEvent);
            }

            // Confirms the subscription took. Worth logging: without it, a Join
            // button that does nothing gives no clue whether Discord ever accepted
            // the subscription - the exact hole that hid this bug.
            if (body.find("\"sub-join\"") != string::npos)
                DLog("subscribe ack: " + body.substr(0, 200));

            // We only care about one event. Everything else (handshake ack,
            // subscribe ack, rate-limit notices) is ignored on purpose.
            if (body.find("\"ACTIVITY_JOIN\"") == string::npos)
                continue;

            // {"evt":"ACTIVITY_JOIN","data":{"secret":"<host:port>"}}
            const size_t k = body.find("\"secret\"");
            if (k == string::npos)
                continue;
            size_t v = body.find('"', body.find(':', k) + 1);
            if (v == string::npos)
                continue;
            const size_t vEnd = body.find('"', v + 1);
            if (vEnd == string::npos || vEnd <= v + 1)
                continue;

            const string addr = body.substr(v + 1, vEnd - v - 1);

            // Only ever accept something that looks like an address. The secret
            // arrives from outside this process, so it is treated as untrusted
            // input: anything that is not host:port is dropped rather than handed
            // to a console command.
            const bool looksLikeAddress =
                !addr.empty() && addr.size() < 128 &&
                addr.find(':') != string::npos &&
                addr.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyz"
                                       "ABCDEFGHIJKLMNOPQRSTUVWXYZ.-:") == string::npos;
            if (!looksLikeAddress)
            {
                DLog("join request ignored - secret did not look like host:port");
                continue;
            }

            DLog("join requested -> " + addr);
            RequestJoinServer(addr);
        }
    }

    DWORD WINAPI PresenceThread(LPVOID)
    {
        // Deliberately slow. Discord throttles to ~1 update / 15s, and this feature
        // must never be a source of load - see the header comment.
        const DWORD kTickMs = 5000;

        while (gRunning.load())
        {
            if (!TryConnect())
            {
                // Discord not running (or not installed). Not an error - wait and
                // try again. Costs one CreateFile attempt per 15s.
                Sleep(15000);
                continue;
            }

            // Still pump incoming while disabled so a Join click from a friend is
            // not silently dropped, but publish nothing about ourselves.
            if (gEnabled.load())
                SendPresence();
            PumpIncoming();

            // Interruptible sleep. A plain Sleep here means the server address is
            // only ever sampled every 5s, so a switch away and back inside one tick
            // is invisible and the profile keeps advertising the old server. Waiting
            // on the event lets SetGameServer publish the change the moment it
            // happens, while still falling through on the timeout for everything
            // else (mode changes, reconnects, incoming joins).
            if (gWakeEvent)
                WaitForSingleObject(gWakeEvent, kTickMs);
            else
                Sleep(kTickMs);
        }

        Disconnect();
        return 0;
    }
}

namespace DiscordPresence
{
    void SetEnabled(bool enabled)
    {
        VoiceConfig::WriteLine("discord_presence", enabled ? "1" : "0");

        if (!enabled)
        {
            // Clear the activity before dropping the connection, otherwise Discord
            // keeps showing the last presence until the process exits - which looks
            // exactly like the toggle did nothing.
            if (gPipe != INVALID_HANDLE_VALUE)
            {
                SendFrame(1, "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":" +
                             std::to_string((int)GetCurrentProcessId()) +
                             "},\"nonce\":\"clear\"}");
            }
            gEnabled.store(false);
            DLog("disabled from the launcher - presence cleared");
            return;
        }

        gEnabled.store(true);
        // Force the next tick to publish even if the text is unchanged, so turning
        // it back on reappears immediately instead of waiting for a mode change.
        gForceResend.store(true);

        // Start the thread if it was never started (e.g. the setting was off at
        // launch). Start() is idempotent, so calling it again is safe.
        Start();
        DLog("enabled from the launcher");
    }

    void SetPublicServer(bool isPublic)
    {
        gPublicServer = isPublic;
        VoiceConfig::WriteLine("discord_server_visibility", isPublic ? "public" : "private");
        // The join button and address are part of the payload, so the change only
        // shows once we resend - do that on the next tick rather than waiting for
        // the text to happen to change.
        gForceResend.store(true);
        DLog(string("visibility set from the launcher -> ") +
             (isPublic ? "public (address + Join button)" : "private (nothing published)"));
    }

    bool IsEnabled()      { return gEnabled.load(); }
    bool IsPublicServer() { return gPublicServer; }

    std::string TakePendingJoin()
    {
        std::lock_guard<std::mutex> lk(gJoinMx);
        if (gPendingJoin.empty())
            return string();
        string addr;
        addr.swap(gPendingJoin);   // consume - a join is acted on once, not every tick
        return addr;
    }

    void QueueJoin(const std::string& addr)
    {
        // Validated exactly like a secret arriving from Discord. The address comes
        // from a URL someone clicked, so it is untrusted input on its way to a
        // console command - anything that is not host:port is dropped rather than
        // executed.
        //
        // A trailing "?key=value" option block is permitted so the launcher can
        // pass party/group metadata to the server (e.g. ?PartyId=...). The option
        // block is validated as a printable, pipe-free, whitespace-free string so
        // it cannot smuggle a second console command through the "open ..." line.
        string hostPort = addr;
        string options;
        size_t qpos = addr.find('?');
        if (qpos != string::npos)
        {
            hostPort = addr.substr(0, qpos);
            options  = addr.substr(qpos);   // includes the '?'
        }
        const bool looksLikeAddress =
            !hostPort.empty() && hostPort.size() < 128 &&
            hostPort.find(':') != string::npos &&
            hostPort.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyz"
                                        "ABCDEFGHIJKLMNOPQRSTUVWXYZ.-:[]") == string::npos;   // [ ] = IPv6 literal
        const bool looksLikeOptions =
            options.empty() ||
            (options.size() < 256 &&
             options.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyz"
                                       "ABCDEFGHIJKLMNOPQRSTUVWXYZ.-?=_&%"
                                       ) == string::npos &&
             options.find('|') == string::npos &&
             options.find(' ') == string::npos);
        if (!looksLikeAddress || !looksLikeOptions)
        {
            DLog("launcher join ignored - address did not look like host:port");
            return;
        }

        {
            std::lock_guard<std::mutex> lk(gJoinMx);
            gPendingJoin = addr;
        }
        DLog("join queued from launcher -> " + addr);
    }

    void PublishGameState(int gameModeType, int teamMode, bool inMatch)
    {
        gModeType.store(gameModeType);
        gTeamMode.store(teamMode);
        gInMatch.store(inMatch);
    }

    void Start()
    {
        if (gRunning.load())
            return;

        // Config line first, embedded scrambled id second - same precedence the
        // voice access key uses, so the id can be rotated without a rebuild.
        gAppId = VoiceConfig::ReadLine("discord_app_id", "");
        if (gAppId.empty())
            gAppId = DecodeEmbeddedAppId();

        if (gAppId.empty())
        {
            DLog("no Discord app id (none embedded, none in config) - Rich Presence disabled");
            return;
        }

        // Master off switch, independent of whether an id is present.
        if (VoiceConfig::ReadLine("discord_presence", "1") == "0")
        {
            DLog("discord_presence=0 - Rich Presence disabled");
            return;
        }

        // private (default) | public - see the gPublicServer comment.
        // The older discord_show_server=1 is still honoured so anyone who set it
        // before this switch existed keeps the behaviour they chose.
        const string vis = VoiceConfig::ReadLine("discord_server_visibility", "private");
        gPublicServer = (vis == "public") ||
                        (VoiceConfig::ReadLine("discord_show_server", "0") == "1");

        // Auto-reset so each signal wakes the thread exactly once.
        if (!gWakeEvent)
            gWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

        gRunning.store(true);
        gThread = CreateThread(nullptr, 0, PresenceThread, nullptr, 0, nullptr);
        DLog(string("Rich Presence started (app id set, server address ") +
             (gPublicServer ? "PUBLIC - address shown, Join button on" : "PRIVATE - nothing published") + ")");
    }

    void Stop()
    {
        if (!gRunning.exchange(false))
            return;
        // Wake it so it notices gRunning went false instead of sitting out the
        // rest of its 5s wait.
        if (gWakeEvent) SetEvent(gWakeEvent);
        if (gThread)
        {
            WaitForSingleObject(gThread, 2000);
            CloseHandle(gThread);
            gThread = nullptr;
        }
        if (gWakeEvent)
        {
            CloseHandle(gWakeEvent);
            gWakeEvent = nullptr;
        }
        Disconnect();
    }

    void SetServerName(const std::string& addr, const std::string& name)
    {
        // Printable text only, kept short so the state line still fits team size + name.
        string clean;
        for (char c : name)
            if ((unsigned char)c >= 0x20 && c != '|' && clean.size() < 40) clean += c;
        {
            std::lock_guard<std::mutex> lk(gNameMx);
            if (addr == gNameAddr && clean == gNameText) return;
            gNameAddr = addr;
            gNameText = clean;
        }
        DLog("server name from the launcher: " + (clean.empty() ? string("(not listed)") : clean));
        NotifyServerChanged();
    }

    void NotifyServerChanged()
    {
        // Publish on the next loop rather than from here: this is called from
        // whichever thread noticed the change (SaveTracer's console-command hook),
        // and the presence thread owns the pipe. Handing it a flag plus a wake is
        // the whole handoff.
        gForceResend.store(true);
        if (gWakeEvent) SetEvent(gWakeEvent);
    }
}
