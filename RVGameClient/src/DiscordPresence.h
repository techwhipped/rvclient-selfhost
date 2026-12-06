#pragma once
//
// DiscordPresence - "Playing RVClient / Battle Royale - Solo" on the user's profile.
//
// DESIGN NOTES (why it is built this way)
//
//  - NO Discord SDK. Rich Presence is just JSON over a local named pipe
//    (\\.\pipe\discord-ipc-0). Using the pipe directly means nothing new to ship in
//    the release zip, no extra DLL to keep in sync, and no third-party code in the
//    injected client. Bridge.cpp already does named-pipe work in this codebase, so
//    the pattern is familiar rather than novel.
//
//  - COMPLETELY OFF THE FRAME PATH. Everything here runs on its own background
//    thread on a slow timer. Discord rate-limits presence updates to roughly one
//    per 15 seconds and silently drops the rest, so there is nothing to gain from
//    updating faster - and after the frame-rate work this session, adding anything
//    to the per-frame batch would be a step backwards.
//
//  - NEVER touches the UObject array. The thread reads only cached atomics that the
//    game thread publishes (see DiscordPresence::PublishGameState, called from the
//    same place that already feeds voice). Walking the object array off-thread is
//    what corrupted the heap previously - that mistake is not repeated here.
//
//  - FAILS SILENTLY. If Discord is not running, the pipe is absent and the thread
//    just retries slowly forever. Nothing about gameplay depends on this.
//
// SETUP: a Discord application ID is required (free, from
// discord.com/developers/applications). It controls the app name and artwork shown.
// Put it in RVVoiceConfig.txt as:
//
//     discord_app_id=123456789012345678
//
// With no id set the whole feature stays dormant and costs nothing.

#include <string>

namespace DiscordPresence
{
    // Start the background thread. Safe to call when disabled/unconfigured - it
    // returns immediately in that case.
    void Start();

    // Stop and disconnect (called on DLL detach).
    void Stop();

    // Called from the GAME thread only, alongside the existing frontend-state
    // publish. Caches what the presence thread needs so it never has to touch the
    // object array itself.
    //   gameModeType : ASheikGameStateCommon::CurrentGameModeType
    //                  0 None, 1 BR, 2 Playground, 3 Deathmatch, 4 Snowball, 5 CTF
    //   teamMode     : CurrentTeamMode - 1 Solo, 2 Duo, 3 Trio, 4 Quad
    //   inMatch      : true when a real game state exists (not the frontend)
    void PublishGameState(int gameModeType, int teamMode, bool inMatch);

    // Called from the GAME thread each tick. If a friend clicked Join on Discord,
    // this returns the server address to connect to (once), otherwise an empty
    // string.
    //
    // Split this way on purpose: the presence thread receives the join event but
    // must not act on it - connecting means issuing a console command, which
    // touches UObjects, and doing that off the game thread is what corrupted the
    // heap when the voice threads tried it. The background thread parks the
    // address; the game thread performs the connect.
    std::string TakePendingJoin();

    // Queue a join from somewhere other than Discord's own ACTIVITY_JOIN event -
    // currently the launcher, which forwards an rvclient://host:port link the user
    // clicked outside the game.
    //
    // Goes through the SAME pending-join slot as a Discord join rather than running
    // the console command directly, for the reason above: the caller is a pipe
    // thread, and issuing "open ..." off the game thread touches UObjects. Parking
    // it here means the existing game-thread tick performs the connect, so both
    // routes share one proven path instead of two that can drift apart.
    void QueueJoin(const std::string& addr);

    // Tell presence the game server changed, so it republishes immediately.
    //
    // The presence thread polls every 5s, which means a change that happens and
    // reverts inside one tick is never seen: a switch away and back within 1.4s
    // left the profile advertising the old server for 25 seconds. Signalling here
    // makes the update immediate instead of "eventually, if it still differs".
    void NotifyServerChanged();

    // The launcher's name for the server at `addr` (SRVNAME bridge line), shown in the
    // presence instead of the address. Empty name = not in the server list.
    void SetServerName(const std::string& addr, const std::string& name);

    // ---- live settings, driven from the launcher's Settings page --------------
    // Both persist to RVVoiceConfig.txt so the choice survives a restart, and both
    // take effect immediately - no relaunch needed.

    // Turn Rich Presence on or off while the game is running. Turning it off clears
    // the presence from Discord straight away rather than leaving a stale entry.
    void SetEnabled(bool enabled);

    // true  = public: server address shown AND a Join button offered.
    // false = private: neither. See the note in the .cpp - these are one decision
    //         because a Join button IS the address.
    void SetPublicServer(bool isPublic);

    bool IsEnabled();
    bool IsPublicServer();
}
