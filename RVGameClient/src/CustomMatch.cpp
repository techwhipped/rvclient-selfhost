#include "pch.h"
#include "CustomMatch.h"
#include "Logger.h"

#include <algorithm>
#include <array>

namespace CustomMatch
{
namespace
{
    Hooks g_hooks{};

    State       g_state = State::Idle;
    Kind        g_kind = Kind::Create;
    Origin      g_origin = Origin::Launcher;
    std::string g_config;
    std::string g_code;
    int         g_joinTimer = 0;
    bool        g_openToPublic = false;

    unsigned long long g_stateSince = 0;     // when we entered the current state
    std::string        g_failReason;

    // The last request we accepted. The game binds the confirm delegate on several widgets, so
    // one press arrives several times - and has been seen repeating 3 s and 12 s later. Each of
    // those used to start its own StartMatchmaking.
    std::string        g_lastCode;
    Kind               g_lastKind = Kind::Create;
    unsigned long long g_lastAt = 0;

    // How long each state may last before it is a failure.
    constexpr unsigned long long kStartingTimeoutMs    = 5 * 1000;
    constexpr unsigned long long kMatchmakingTimeoutMs = 90 * 1000;
    constexpr unsigned long long kTravelTimeoutMs      = 120 * 1000;
    constexpr unsigned long long kRepeatWindowMs       = 60 * 1000;
    constexpr unsigned long long kStoppedGraceMs       = 2 * 1000;

    unsigned long long g_notMatchmakingSince = 0;   // when the game was first seen not matchmaking
    // A launcher request that arrives while the game is still loading its menus (the launcher just
    // opened it for a custom match, or a turn came the moment it connected): the game refuses
    // StartMatchmaking until it is ready, so it is tried again every few seconds for a while before
    // anyone is told it failed.
    constexpr unsigned long long kNotReadyRetryMs  = 3 * 1000;
    constexpr unsigned long long kNotReadyWindowMs = 90 * 1000;
    unsigned long long g_requestedAt = 0;   // when the current launcher request was accepted
    unsigned long long g_retryAt = 0;       // not before this, the next StartMatchmaking try
    int                g_notReadyTries = 0;
    // The restricted configs the backend serves. Anything else is refused here, with a reason,
    // rather than failing later as a bare "Matchmaking Failed".
    constexpr std::array<const char*, 4> kConfigs = {
        "battleroyale-solo-restricted",
        "battleroyale-duo-restricted",
        "battleroyale-trio-restricted",
        "battleroyale-quad-restricted",
    };

    const char* KindName(Kind k) { return k == Kind::Create ? "create" : "join"; }
    const char* OriginName(Origin o) { return o == Origin::NativeScreen ? "native screen" : "launcher"; }

    void Log(const std::string& line) { RVLog::Line("CM", line); }

    // The only way state changes. Every transition is logged with the code in flight.
    void Enter(State next, unsigned long long nowMs, const std::string& note = {})
    {
        if (g_state == next) return;
        Log(std::string(StateName(g_state)) + " -> " + StateName(next) +
            (note.empty() ? "" : "  (" + note + ")") +
            (g_code.empty() ? "" : "  code=" + g_code));
        g_state = next;
        g_stateSince = nowMs;
        g_notMatchmakingSince = 0;
    }

    void Reset(unsigned long long nowMs, const std::string& note)
    {
        g_config.clear();
        g_code.clear();
        g_joinTimer = 0;
        g_openToPublic = false;
        Enter(State::Idle, nowMs, note);
    }

    // Fail, tell the player, and come back to Idle so they can try again. The last-request
    // memory is cleared too: a failure is not a duplicate, so an immediate retry is allowed.
    void Fail(unsigned long long nowMs, const std::string& reason,
              const std::wstring& title, const std::wstring& body)
    {
        g_failReason = reason;
        Enter(State::Failed, nowMs, reason);
        if (g_hooks.Notice) g_hooks.Notice(title, body);
        g_lastCode.clear();
        g_lastAt = 0;
        Reset(nowMs, "recovered");
    }

    bool ConfigKnown(const std::string& c)
    {
        return std::find_if(kConfigs.begin(), kConfigs.end(),
                            [&](const char* k) { return c == k; }) != kConfigs.end();
    }

