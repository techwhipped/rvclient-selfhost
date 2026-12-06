// CustomMatch - the whole custom (restricted) match lifecycle, in one place.
//
// TWO WAYS IN, ONE STATE MACHINE
//
//   Native screen (Social > Create / Join): the game's own screen collects the code, timer and
//   mode, and the game's own handler starts matchmaking, closes its screen and travels - exactly as
//   it does for every other menu. We only (a) refuse a duplicate or invalid confirm before the
//   handler runs, and (b) hand the handler a real restricted config when its Match Mode list gave
//   it a blank one. Menus, navigation and screen lifetimes stay the game's.
//
//   Launcher / admin panel: no native screen is involved, so we call StartMatchmaking ourselves.
//
// WHAT WAS WRONG BEFORE (proven 2026-10-26 with the -RVCMSelfTest runs)
//
//   - Forcing the HUD back to its first screen and forcing a garbage collection on confirm left the
//     Create screen drawn over the lobby, broke the menu tabs, and was followed every time by a
//     double destroy in the engine's purge (on the next travel OR on quit). Opening the screen and
//     quitting without that step was clean. So the game's own screens are never navigated or
//     collected by us.
//   - The old MatchmakingConfigs injection grew a game-owned TArray with the SDK's TArray::Add,
//     which frees the engine's buffer with our CRT delete[] and leaves CRT memory and string
//     literals inside it for the engine to free later - heap corruption. Removed.
//   - The tick that drives this ran only in the frontend, so arrival in the match was never seen.
//
// It holds no engine types and calls no engine functions: PatchClient lends it the engine work
// through Install(), on the game thread.

#pragma once

#include <string>

namespace CustomMatch
{
    // Launcher: Idle -> Requested -> Starting -> Matchmaking -> Traveling -> InMatch.
    // Native screen: Idle -> Matchmaking (the game's handler starts it) -> Traveling -> InMatch.
    // Any state can fall to Failed, which reports and returns to Idle.
    enum class State
    {
        Idle,             // nothing in flight; a new request is allowed
        Requested,        // validated and accepted, waiting for the game thread
        Starting,         // StartMatchmaking is being called
        Matchmaking,      // the game accepted it; waiting for the backend to place us
        Traveling,        // the engine is travelling to the server
        InMatch,          // we arrived
        Failed,           // something went wrong; the reason is kept for the player
    };

    enum class Kind { Create, Join };

    // Where the request came from. A native request is started by the game's own handler.
    enum class Origin { NativeScreen, Launcher };

    const char* StateName(State s);

    // What PatchClient lends us. All of these run on the game thread.
    struct Hooks
    {
        // Call the game's own StartMatchmaking. True when the game accepted it.
        bool (*StartMatchmaking)(const std::string& config, const std::string& code,
                                 int joinTimer, bool openToPublic, bool create) = nullptr;

        // Is the game already matchmaking? Used to refuse overlapping requests.
        bool (*IsMatchmaking)() = nullptr;

        // Show the player a message. Wording is already player-facing.
        void (*Notice)(const std::wstring& title, const std::wstring& body) = nullptr;
    };

    void Install(const Hooks& hooks);

    // ---- entry point ---------------------------------------------------------------------
    //
    // The native screens and the launcher both call this. It validates, refuses anything that
    // would overlap or duplicate, and returns false with `why` filled in when it says no.
    // True only means accepted - not that the match exists yet. For a native request, true means
    // "let the game's own handler run"; false means "swallow this confirm".
    // `config` is updated to the config actually used (a join with none gets a valid one).
    bool Request(Kind kind, Origin origin, std::string& config, const std::string& code,
                 int joinTimer, bool openToPublic, std::string* why);

    // ---- driven by PatchClient -----------------------------------------------------------
    void Tick(unsigned long long nowMs);        // every tick; drives the state machine
    void OnTravelStarting();                    // the engine is about to Browse to the server
    void OnWorldLoaded(bool isMatchWorld);      // a world finished loading
    void OnMatchEnded();                        // back at the frontend

    // ---- for callers that need to know ---------------------------------------------------
    State Current();
    std::string CurrentCode();
    std::string CurrentConfig();
    bool Busy();                                // anything in flight

    // Give up on whatever is in flight and go back to Idle (the player backed out).
    void Cancel(const std::string& reason);
}
