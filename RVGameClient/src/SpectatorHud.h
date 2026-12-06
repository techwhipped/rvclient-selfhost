#pragma once
#include <string>
#include <vector>

// SpectatorHud.h - the HUD of the player a moderator spectates (admin panel "Spectate in game").
// The game builds its HUD from the viewer's own character and a spectator has none, so the server sends
// the watched player's HUD data 4x/sec as ClientMessage text ("RVSPEC|H|..." + "RVSPEC|F|<feed line>",
// Server.dll SpectatorHudTick). This draws it over the game, laid out like the game's HUD: health /
// stamina / superstar bottom left, the item slots, the special move card bottom right, the knockout feed
// top left - and no controls list. Click-through; shown while that data keeps arriving (also when another
// window is active - hidden only while the game is minimised), windowed or fullscreen.
namespace SpectatorHud
{
    // One "RVSPEC|..." line from the server. Thread-safe (called on the game thread).
    void OnLine(const std::string& line);
    // A replay is playing (PatchClient: ReplayHudTick). There is no server to send HUD data in a replay -
    // the game's own HUD is up for whoever the camera is on - so this shows the one thing the player
    // cannot get from it: who that is, where playback is, and the keys. Both strings empty = no replay.
    void SetReplay(const std::wstring& line, const std::wstring& keys);
    // The game's own HUD is up for the watched character (PatchClient "real HUD" spectate): this overlay
    // stays hidden while that is so.
    void SetRealHud(bool on);

    // One player in the replay's own list.
    struct ReplayPlayer
    {
        std::wstring name;
        int place = 0;        // final placement, 0 = unknown
        bool watched = false; // the camera is on them
        bool out = false;     // no body in the world at this moment (knocked out, or not dropped yet)
        bool bot = false;     // in the world but not in the match record
    };
    // Everything the replay panel draws: which match it is, where playback is, and who is in it. Sent
    // from PatchClient's ReplayHudTick a few times a second; on = false takes the panel away.
    struct ReplayPanel
    {
        bool on = false;
        bool hidden = false;          // the player pressed Hide HUD - draw nothing at all
        std::wstring matchId, mode;
        std::wstring region, server;  // where it was played (backend manifest; empty = not known)
        std::wstring playedAt;        // "Oct 30, 7:38 AM" in the viewer's own time ("" = not known)
        int posSec = 0, lenSec = 0;   // lenSec 0 = the length is not known (a streamed replay)
        bool paused = false, freeCam = false;
        bool showKeys = true;         // the control list fades out once it has been read
        double speed = 1.0;
        std::vector<ReplayPlayer> players;
    };
    void SetReplayPanel(const ReplayPanel& p);

    // Is this point (game-window client coordinates) on the replay's timeline bar, and if so how far
    // along it? Lets the game hand a click straight to the replay instead of the HUD needing focus.
    bool ReplayTimelineHit(int x, int y, double* frac);
}