    // Six digits, nothing else. The game's own Join screen is a 6-digit numeric entry, so a code
    // with letters could be created and then never typed into the game. Digits are kept rather
    // than the whole string rejected, so a pasted "100 001" still lands on 100001.
    std::string NormaliseCode(const std::string& raw)
    {
        std::string out;
        for (char c : raw)
            if (c >= '0' && c <= '9' && out.size() < 6) out += c;
        return out;
    }

    void StartNow(unsigned long long nowMs)
    {
        if (!g_hooks.StartMatchmaking)
        {
            Fail(nowMs, "no StartMatchmaking handler installed",
                 L"Custom match unavailable",
                 L"The game could not start a custom match. Restart the game and try again.");
            return;
        }
        Enter(State::Starting, nowMs);
        const bool ok = g_hooks.StartMatchmaking(g_config, g_code, g_joinTimer,
                                                 g_openToPublic, g_kind == Kind::Create);
        if (!ok && g_origin == Origin::Launcher && nowMs - g_requestedAt < kNotReadyWindowMs)
        {
            if (++g_notReadyTries == 1 || g_notReadyTries % 10 == 0)
                Log("the game refused StartMatchmaking - still loading its menus? trying again every 3 s (try " +
                    std::to_string(g_notReadyTries) + ")");
            g_retryAt = nowMs + kNotReadyRetryMs;
            g_state = State::Requested;   // quietly back: no state-change line every 3 s
            g_stateSince = nowMs;
            return;
        }
        if (!ok)
        {
            Fail(nowMs, "the game refused StartMatchmaking",
                 L"Could not start the match",
                 L"The game would not start matchmaking for this code. Try again in a moment.");
            return;
        }
        Enter(State::Matchmaking, nowMs, "the game accepted the request");
    }
}

const char* StateName(State s)
{
    switch (s)
    {
    case State::Idle:            return "Idle";
    case State::Requested:       return "Requested";
    case State::Starting:        return "Starting";
    case State::Matchmaking:     return "Matchmaking";
    case State::Traveling:       return "Traveling";
    case State::InMatch:         return "InMatch";
    case State::Failed:          return "Failed";
    }
    return "?";
}

void Install(const Hooks& hooks)
{
    g_hooks = hooks;
    Log("installed");
}

bool Request(Kind kind, Origin origin, std::string& config, const std::string& code,
             int joinTimer, bool openToPublic, std::string* why)
{
    const unsigned long long now = GetTickCount64();
    auto refuse = [&](const std::string& reason) {
        if (why) *why = reason;
        Log(std::string("refused ") + KindName(kind) + " from " + OriginName(origin) + ": " + reason);
        return false;
    };

    const std::string c = NormaliseCode(code);
    if (c.size() != 6)
        return refuse("the invite code must be 6 digits");

    std::string cfg = config;
    if (cfg.empty() || !ConfigKnown(cfg))
    {
        // A join has no Match Mode row, and the backend places a join by its CODE, so a valid
        // restricted config only has to get the client past its own gate.
        if (kind == Kind::Join) cfg = kConfigs[0];
        else return refuse("pick a match mode first");
    }

    // One press, one match.
    if (c == g_lastCode && kind == g_lastKind && now - g_lastAt < kRepeatWindowMs)
        return refuse("the same request is already in flight");

    if (g_state != State::Idle && g_state != State::Failed)
        return refuse(std::string("busy: ") + StateName(g_state));

    if (g_hooks.IsMatchmaking && g_hooks.IsMatchmaking())
        return refuse("the game is already matchmaking");

    g_lastCode = c;
    g_lastKind = kind;
    g_lastAt = now;

    g_kind = kind;
    g_origin = origin;
    g_config = cfg;
    g_code = c;
    g_joinTimer = joinTimer;
    g_openToPublic = openToPublic;

    Log(std::string("accepted ") + KindName(kind) + " from " + OriginName(origin) +
        " code=" + c + " config=" + cfg + " joinTimer=" + std::to_string(joinTimer) +
        " openToPublic=" + (openToPublic ? "1" : "0"));
    config = cfg;
    if (origin == Origin::NativeScreen)
    {
        // The game's own handler runs next and starts matchmaking itself.
        Enter(State::Matchmaking, now, "the game's own handler is starting it");
        return true;
    }
    g_requestedAt = now;
    g_retryAt = 0;
    g_notReadyTries = 0;
    Enter(State::Requested, now, "request accepted");
    return true;
}

void Tick(unsigned long long nowMs)
{
    const unsigned long long inState = nowMs - g_stateSince;

    switch (g_state)
    {
    case State::Requested:
        // Launcher / panel requests: no native screen is involved, so we start it ourselves.
        if (nowMs < g_retryAt) return;   // the game was not ready a moment ago
        StartNow(nowMs);
        return;

    case State::Starting:
        if (inState > kStartingTimeoutMs)
            Fail(nowMs, "StartMatchmaking did not return",
                 L"Could not start the match",
                 L"The game stopped responding while starting the match. Try again.");
        return;

    case State::Matchmaking:
        // The game ends its own matchmaking when the backend refuses (no free custom server, a
        // code already in use) and shows its "Matchmaking Failed" popup. Follow it, or every
        // click for the next 90 s is refused as "busy". Not-matchmaking must hold for a moment
        // first: the game clears its flag just before it starts the travel.
        if (g_hooks.IsMatchmaking && inState > 1000)
        {
            if (g_hooks.IsMatchmaking()) g_notMatchmakingSince = 0;
            else if (!g_notMatchmakingSince) g_notMatchmakingSince = nowMs;
            else if (nowMs - g_notMatchmakingSince > kStoppedGraceMs)
            {
                Log("the game stopped matchmaking without travelling (it shows its own Matchmaking Failed)");
                g_lastCode.clear();
                g_lastAt = 0;
                Reset(nowMs, "the game's matchmaking ended");
                return;
            }
        }
        if (inState > kMatchmakingTimeoutMs)
            Fail(nowMs, "no server was placed in time",
                 L"No server was free",
                 L"No custom match server answered in time. Try again in a few minutes.");
        return;

    case State::Traveling:
        if (inState > kTravelTimeoutMs)
            Fail(nowMs, "the travel never completed",
                 L"Could not reach the match",
                 L"The match server did not finish loading. You are back at the menu - try again.");
        return;

    case State::Idle:
    case State::InMatch:
    case State::Failed:
    default:
        return;
    }
}

void OnTravelStarting()
{
    const unsigned long long now = GetTickCount64();
    if (g_state == State::Matchmaking || g_state == State::Starting)
    {
        Enter(State::Traveling, now, "the engine is browsing to the server");
        return;
    }
    // A travel we did not start (an ordinary match, or a return to the frontend) while a launcher
    // request was still waiting means the player left; do not then start a stale request.
    if (g_state == State::Requested)
    {
        Log("a travel began before our request started - dropping it");
        Reset(now, "superseded by another travel");
    }
}

void OnWorldLoaded(bool isMatchWorld)
{
    const unsigned long long now = GetTickCount64();
    if (!isMatchWorld)
    {
        if (g_state == State::Traveling)
        {
            // Back on the menu instead of in the match: the server restarted for a clean lobby, an
            // admin ended the match, or the player left. No pop-up - every one of those is expected,
            // and the old "Could not reach the match" box read as an error each time. Just free the
            // buttons now, rather than after the 2-minute travel timeout.
            Log("the travel ended at the frontend rather than the match - back at the menu, no notice");
            g_lastCode.clear();
            g_lastAt = 0;
            Reset(now, "back at the frontend");
            return;
        }
        if (g_state != State::Idle && g_state != State::Requested && g_state != State::Matchmaking)
            Reset(now, "back at the frontend");
        return;
    }
    if (g_state == State::Traveling) Enter(State::InMatch, now, "arrived in the match");
}

void OnMatchEnded()
{
    Reset(GetTickCount64(), "match ended");
    g_lastCode.clear();
    g_lastAt = 0;
}

State Current() { return g_state; }
std::string CurrentCode() { return g_code; }
std::string CurrentConfig() { return g_config; }
bool Busy() { return g_state != State::Idle && g_state != State::Failed; }

void Cancel(const std::string& reason)
{
    const unsigned long long now = GetTickCount64();
    if (g_state == State::Idle) return;
    Log("cancelled: " + reason);
    g_lastCode.clear();
    g_lastAt = 0;
    Reset(now, "cancelled");
}

}   // namespace CustomMatch
