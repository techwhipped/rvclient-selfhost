// Voice.cpp - ODIN proximity voice chat for RVGameClient.
//
// 2026-08-27: clean rewrite. The previous version grew out of an old monolithic-client
// port plus a day of incremental fixes, and several of its layers fought each other.
// This file keeps everything that testing PROVED correct and drops the rest:
//
//   PROVEN (kept):
//   - gateway must be https:// (ODIN's URL builder rejects wss://)
//   - local token generation from the access key in RVVoiceConfig.txt
//   - the encoder must be created with the REAL peer id from the "Joined" RPC, not a
//     hardcoded one, and with the capture device's REAL sample rate (ODIN's ingress
//     resampler converts internally - never resample by hand as well)
//   - the device mix format is what actually runs (mic: mono 16 kHz float here,
//     render: stereo 48 kHz float) - all sample loops must use its channel count and
//     block alignment
//   - odin_decoder_pop's return value must be checked; a failed pop leaves the buffer
//     untouched and mixing it is static
//   - big-enough WASAPI buffers with a top-up render loop (a 20 ms render buffer
//     guarantees an underrun between every frame)
//
//   NEW in the rewrite (the bugs the old structure was hiding):
//   - the client used to create a decoder for its OWN peer id and mix its own echoed
//     audio back into the speakers, on top of the remote copy - overlapping delayed
//     copies of the same speech are the "garbled" sound. Own datagrams are now dropped.
//   - GetAsyncKeyState is system-global, so with two clients on one PC both captured
//     the same mic whenever V was held anywhere. PTT now also requires this process to
//     own the foreground window, so only the focused client transmits.
//   - the position was clamped into a unit cube around a hardcoded map centre; in
//     Playground (coords near the origin) that pinned every player to the cube surface.
//     ODIN only uses RELATIVE distance, so we now send raw world / voice_range with no
//     offset and no clamp.
//
// 2026-08-29: added stereo panning ("spatial audio", voice_spatial_audio in config). ODIN's
// own OdinPosition only ever drove distance-based volume falloff - the SDK has no listener-
// position/rotation API and no binaural render path, confirmed by reading odin_sdk/odin.h.
// So left/right is computed client-side from each peer's position (already tracked by ODIN
// from their datagrams, read back via odin_decoder_get_positions) relative to our own
// position + facing (GetActorForwardVector/GetActorRightVector, sampled by
// VoicePositionThread). See VoicePlaybackThread's ComputeStereoPan.
#include "pch.h"
#include "Logger.h"
#include "Voice.h"
#include "TextChat.h"
#include "VoiceControls.h"          // OnDatagram demuxes text-chat datagrams to here
#include "Bridge.h"            // NEAR| roster push to the launcher (see PublishNearRoster)
#include "VoiceDeviceTest.h"   // VoiceDeviceTest::ShowToast, for the mute-hotkey confirmation
#include "CrashGuard.h"        // RunGuarded - see IsAtMainMenu's call site in VoicePositionThread
#include "DiscordPresence.h"   // NotifyServerChanged - push server switches to Discord at once
#include "ShutdownGuard.h"     // IsShuttingDown - exit voice threads on WM_CLOSE
#include "GameFocus.h"         // GameHasFocus - hide the overlay while another window is in front
#include "LauncherAudio.h"     // Linux: mic + speakers through the rVclient launcher
namespace WineSockFix { void Install(); }   // WineSockFix.cpp - ODIN's network under Wine

#include <mmdeviceapi.h>
#include <Audioclient.h>
#include <Functiondiscoverykeys_devpkey.h>   // PKEY_Device_FriendlyName
#include <algorithm>
#include <cmath>
#include <set>
#include <map>
#include <mutex>
#include <atomic>
#include <thread>
#include <chrono>
#include <fstream>
#include <string>
#include <vector>
#include <cstdio>
#include <cctype>   // isxdigit - StripSessionTag

#include "odin.h"

using namespace std;
using namespace CG;

// ---------------------------------------------------------------------------
// Logging / SDK access shims
// ---------------------------------------------------------------------------

// Voice logging was debug-only scaffolding for getting the whole subsystem working (mic
// format negotiation, ODIN handshake, per-second STATS, etc.) - silenced for the patch
// release so it stops adding lines to RVClient_v1.log for every player, every session. Flip
// back to 1 to bring back full [VOICE]/[VOICETEST] diagnostics if voice needs debugging again.
#define RVVOICE_LOGGING_ENABLED 1

static void VLog(const string& Message)
{
#if RVVOICE_LOGGING_ENABLED
    RVLog::Line("VOICE", Message);
#else
    (void)Message;
#endif
}

static void VLogF(const char* Fmt, ...)
{
#if RVVOICE_LOGGING_ENABLED
    char buf[512];
    va_list args;
    va_start(args, Fmt);
    vsprintf_s(buf, Fmt, args);
    va_end(args);
    VLog(buf);
#else
    (void)Fmt;
#endif
}

// Local player controller; guards the empty case (calling .back() on an empty vector is
// the UB that used to crash the server DLL).
static APlayerController* LocalPlayerController()
{
    vector<APlayerController*> controllers = UObject::FindObjects<APlayerController>();
    if (controllers.empty())
        return nullptr;
    return controllers.back();
}

// ---------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------

// Look for the config next to the game exe first so the package works on any machine;
// the old hardcoded dev path stays as a fallback for this dev box.
static const string kVoiceConfigFallback = "RVVoiceConfig.txt";
static string VoiceConfigPath()
{
    char exePath[MAX_PATH] = {};
    if (GetModuleFileNameA(nullptr, exePath, MAX_PATH))
    {
        string dir(exePath);
        const size_t slash = dir.find_last_of("\\/");
        if (slash != string::npos)
        {
            // State files moved under <Win64>\archive - check there first, then
            // the legacy flat location so an old install still resolves.
            for (const string& local : { dir.substr(0, slash + 1) + "archive\\RVVoiceConfig.txt",
                                         dir.substr(0, slash + 1) + "RVVoiceConfig.txt" })
            {
                ifstream probe(local);
                if (probe.is_open())
                    return local;
            }
            // Fresh install with no config yet: use the canonical location next to
            // THIS game (the launcher writes it there too), never the dev-box path
            // below - on any other PC that path doesn't exist, so voice silently
            // stayed disabled (voice_enabled defaults to 0).
            return dir.substr(0, slash + 1) + "archive\\RVVoiceConfig.txt";
        }
    }
    return kVoiceConfigFallback;
}

// Public wrappers so other modules (VoiceDeviceTest.cpp) read/write the same config file
// without duplicating the exe-relative path logic above.
namespace VoiceConfig
{
    string GetPath() { return VoiceConfigPath(); }

    bool WriteLine(const string& key, const string& value)
    {
        const string path = VoiceConfigPath();
        ifstream in(path);
        if (!in.is_open())
        {
            VLogF("[voice] config write: could not open \"%s\"", path.c_str());
            return false;
        }

        vector<string> lines;
        string line;
        bool found = false;
        const string prefix = key + "=";
        while (getline(in, line))
        {
            string trimmed = line;
            if (!trimmed.empty() && trimmed.back() == '\r')
                trimmed.pop_back();
            if (trimmed.compare(0, prefix.size(), prefix) == 0)
            {
                lines.push_back(prefix + value);
                found = true;
            }
            else
            {
                lines.push_back(trimmed);
            }
        }
        in.close();
        if (!found)
            lines.push_back(prefix + value);

        ofstream out(path, ios::trunc);
        if (!out.is_open())
        {
            VLogF("[voice] config write: could not rewrite \"%s\"", path.c_str());
            return false;
        }
        for (const string& l : lines)
            out << l << "\n";

        VLogF("[voice] config write: %s = %s (applies next launch)", key.c_str(), value.c_str());
        return true;
    }

    string ReadLine(const string& key, const string& def)
    {
        ifstream in(VoiceConfigPath());
        if (!in.is_open())
            return def;

        const string prefix = key + "=";
        string line;
        while (getline(in, line))
        {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (line.compare(0, prefix.size(), prefix) != 0)
                continue;
            string val = line.substr(prefix.size());
            // trim surrounding whitespace
            size_t a = val.find_first_not_of(" \t");
            size_t b = val.find_last_not_of(" \t");
            if (a == string::npos)
                return def;
            val = val.substr(a, b - a + 1);
            return val.empty() ? def : val;
        }
        return def;
    }
}

// Shared across Voice.cpp's own session AND VoiceDeviceTest.cpp's independent local
// monitoring - odin_initialize must only ever be called once for the whole process, but
// either subsystem may need to be the one that does it first (device testing must work even
// when voice_enabled=0, in which case Voice.cpp's own session never calls this at all).
// exchange() makes exactly one caller see "false" (i.e. "you do it"), regardless of which
// thread gets here first.
static atomic<bool> gOdinInitStarted{false};
// A Mac running the game through an old Wine (Whisky's Wine 7.x): ODIN's network loop gets "Bad device type"
// (code 66) there and aborts the WHOLE game a few seconds after joining a server (tester logs 2026-10-15,
// three crashes in three launches). Newer Wine (CrossOver, Proton) is fine. The launcher keeps voice off on
// Whisky and recommends CrossOver; this is the safety net for any other way voice gets switched on.
static bool MacOldWine()
{
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return false;
    typedef void (__cdecl* HostFn)(const char**, const char**);
    typedef const char* (__cdecl* VerFn)();
    auto host = reinterpret_cast<HostFn>(GetProcAddress(ntdll, "wine_get_host_version"));
    auto ver = reinterpret_cast<VerFn>(GetProcAddress(ntdll, "wine_get_version"));
    if (!host || !ver) return false;   // not Wine
    const char* sys = nullptr; const char* rel = nullptr;
    host(&sys, &rel);
    const char* v = ver();
    return sys && strcmp(sys, "Darwin") == 0 && v && atoi(v) < 8;
}

bool EnsureOdinInitialized()
{
    if (MacOldWine())
    {
        static bool s_logged = false;
        if (!s_logged) { s_logged = true; VLog("[voice] voice chat is off: this Mac's Wine (Whisky) crashes the voice connection - switch to CrossOver for voice chat"); }
        return false;
    }
    if (gOdinInitStarted.exchange(true))
        return true;   // some other caller already started it (or is starting it right now -
                        // see note below)

    // Note: exchange() only prevents a SECOND call to odin_initialize; it does not make the
    // first caller's init complete before a concurrent second caller proceeds. In practice
    // this is called from two long-lived, low-frequency contexts (VoiceControlThread's one-
    // shot startup, and VoiceDeviceTest's key-poll thread which only reaches this on the
    // user's first Page Up/Home press) - a genuine race would require the user to press a
    // cycle key in the same instant voice chat is initializing, which init finishes well
    // before a human can react to. Not worth a full lock for that window.
    WineSockFix::Install();   // Wine: ODIN's QUIC socket calls (OS Error 10045) - no-op on Windows
    if (odin_initialize(ODIN_VERSION) != ODIN_ERROR_SUCCESS)
    {
        VLog("[voice] EnsureOdinInitialized: odin_initialize failed");
        gOdinInitStarted = false;   // allow a retry rather than permanently wedging
        return false;
    }
    VLog("[voice] ODIN runtime initialized");
    return true;
}

// The ODIN access key ships embedded in the DLL, XOR-scrambled so it never appears as a
// readable string in the binary or in any file in the game folder. A voice_access_key
// line in the config still overrides it (handy for rotating keys without a rebuild).
// This hides the key from anyone browsing files or strings-dumping the DLL; it is NOT
// cryptographic protection - real protection would be server-side token generation.
static string DecodeEmbeddedAccessKey() { return string(); }

static bool   gCfgEnabled    = false;
static string gCfgAccessKey;
static string gCfgGateway    = "https://gateway.odin.4players.io";
static string gCfgPlayerName = "Player";

// ---------------------------------------------------------------------------
// Session-unique voice identity
// ---------------------------------------------------------------------------
// ODIN keys peers by the token's "uid". If two clients join with the same uid (two
// players who both left voice_player_name at the default, a config copied between PCs,
// or - the nasty one - a PREVIOUS launch of THIS game that didn't fully exit and left a
// zombie voice client still joined under this uid), the gateway treats the newcomer as
// the same peer: PeerJoined never propagates cleanly, own_peer_id can come back stale,
// and that pair silently can't hear each other while everyone else is unaffected.
//
// Fix: the uid we sign into the token is voice_player_name + "#" + a per-process random
// tag, so every launch is a distinct ODIN peer and can never collide with a leftover.
// voice_player_name stays the DISPLAY name - StripSessionTag() removes the "#xxxx" before
// any user_id from ODIN is shown in the who's-talking overlay.
static string gSessionTag;   // 4 lowercase hex chars, generated once per process

static void EnsureSessionTag()
{
    if (!gSessionTag.empty())
        return;
    // Seed from PID + high-res time so two clients launched in the same second on one PC
    // still differ. Not security-sensitive - only needs to be locally unique.
    unsigned seed = (unsigned)GetCurrentProcessId()
                  ^ (unsigned)GetTickCount64()
                  ^ (unsigned)(uintptr_t)&gSessionTag;
    seed = seed * 1664525u + 1013904223u;   // one LCG step to mix
    char buf[8];
    sprintf_s(buf, "%04x", seed & 0xFFFF);
    gSessionTag = buf;
}

// Sanitize a display name the same way SetPlayerName does (drop chars that would break
// the JSON token payload), then append the per-process session tag.
static string MakeSessionUid(const string& displayName)
{
    EnsureSessionTag();
    string clean;
    clean.reserve(displayName.size());
    for (char c : displayName)
        if (c != '"' && c != '\\' && c != '\n' && c != '\r')
            clean += c;
    if (clean.empty())
        clean = "Player";
    return clean + "#" + gSessionTag;
}

// Inverse of MakeSessionUid for names coming BACK from ODIN: strip a trailing "#" + tag
// so the overlay shows "Jacob", not "Jacob#a3f1". Only strips a short hex-ish suffix so
// a real name that happens to contain '#' is left alone.
static string StripSessionTag(const string& uid)
{
    size_t h = uid.rfind('#');
    if (h == string::npos || h == 0 || h + 1 >= uid.size())
        return uid;
    const string tag = uid.substr(h + 1);
    if (tag.size() < 3 || tag.size() > 8)
        return uid;
    for (char c : tag)
        if (!isxdigit((unsigned char)c))
            return uid;
    return uid.substr(0, h);
}

// Anonymous names are generated by the launcher as "Anon_XXXX" (4 A-Z/0-9 chars).
// We use this shape to tell anonymous peers apart so the launcher Nearby box can
// hide them unless they are actively talking — otherwise the random name could be
// used to stream-snipe a player just by standing near them.
static bool IsAnonymousName(const string& name)
{
    if (name.size() != 9)
        return false;
    if (name.compare(0, 5, "Anon_") != 0)
        return false;
    for (size_t i = 5; i < name.size(); ++i)
        if (!isalnum((unsigned char)name[i]))
            return false;
    return true;
}

// ---------------------------------------------------------------------------
// Server-scoped ODIN room id  (cross-server voice leak fix)
// ---------------------------------------------------------------------------
// The ODIN gateway is ONE global service: every client that signs a token with the same
// "rid" lands in the same voice room, no matter which Rumbleverse game server it is
// actually playing on. This used to be hardcoded to "rumbleverse" for everyone on earth,
// so a player on a UK private server could hear a player on the US server whenever the two
// happened to be near the same world coordinates (ODIN's proximity falloff only knows
// world position, not which game server you are on). Text chat rides this same room, so it
// leaked cross-server too.
//
// Fix: the room id is now "rumbleverse-<hash of the game server's host:port>". Every
// distinct server address is its own ODIN room; nobody outside your server is in it.
// SaveTracer.cpp captures the address the client connected to (from the "open ip:port"
// console command) and hands it here via VoiceBridge::SetGameServer(). Until an address is
// known we join NO room at all (voice is a proximity/in-match feature; there is nothing to
// hear at the menu) - see VoiceInitThreadImpl / VoicePositionThread.
// Worldwide room used for Global chat and as the fallback before we know the game server.
static const char kGlobalRoomId[] = "rumbleverse-global";

static mutex  gGameServerMutex;
static string gGameServerKey;          // normalized "host:port" of the connected server, or "" if unknown
static string gRoomBuiltForServerKey;  // which gGameServerKey the CURRENT gRoom was created for

// Normalize an "open" target into a stable "host:port" key: drop a leading scheme, any
// "?option" / "#fragment" tail, a trailing '/', and lowercase it. A bare map name (no dot,
// no colon - e.g. "Frontend", "CollectibleWorld") is NOT a server address and returns "".
static string NormalizeServerKey(const string& raw)
{
    string s = raw;
    // trim whitespace
    size_t a = s.find_first_not_of(" \t\r\n");
    size_t b = s.find_last_not_of(" \t\r\n");
    if (a == string::npos)
        return string();
    s = s.substr(a, b - a + 1);
    // strip scheme (unreal uses "unreal://", some inputs "open" already stripped)
    size_t scheme = s.find("://");
    if (scheme != string::npos)
        s = s.substr(scheme + 3);
    // cut at the first option/fragment separator
    size_t cut = s.find_first_of("?#");
    if (cut != string::npos)
        s = s.substr(0, cut);
    // drop a trailing slash
    while (!s.empty() && (s.back() == '/' || s.back() == '\\'))
        s.pop_back();
    // lowercase
    transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)tolower(c); });
    // must look like an address, not a bare map name
    if (s.empty() || (s.find(':') == string::npos && s.find('.') == string::npos))
        return string();
    return s;
}

// FNV-1a 32-bit, hex - keeps the server's real IP out of the ODIN room name and bounds the
// length. Collisions are irrelevant here (two different servers hashing equal would merely
// share a room, the pre-fix behavior for those two only).
static string ServerKeyHashHex(const string& key)
{
    uint32_t h = 2166136261u;
    for (unsigned char c : key)
    {
        h ^= c;
        h *= 16777619u;
    }
    char buf[16];
    sprintf_s(buf, "%08x", h);
    return buf;
}

// The ODIN room id to sign into the token.
//
// Global chat is intentionally WORLDWIDE: everyone shares "rumbleverse-global" no matter
// which server they are on. Proximity voice and Nearby text are what must not leak across
// servers, so once we know the game server we move to that server's own room
// ("rumbleverse-<hash of host:port>") and proximity is naturally confined to it.
//
// Before the server address is known we join the global room rather than NO room. Returning
// "" here is what silently killed voice and text chat in 1.7.14: SendRoomDatagram() bails on
// a null gRoom, so every message failed on both ends whenever the address was never captured.
static string CurrentRoomId()
{
    lock_guard<mutex> lock(gGameServerMutex);
    if (gGameServerKey.empty())
        return kGlobalRoomId;
    return "rumbleverse-" + ServerKeyHashHex(gGameServerKey);
}

static string CurrentGameServerKey()
{
    lock_guard<mutex> lock(gGameServerMutex);
    return gGameServerKey;
}

// Builds the full token payload for a join. Returns "" if no server is known yet.
static string BuildTokenPayload(const string& displayName)
{
    const string rid = CurrentRoomId();
    if (rid.empty())
        return string();
    return "{\"rid\":\"" + rid + "\",\"uid\":\"" + MakeSessionUid(displayName) + "\"}";
}

// Token for the WORLDWIDE text room - always kGlobalRoomId, never the server hash.
static string BuildGlobalTokenPayload(const string& displayName)
{
    return "{\"rid\":\"" + string(kGlobalRoomId) + "\",\"uid\":\"" +
           MakeSessionUid(displayName) + "\"}";
}

// atomic: VoiceLive::SetPTTKey()/SetMuteKey() let the in-game rebind flow (VoiceDeviceTest.cpp,
// Ctrl+P/Ctrl+M capture) change these live while VoicePTTThread polls them every 16ms - same
// shape as gCfgMicEnabled above. Plain int, not a VK-range-checked type: any value GetAsyncKeyState
// accepts is valid, including mouse VKs (VK_XBUTTON1 etc.) - VoiceDeviceTest.cpp's capture loop is
// what limits which keys are actually offered.
static atomic<int> gCfgPTTKey{0x56};      // 'V'
static atomic<int> gCfgMuteKey{0x4D};     // 'M' - master mute hotkey, see gVoiceMutedManually
// atomic: VoiceLive::SetMicEnabled() can flip this from the game thread (Audio tab's
// VoiceChatMethodToggle) while VoiceMicThread reads it - live listen-only/push-to-talk
// switching without restarting the client.
static atomic<bool> gCfgMicEnabled{true};  // false = listen-only: mic never opened, hearing still works
// atomic: read once per playback iteration (VoicePlaybackThread). true = pan remote voices
// left/right by their position relative to the local player's facing (see the "Spatial
// audio" section near VoicePlaybackThread); false = old behavior, identical mono to every
// output channel. Safety valve - flip off in RVVoiceConfig.txt with no rebuild if panning
// ever feels wrong for a given speaker/headphone setup.
static atomic<bool> gCfgSpatialAudio{true};
// atomic: our OWN distance-based volume falloff, layered on top of whatever ODIN's SDK does
// internally (its header documents OdinPosition only as "calculate the peer proximity" -
// the actual falloff curve/shape is undocumented and not exposed as a tunable API, so this
// guarantees a smooth, known fade regardless). See VoicePlaybackThread's mix loop.
static atomic<bool> gCfgDistanceFade{true};
// atomic: hands-free "open mic" window - when a player first comes within voice_range, both
// mics open without holding PTT for kOpenMicWindowMs as an icebreaker, then fall back to
// normal push-to-talk. See VoicePositionThread's detection block and VoiceMicThread's
// transmitting gate.
static atomic<bool> gCfgOpenMicIntro{true};
// Open mic (2026-11-26): send whenever the mic hears speech, no key held. gCfgOpenMicLevel = the noise
// gate's threshold on the mic peak (0..1, after mic volume). See OpenMicGate() below.
static atomic<bool> gCfgOpenMic{false};
static atomic<float> gCfgOpenMicLevel{0.03f};
// True while open mic is actually sending (the gate is open) - the overlay shows "talking" from it, like a held V.
static atomic<bool> gOpenMicSending{false};
// atomic: attenuate a peer's voice when THEY are facing away from the listener (not the
// listener's own facing, which spatial audio's panning already always uses) - like real
// voice projection, someone talking with their back to you sounds more muffled/distant than
// someone facing you at the same range. Independent of gCfgSpatialAudio (panning) and
// gCfgDistanceFade (range-based volume) - all three stack. See VoicePositionThread's
// channel-0x02 facing broadcast and VoicePlaybackThread's mix loop.
static atomic<bool> gCfgFacingMuffle{true};

// Anonymous mode: when on, the player joins the ODIN room under a random per-session
// name (e.g. "Anon_3K7M") instead of their real name, the voice overlay never shows
// their own row unless PTT is actively held, the open-mic icebreaker is disabled (mic
// only opens on PTT), and text chat sends under the random name. They can still see
// and hear everyone else. The name is regenerated each launch so two sessions can't
// be linked back to the same person.
static atomic<bool> gCfgAnonymousMode{false};
static string gAnonName;   // the random name used when anonymous mode is on

// Generate a random anonymous name once per session. Format: "Anon_XXXX" where XXXX
// is 4 alphanumeric chars (A-Z, 0-9). ~1.7M possible combinations, so two players in
// the same room colliding is unlikely and the name changes every launch anyway.
//
// If the launcher already generated a name and wrote it to voice_anonymous_name in
// the config, use that one — so what the user saw in the launcher Settings is the
// exact name they get in-game (important for streamers who verify before launching).
static void EnsureAnonymousName()
{
    if (!gAnonName.empty()) return;

    // Check if the launcher wrote a pre-generated name to the config.
    string cfgName = VoiceConfig::ReadLine("voice_anonymous_name", "");
    if (!cfgName.empty())
    {
        gAnonName = cfgName;
        VLogF("[voice] anonymous name from launcher config: %s", gAnonName.c_str());
        return;
    }

    // No pre-generated name — make one ourselves.
    unsigned seed = (unsigned)GetCurrentProcessId()
                  ^ (unsigned)GetTickCount64()
                  ^ (unsigned)(uintptr_t)&gAnonName;
    const char* alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    char buf[12];
    buf[0] = 'A'; buf[1] = 'n'; buf[2] = 'o'; buf[3] = 'n'; buf[4] = '_';
    for (int i = 0; i < 4; i++)
    {
        seed = seed * 1664525u + 1013904223u;
        buf[5 + i] = alphabet[(seed >> 16) % 36];
    }
    buf[9] = '\0';
    gAnonName = buf;
    VLogF("[voice] anonymous name for this session: %s", gAnonName.c_str());
}

// The name we actually present to ODIN and text chat: the anon name when anonymous
// mode is on, the real configured name otherwise.
static const string& EffectivePlayerName()
{
    if (gCfgAnonymousMode.load())
    {
        EnsureAnonymousName();
        return gAnonName;
    }
    return gCfgPlayerName;
}

// Volume multipliers (0.0 - 1.0), applied live in the capture/playback threads. Atomic so
// the Audio tab's sliders can change them from the game thread without locks.
static atomic<float> gMicVolume{1.0f};       // scales captured mic samples before encoding
// Headset (voice output) volume. It used to be forced to 50% every launch because the
// game's dead EOS voice-slider BP fired OnValueChanged(0) on tab transitions and saved
// 0 - but SetSpeakerVolume() rejects ~0 now, so the saved value is always a real pick
// and is read back again (ReadVoiceConfig). Set from the launcher's Voice tab
// (0-200%, 2.0 = boost for quiet voices; the mix is clamped so a boost can't wrap).
// Players found everyone too quiet at the forced 50% with no way to raise it.
static atomic<float> gSpeakerVolume{1.0f};   // scales decoded mix before rendering
// Mute everyone (launcher "Mute everyone", voice_mute_all): voice stays on - the mic still
// sends - but every incoming voice is silenced. Live, and kept in the config.
static atomic<bool> gMuteAll{false};
static const float kMaxVoiceGain = 2.0f;     // launcher sliders go to 200%
// Optional device picks: a case-insensitive substring of the device's friendly name
// (e.g. "Blue Yeti", "Headset"), NOT a device ID - so the config stays readable and
// editable by hand. Empty (the default) keeps the existing automatic role-based pick.
// voice_audio_mode: "auto" (default) = under Wine, mic + speakers through the Linux launcher
// when it offers them (LauncherAudio.h), else the game's own audio; "game" = always the game's
// own audio (WASAPI); "launcher" = try the launcher even outside Wine (testing).
static string gCfgAudioMode = "auto";
static atomic<bool> gLauncherAudio{false};   // decided once in InitWasapi
static string gCfgMicDeviceMatch;
static string gCfgSpeakerDeviceMatch;
// Fixed, not user-configurable any more - was voice_range in RVVoiceConfig.txt, but a wrong
// value here (too large/too small/zero/negative) breaks proximity falloff in a way that's
// not obvious to a non-technical user and hard to explain how to fix from a bug report.
// Hardcoded at the same default the config used to ship with.
static const float gCfgRange = 5000.0f;   // game units of full voice range

static bool ReadVoiceConfig()
{
    const string cfgPath = VoiceConfigPath();
    ifstream f(cfgPath);
    if (!f.is_open())
    {
        VLog("[voice] config file not found: " + cfgPath);
        return false;
    }
    VLog("[voice] config: " + cfgPath);

    bool sawSpatialAudioKey = false;   // did THIS file already have voice_spatial_audio=?
    bool sawDistanceFadeKey = false;   // did THIS file already have voice_distance_fade=?
    bool sawOpenMicKey      = false;   // did THIS file already have voice_open_mic_intro=?
    bool sawMuteKeyKey      = false;   // did THIS file already have voice_mute_key=?
    bool sawFacingMuffleKey = false;   // did THIS file already have voice_facing_muffle=?

    string line;
    while (getline(f, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty() || line[0] == '#')
            continue;
        size_t eq = line.find('=');
        if (eq == string::npos)
            continue;
        string key = line.substr(0, eq);
        string val = line.substr(eq + 1);

        if      (key == "voice_enabled")     gCfgEnabled    = (atoi(val.c_str()) != 0);
        else if (key == "voice_access_key")  gCfgAccessKey  = val;
        else if (key == "voice_gateway")     gCfgGateway    = val;
        else if (key == "voice_player_name") gCfgPlayerName = val;
        else if (key == "voice_ptt_key")     gCfgPTTKey     = (int)strtol(val.c_str(), nullptr, 0);
        else if (key == "voice_mute_key") { gCfgMuteKey = (int)strtol(val.c_str(), nullptr, 0); sawMuteKeyKey = true; }
        else if (key == "voice_mic_enabled") gCfgMicEnabled = (atoi(val.c_str()) != 0);
        else if (key == "voice_spatial_audio") { gCfgSpatialAudio = (atoi(val.c_str()) != 0); sawSpatialAudioKey = true; }
        else if (key == "voice_distance_fade") { gCfgDistanceFade = (atoi(val.c_str()) != 0); sawDistanceFadeKey = true; }
        else if (key == "voice_open_mic_intro") { gCfgOpenMicIntro = (atoi(val.c_str()) != 0); sawOpenMicKey = true; }
        else if (key == "voice_open_mic")       gCfgOpenMic = (atoi(val.c_str()) != 0);
        else if (key == "voice_open_mic_level") { const float l = (float)atof(val.c_str()); if (l >= 0.002f && l <= 0.30f) gCfgOpenMicLevel = l; }
        else if (key == "voice_facing_muffle") { gCfgFacingMuffle = (atoi(val.c_str()) != 0); sawFacingMuffleKey = true; }
        else if (key == "voice_anonymous_mode") { gCfgAnonymousMode = (atoi(val.c_str()) != 0); }
        else if (key == "voice_mic_volume")
        {
            const float v = (float)atof(val.c_str());
            gMicVolume = v < 0.0f ? 0.0f : (v > kMaxVoiceGain ? kMaxVoiceGain : v);
        }
        else if (key == "voice_speaker_volume")
        {
            // A ~0 here is the old EOS-slider reset, never a real choice: keep the default.
            const float v = (float)atof(val.c_str());
            if (v > 0.05f) gSpeakerVolume = v > kMaxVoiceGain ? kMaxVoiceGain : v;
        }
        else if (key == "voice_audio_mode")     gCfgAudioMode = val;
        else if (key == "voice_mute_all")       gMuteAll = (atoi(val.c_str()) != 0);
        else if (key == "voice_mic_device")     gCfgMicDeviceMatch     = val;
        else if (key == "voice_speaker_device") gCfgSpeakerDeviceMatch = val;
        // voice_range removed from config - see gCfgRange's own comment.
    }
    f.close();

    if (gCfgAccessKey.empty())
    {
        gCfgAccessKey = DecodeEmbeddedAccessKey();
        VLog("[voice] using embedded access key");
    }
    else
        VLog("[voice] using access key from config (override)");

    // Upgrade an EXISTING config from before v1.7.0: it won't have voice_spatial_audio at
    // all (the key simply didn't exist yet), which is different from the user explicitly
    // setting it to 0. Append it - with the same explanatory comment block the shipped
    // template uses - so returning players get the setting visible/editable instead of it
    // only ever existing as an invisible in-memory default. Uses the default (on) since
    // "key never existed" and "user wants it off" must not be conflated.
    if (!sawSpatialAudioKey)
    {
        ofstream out(cfgPath, ios::app);
        if (out.is_open())
        {
            out << "\n"
                   "# ----- SPATIAL AUDIO (directional voices) -------------------------\n"
                   "# 1 = other players sound like they're actually coming from their\n"
                   "#     direction relative to you (left/right, through headphones or\n"
                   "#     stereo speakers), not just centered. Distance still makes them\n"
                   "#     quieter as before - this only adds direction on top of that.\n"
                   "# 0 = old behavior - every voice plays centered, no left/right.\n"
                   "voice_spatial_audio=1\n";
            out.close();
            VLog("[voice] config upgrade: added voice_spatial_audio=1 (new in v1.7.0)");
        }
    }

    // Same upgrade pattern as voice_spatial_audio above, for the two settings added in
    // v1.7.2: a returning player's existing config won't have these keys yet, which must
    // not be conflated with the user having explicitly turned them off.
    if (!sawDistanceFadeKey)
    {
        ofstream out(cfgPath, ios::app);
        if (out.is_open())
        {
            out << "\n"
                   "# ----- DISTANCE VOLUME FADE ----------------------------------------\n"
                   "# 1 = other players smoothly get quieter as they move away and\n"
                   "#     louder as they get closer, instead of an abrupt change.\n"
                   "# 0 = no extra fade on top of the game's normal proximity falloff.\n"
                   "voice_distance_fade=1\n";
            out.close();
            VLog("[voice] config upgrade: added voice_distance_fade=1 (new in v1.7.2)");
        }
    }
    if (!sawOpenMicKey)
    {
        ofstream out(cfgPath, ios::app);
        if (out.is_open())
        {
            out << "\n"
                   "# ----- OPEN MIC ON FIRST MEETING ------------------------------------\n"
                   "# 1 = the first time another player comes within voice range, both of\n"
                   "#     your mics open hands-free for about 20 seconds (no need to hold\n"
                   "#     the push-to-talk key) as an icebreaker, then it goes back to\n"
                   "#     normal push-to-talk. Happens again each time you meet someone\n"
                   "#     new (or re-meet someone after being apart for a while).\n"
                   "# 0 = always push-to-talk only, no hands-free window.\n"
                   "# Can also be turned on/off from Settings > Audio > Method (\"Push to\n"
                   "# Talk\" vs \"Push to Talk + Open Mic\") - that changes this value live.\n"
                   "voice_open_mic_intro=1\n";
            out.close();
            VLog("[voice] config upgrade: added voice_open_mic_intro=1 (new in v1.7.2)");
        }
    }
    if (!sawMuteKeyKey)
    {
        ofstream out(cfgPath, ios::app);
        if (out.is_open())
        {
            out << "\n"
                   "# ----- MASTER MUTE KEY ----------------------------------------------\n"
                   "# The key that instantly mutes your mic completely (even push-to-talk\n"
                   "# stops working until you press it again) - useful right before going\n"
                   "# AFK near someone so your mic can't accidentally open. Default is M.\n"
                   "# Same 0x.. hex format as voice_ptt_key.\n"
                   "voice_mute_key=0x4D\n";
            out.close();
            VLog("[voice] config upgrade: added voice_mute_key=0x4D (new in v1.7.2)");
        }
    }
    if (!sawFacingMuffleKey)
    {
        ofstream out(cfgPath, ios::app);
        if (out.is_open())
        {
            out << "\n"
                   "# ----- FACING MUFFLE (voice direction) ------------------------------\n"
                   "# 1 = a player facing away from you sounds more muffled/distant than\n"
                   "#     one facing toward you at the same range - like real voice\n"
                   "#     projection. This is about the OTHER player's facing, separate\n"
                   "#     from spatial audio's left/right (which is about YOUR facing).\n"
                   "# 0 = a peer's own facing has no effect on their volume.\n"
                   "voice_facing_muffle=1\n";
            out.close();
            VLog("[voice] config upgrade: added voice_facing_muffle=1 (new in v1.7.2)");
        }
    }

    VLogF("[voice] config: enabled=%d mic_enabled=%d spatial_audio=%d distance_fade=%d open_mic_intro=%d facing_muffle=%d anonymous=%d gateway='%s' ptt_key=0x%02x mute_key=0x%02x range=%.0f mic_device='%s' speaker_device='%s'",
        gCfgEnabled ? 1 : 0, gCfgMicEnabled.load() ? 1 : 0, gCfgSpatialAudio.load() ? 1 : 0,
        gCfgDistanceFade.load() ? 1 : 0, gCfgOpenMicIntro.load() ? 1 : 0, gCfgFacingMuffle.load() ? 1 : 0,
        gCfgAnonymousMode.load() ? 1 : 0,
        gCfgGateway.c_str(), gCfgPTTKey.load(), gCfgMuteKey.load(), gCfgRange,
        gCfgMicDeviceMatch.c_str(), gCfgSpeakerDeviceMatch.c_str());
    return gCfgEnabled;
}

// ---------------------------------------------------------------------------
// Shared state
// ---------------------------------------------------------------------------

// ODIN transports Opus voice at 48 kHz internally; decoders are asked to output that.
static const uint32_t kOdinRate      = 48000;
static const uint32_t kOdinFrame     = 960;    // 20 ms of mono samples at 48 kHz

static OdinRoom*                   gRoom       = nullptr;

// Defined in the VoiceLive namespace below, used from VoiceBridge further down.
namespace VoiceLive { bool EnsureGlobalRoom(); }
const std::wstring& ResolvedGuestName();   // PatchClient.cpp: the name the game signs in with

// Wrap a chat payload as the SendMessage RPC both rooms use. File scope because
// OnRPC needs it to flush the global room's queued messages, and it is defined
// long before VoiceBridge is.
//
// Base64 so arbitrary bytes survive a JSON string field intact.
static string BuildChatRpc(const unsigned char* bytes, unsigned int len)
{
    static const char* kB64 =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    string b64;
    b64.reserve(((len + 2) / 3) * 4);
    for (unsigned int i = 0; i < len; i += 3)
    {
        const unsigned int n = (unsigned int)bytes[i] << 16
                             | (unsigned int)(i + 1 < len ? bytes[i + 1] : 0) << 8
                             | (unsigned int)(i + 2 < len ? bytes[i + 2] : 0);
        b64 += kB64[(n >> 18) & 63];
        b64 += kB64[(n >> 12) & 63];
        b64 += (i + 1 < len) ? kB64[(n >> 6) & 63] : '=';
        b64 += (i + 2 < len) ? kB64[n & 63]        : '=';
    }
    return "{\"SendMessage\":{\"message\":\"" + b64 + "\"}}";
}

// --- the worldwide TEXT room -------------------------------------------------
//
// A SECOND, independent ODIN room joined alongside gRoom, used for one thing:
// carrying Global chat to everyone regardless of which game server they are on.
//
// Why a second room rather than switching gRoom's id. gRoom must stay pinned to
// the game server, because voice and Nearby depend on it: ODIN positions are raw
// world coordinates with no server identity, so a worldwide voice room would put
// a stranger from another server "next to" you. Switching gRoom to send a Global
// message would also tear down the encoder, the decoders and every peer id -
// ReconnectToRoom does exactly that - cutting voice mid-sentence.
//
// TEXT ONLY. This room never gets an encoder or decoders and is never given a
// position. Nothing audio touches it: it exists purely so a Global message has
// somewhere worldwide to go. That is also why it is cheap enough to simply hold
// open rather than joining and leaving around each message.
static OdinRoom*                   gGlobalRoom = nullptr;
static mutex                       gGlobalRoomMutex;
static atomic<bool>                gGlobalRoomJoining{false};

// Messages typed before the global room finished connecting.
//
// odin_room_create returns as soon as the handle exists, NOT when the room is
// joined - the "joined" RoomStatusChanged arrives several hundred ms later. In
// between, odin_room_send_rpc still returns SUCCESS but there is no connection to
// relay on, so the message is accepted and silently goes nowhere. Measured live:
// the send landed 634ms before the join completed, and only the local echo showed.
//
// So the first message (and any typed during the wait) is queued here and flushed
// once the join actually lands. Bounded because a room that never joins must not
// grow this without limit - and a chat backlog that old is not worth delivering.
static std::vector<std::vector<unsigned char>> gGlobalPending;
static const size_t                kGlobalPendingMax = 16;

// Set from the global room's "Joined" RPC. Until then the room handle exists but
// nothing sent on it actually leaves this machine.
static atomic<bool>                gGlobalRoomJoined{false};
// 2026-08-27: gEncoder used to be write-once (created in CreateEncoderForPeer, read
// unguarded everywhere else) - safe only because nothing ever freed/replaced it after that.
// The live mic hot-swap changes that: VoiceMicThread now genuinely frees and recreates the
// encoder mid-session when the microphone device changes (a new device can have a different
// native sample rate, which the encoder must be told at creation). gEncoderMutex now guards
// every read AND write, so VoicePositionThread/the listen-only silence loop never dereference
// a pointer VoiceMicThread is mid-freeing.
static mutex                       gEncoderMutex;
static OdinEncoder*                gEncoder    = nullptr;
static atomic<uint32_t>            gOwnPeerId{0};
static mutex                       gDecoderMutex;
static map<uint32_t, OdinDecoder*> gDecoders;

// Per-peer smoothed pan/gain state (see VoicePlaybackThread's mix loop). Position is only
// sampled every 100ms (VoicePositionThread's cadence) but mixed every ~20ms (kOdinFrame at
// the ODIN sample rate) - without this, panL/panR/distGain/faceGain would snap to a brand new
// value the instant each 100ms position update lands, then hold flat until the next one,
// which reads as a stepped/jumpy left-center-right transition rather than a smooth pan as a
// peer moves or you turn (reported live: "spatial audio good but wanted smooth transition
// from left to center to right"). Guarded by gDecoderMutex, same as gDecoders - both are only
// ever touched together, from the same mix-loop iteration or the same room-rebuild/shutdown
// cleanup. Left in the map indefinitely once a peer is seen, same lifetime as gDecoders'
// entries (this codebase never removes a decoder on ordinary peer-leave, only on room rebuild/
// shutdown/the own-echo case) - a stale entry for a peer who left is harmless, just unused.
struct PeerPanState { float panL = 0.70710678f, panR = 0.70710678f, distGain = 1.0f, faceGain = 1.0f; bool init = false; };
static map<uint32_t, PeerPanState> gPeerPanSmooth;

// --- Hands-free "open mic" window ---
// Per-peer "are they within voice_range right now" tracking for the icebreaker window. Same
// firstSeenMs/hold-duration/age-out shape as the overlay's own proximity name-intro
// (WhosTalkingOverlayThread's EntryAnim) - kept separate because this drives actual mic
// transmit behavior on VoicePositionThread's 100ms cadence, not the overlay's redraw cadence,
// and must keep working even if the overlay were ever disabled.
struct OpenMicPeerState { uint64_t firstInRangeMs = 0; uint64_t lastInRangeMs = 0; bool inRangeThisTick = false; };
static mutex                          gOpenMicMutex;
// Keyed by the peer's NAME, not its peer id: a voice-room rejoin gives everyone a new peer id,
// which re-opened the 35 s open-mic window every time (two PCs side by side then fed each other
// echo, Linux test 2026-10-13). Someone counts as met again only after a minute out of range.
static map<string, OpenMicPeerState> gOpenMicPeers;       // peer name -> state
static atomic<bool>                   gOpenMicWindowActive{false};   // true iff ANY tracked peer is within its window
static const uint64_t kOpenMicWindowMs = 35000;           // 35s icebreaker - enough for a natural greeting + intro exchange before reverting to PTT

// Set by VoiceLive::ForceReconnect() when the dead-end recovery tears down the ODIN room.
// VoicePositionThread checks this when it finds a valid pawn + healthy connection again,
// and rejoins the room at that point. File-scope (not inside the VoiceLive namespace) so
// VoicePositionThread can access it directly.
static atomic<bool>                   gNeedsReconnect{false};

// --- "Who's talking" tracking ---
// Peer names come from the Joined RPC (which lists existing peers) and from observing
// new peer datagrams. Active speakers are tracked by timestamp in the playback thread -
// a peer is "talking" if we've received non-silent audio from them in the last 500ms.
// The overlay thread reads these maps to build the live "who's talking" display.
static mutex                       gPeerMutex;
static map<uint32_t, string>       gPeerNames;          // peer_id -> display name
static map<uint32_t, uint64_t>     gPeerLastActive;     // peer_id -> GetTickCount64() of last non-silent frame
static map<uint32_t, uint64_t>     gPeerLastPacket;     // peer_id -> GetTickCount64() of last datagram received
static atomic<bool>                gWhosTalkingRunning{false};

static atomic<bool> gPTTDown{false};
static atomic<bool> gVoiceRunning{false};
static atomic<bool> gVoiceInitDone{false};   // set when init finished, success OR failure

// Set by VoicePositionThread every 100ms: true iff we currently have a valid local pawn AND
// the game-server connection is not stale - i.e. "we're genuinely in a session where voice
// should be working". VoiceStatsThread's ODIN-room health monitor reads this to decide
// whether a silent room is a real fault worth auto-reconnecting, or just us sitting at a
// menu / mid-transition (where a dead room is expected and must NOT trigger a reconnect loop).
static atomic<bool> gInSessionRecently{false};

// Frontend ("at the main menu / locker room, NOT in a match") state, cached on the GAME
// thread for the voice background threads to read instead of walking the engine's live
// UObject array themselves. Confirmed live: VoicePositionThread calling
// FindObjects<USheikMainMenu/USheikLockerRoom>()/IsVisible() every 100ms raced the game
// thread's menu/world transitions and crashed the whole game with ACCESS_VIOLATION
// (read to 0xffffffffffffffff) - and escalated into hard heap corruption (0xc0000374)
// kills that SEH guards cannot catch. The only safe way to answer "are we at the menu?"
// is to ask on the game thread, where the array is stable, and hand the answer over.
// gInCollectibleWorldCached is the same pattern for the world-name check (GetFullName(),
// which also walks engine object memory and is unsafe off-thread).
//
// Written by the game thread (Hook.cpp's LoadingHookDetour -> VoiceLive::PublishFrontendState)
// and read by the voice threads (VoiceLive::AtMainMenu / VoiceLive::InCollectibleWorld).
// Plain bools guarded here by the fact that the game thread always writes a complete value
// (no partial state) and the voice thread only reads it - a torn/one-tick-stale read is
// harmless for a 100ms menu-detection gate.
static atomic<bool> gAtMenuCached{false};
static atomic<bool> gInCollectibleWorldCached{false};

// Local pawn sample written by the game thread (VoiceLive::PublishLocalPawn) and
// read by the voice position/facing threads. Replaces their own 10Hz
// FindObjects<APlayerController>() walks, which ran off the game thread - the
// same heap-corrupting pattern as the old menu scan, and a steady hitch source
// during map load.
struct PawnSample { bool valid = false; bool out = false; float pos[3]{}; float fwd[3]{}; float right[3]{}; };
static std::mutex gPawnSampleMutex;
static PawnSample gPawnSample;

// Set by VoiceLive::MuteForDisconnect() (called from SaveTracer.cpp the instant the game
// server connection is lost/times out/kicks us) and cleared automatically by
// VoicePositionThread the next time it finds a valid pawn again (i.e. back in a session).
// The ODIN room/encoder/decoders are NOT torn down for this - deliberately just a local
// mute, so there's no reconnect/token/room-recreate step that could fail and leave voice
// broken. VoiceMicThread stops actually transmitting (still feeds silence, same as a
// released PTT key, so the encoder clock keeps running); VoicePlaybackThread stops mixing
// remote audio to speakers.
static atomic<bool> gVoiceMutedByDisconnect{false};

// Player-toggled master mute (hotkey, gCfgMuteKey below) - a SIBLING flag to
// gVoiceMutedByDisconnect, not merged into it: disconnect-mute auto-clears the instant the
// player is back in a session (see VoicePositionThread), but this one must NEVER auto-clear -
// only the player's own hotkey press unmutes. Kills transmission entirely, including PTT
// ("my mic is off, period" - the AFK-safety use case this exists for). Does not affect
// playback - the player still hears everyone else while muted, only their own mic is gated.
static atomic<bool> gVoiceMutedManually{false};

// Live voice chat on/off (launcher "Voice chat" toggle -> SETCFG voice_enabled). While set,
// VoicePositionThread leaves the ODIN room and stays out, VoiceMicThread closes the mic,
// PTT/mute keys are ignored and the overlay draws nothing. gVoiceInitSkippedDisabled records
// that init bailed because voice_enabled=0 at launch, so turning it on later can start the
// whole voice stack instead of needing a game restart.
static atomic<bool> gVoiceUserOff{false};
static atomic<bool> gVoiceInitSkippedDisabled{false};

// --- Spatial audio: local player position + facing, for panning remote voices ---
// Published by VoicePositionThread (already samples the pawn every 100ms for ODIN's distance
// falloff) and read by VoicePlaybackThread once per mix iteration. Same raw world units used
// for OdinPosition (NOT yet scaled by 1/gCfgRange) - panning only needs direction, so scale
// doesn't matter as long as local and peer positions use the same one; peer positions come
// back from odin_decoder_get_positions() already in the scaled (odin) space, so the panning
// code re-derives local position in that same scaled space at the point of use rather than
// mixing units here. Plain atomics, no mutex - each is a single POD value and a torn read
// (a position sampled a few ms apart per axis) is completely harmless for panning math.
static atomic<float> gLocalPosX{0}, gLocalPosY{0}, gLocalPosZ{0};
// False until VoicePositionThread has published a real pawn position at least once.
// Until then gLocalPos* are still {0,0,0}, which is a REAL COORDINATE in odin space,
// not a "no data" marker - any distance measured against it is garbage. See
// PeerWithinVoiceRange, which must not judge a peer far away on that basis.
static atomic<bool>  gLocalPosValid{false};
static atomic<float> gLocalFwdX{1}, gLocalFwdY{0}, gLocalFwdZ{0};
static atomic<float> gLocalRightX{0}, gLocalRightY{1}, gLocalRightZ{0};
static atomic<bool>  gLocalFacingValid{false};   // false until the first successful sample

// ---------------------------------------------------------------------------
// Live device hot-swap requests.
//
// Each of VoiceMicThread/VoicePlaybackThread is the ONLY thread that ever touches its own
// gCapture/gCaptureSvc or gRender/gRenderSvc - nothing else in this file reads or writes
// them - so a swap can be entirely self-contained inside that one thread's own loop with no
// locking around the device objects themselves. The mailboxes below are just how another
// thread (VoiceDeviceTest.cpp, on Enter) asks "please switch to this device" - each thread
// polls its own mailbox once per loop iteration and, if a request is waiting, performs the
// whole stop/reopen/restart sequence itself before continuing.
struct DeviceSwapRequest
{
    mutex        lock;
    bool         pending = false;
    string       deviceMatch;   // substring to match, same as gCfgMicDeviceMatch/SpeakerDeviceMatch

    void Post(const string& match)
    {
        lock_guard<mutex> hold(lock);
        pending = true;
        deviceMatch = match;
    }

    // Returns true and fills outMatch exactly once per Post() call.
    bool TakeIfPending(string& outMatch)
    {
        lock_guard<mutex> hold(lock);
        if (!pending)
            return false;
        pending = false;
        outMatch = deviceMatch;
        return true;
    }
};
static DeviceSwapRequest gMicSwapRequest;
static DeviceSwapRequest gSpeakerSwapRequest;

// Forward declarations - SetPlayerName (in VoiceLive below) reconnects to the ODIN room,
// which needs OnDatagram/OnRPC (defined later, after the VoiceLive namespace).
static void OnDatagram(OdinRoom*, const OdinDatagramProperties* props,
                       const uint8_t* bytes, uint32_t bytesLen, void*);
static void OnRPC(OdinRoom*, const char* json, void*);

namespace VoiceLive
{
    void RequestMicDevice(const string& deviceMatch)     { gMicSwapRequest.Post(deviceMatch); }
    void RequestSpeakerDevice(const string& deviceMatch)  { gSpeakerSwapRequest.Post(deviceMatch); }

    // Cached frontend state. PublishFrontendState() is called from the GAME thread only
    // (Hook.cpp's LoadingHookDetour, which computes these meanings from the live UObject
    // array while that array is stable and is itself SEH-guarded). The voice background
    // threads read AtMainMenu()/InCollectibleWorld() instead of calling FindObjects<>()/
    // GetFullName() themselves - doing that off-thread is exactly what crashed the game
    // (ACCESS_VIOLATION walking the global object array during a menu/world transition).
    void PublishFrontendState(bool atMenu, bool inCollectibleWorld)
    {
        gAtMenuCached.store(atMenu);
        gInCollectibleWorldCached.store(inCollectibleWorld);
    }
    bool AtMainMenu() { return gAtMenuCached.load(); }
    bool InCollectibleWorld() { return gInCollectibleWorldCached.load(); }

    void PublishLocalPawn(bool valid, const float pos[3], const float fwd[3], const float right[3], bool out)
    {
        std::lock_guard<std::mutex> lock(gPawnSampleMutex);
        gPawnSample.valid = valid;
        gPawnSample.out = valid && out;
        if (!valid) return;
        for (int i = 0; i < 3; ++i)
        {
            gPawnSample.pos[i] = pos[i];
            gPawnSample.fwd[i] = fwd[i];
            gPawnSample.right[i] = right[i];
        }
    }

    // Live mode switch: flips gCfgMicEnabled (atomic) and persists to config so the choice
    // survives a relaunch. VoiceMicThread picks up the change on its next iteration and
    // opens/closes the mic device accordingly - no client restart needed.
    void SetMicEnabled(bool enabled)
    {
        const bool was = gCfgMicEnabled.exchange(enabled);
        if (was != enabled)
        {
            VLogF("[voice] mic mode switched live: %s -> %s",
                was ? "Push to Talk" : "Listen Only",
                enabled ? "Push to Talk" : "Listen Only");
        }
        VoiceConfig::WriteLine("voice_mic_enabled", enabled ? "1" : "0");
    }
    bool IsMicEnabled() { return gCfgMicEnabled.load(); }

    // Live mode switch for the hands-free open-mic icebreaker (independent of
    // SetMicEnabled - this is "is the icebreaker ALLOWED", not "is the mic device open" at
    // all). Same shape as SetMicEnabled: sets the atomic and persists to config, no restart
    // needed - VoicePositionThread's detection block just reads the atomic on its next tick.
    void SetOpenMicIntroEnabled(bool enabled)
    {
        const bool was = gCfgOpenMicIntro.exchange(enabled);
        if (was != enabled)
            VLogF("[voice] open-mic icebreaker switched live: %s", enabled ? "on" : "off");
        VoiceConfig::WriteLine("voice_open_mic_intro", enabled ? "1" : "0");
    }
    bool IsOpenMicIntroEnabled() { return gCfgOpenMicIntro.load(); }

    void SetOpenMic(bool enabled)
    {
        const bool was = gCfgOpenMic.exchange(enabled);
        if (was != enabled)
            VLogF("[voice] open mic switched live: %s", enabled ? "on (no key needed)" : "off");
        VoiceConfig::WriteLine("voice_open_mic", enabled ? "1" : "0");
    }
    bool IsOpenMic() { return gCfgOpenMic.load(); }
    void SetOpenMicLevel(float level)
    {
        if (!(level >= 0.002f && level <= 0.30f)) return;
        gCfgOpenMicLevel.store(level);
        char buf[32];
        snprintf(buf, sizeof(buf), "%.4f", level);
        VoiceConfig::WriteLine("voice_open_mic_level", buf);
    }
    float GetOpenMicLevel() { return gCfgOpenMicLevel.load(); }

    // Live PTT/mute-hotkey rebind (VoiceDeviceTest.cpp's Ctrl+P/Ctrl+M capture flow). Same
    // shape as every other Set*/Get* pair here: write the atomic, persist to config,
    // VoicePTTThread picks up the new VK on its next 16ms poll - no restart needed.
    void SetPTTKey(int vk)
    {
        gCfgPTTKey.store(vk);
        char buf[8];
        snprintf(buf, sizeof(buf), "0x%02X", vk);
        VoiceConfig::WriteLine("voice_ptt_key", buf);
        VLogF("[voice] push-to-talk key changed live: 0x%02x", vk);
    }
    int GetPTTKey() { return gCfgPTTKey.load(); }

    void SetMuteKey(int vk)
    {
        gCfgMuteKey.store(vk);
        char buf[8];
        snprintf(buf, sizeof(buf), "0x%02X", vk);
        VoiceConfig::WriteLine("voice_mute_key", buf);
        VLogF("[voice] mute key changed live: 0x%02x", vk);
    }
    int GetMuteKey() { return gCfgMuteKey.load(); }

    // Live volume control: sets the atomic and persists to config. The capture/playback
    // threads pick up the new value on their next iteration - no restart needed.
    void SetMicVolume(float v)
    {
        if (v < 0.0f) v = 0.0f;
        if (v > kMaxVoiceGain) v = kMaxVoiceGain;
        gMicVolume.store(v);
        VoiceConfig::WriteLine("voice_mic_volume", std::to_string(v));
    }
    void SetSpeakerVolume(float v)
    {
        // A value at (or effectively at) 0 is never a real user choice here - it is the
        // dead EOS voice slider's BP resetting itself on a tab transition and firing
        // OnValueChanged(0). Honouring it muted voice chat and, worse, persisted the 0.
        // Ignore it outright; the slider can't legitimately sit at exactly 0 anyway.
        if (v <= 0.001f)
        {
            VLogF("[voice] SetSpeakerVolume(%.4f) ignored - treated as EOS slider reset", v);
            return;
        }
        if (v > kMaxVoiceGain) v = kMaxVoiceGain;
        gSpeakerVolume.store(v);
        VoiceConfig::WriteLine("voice_speaker_volume", std::to_string(v));
    }
    float GetMicVolume()     { return gMicVolume.load(); }
    float GetSpeakerVolume() { return gSpeakerVolume.load(); }
    void SetMuteAll(bool on)
    {
        gMuteAll.store(on);
        VoiceConfig::WriteLine("voice_mute_all", on ? "1" : "0");
        VLogF("[voice] mute everyone %s", on ? "ON - incoming voice silenced" : "off");
    }
    bool GetMuteAll() { return gMuteAll.load(); }

    bool GetVoiceEnabled() { return !gVoiceUserOff.load(); }

    void SetVoiceEnabled(bool on)
    {
        VoiceConfig::WriteLine("voice_enabled", on ? "1" : "0");
        const bool wasOff = gVoiceUserOff.exchange(!on);
        if (on && gVoiceInitSkippedDisabled.exchange(false))
        {
            VLog("[voice] voice chat turned on live - starting voice (was off at launch)");
            gVoiceInitDone = false;
            StartVoiceThreads();
            return;
        }
        if (wasOff == on)
            VLogF("[voice] voice chat turned %s live", on ? "ON" : "OFF");
    }

    // Live player name change: saves the new name to config, tears down the current ODIN
    // room, and creates a fresh one with the new name. The WASAPI threads keep running
    // (capture/playback don't depend on the room handle directly - they check gVoiceRunning
    // and gRoom for datagram sends, which are briefly null during the swap). Clears peer
    // maps so the who's-talking overlay starts clean with the new room's peers.

    // Join the worldwide TEXT room, if it is not already open.
    //
    // Called lazily from the first Global send rather than at startup: most players
    // never open the Global tab, and a room held open for every one of them is a
    // connection per player for nothing.
    //
    // Independent of gRoom in every way - its own token, its own OdinRoom*, and it
    // survives voice reconnects and server switches untouched. That is the whole
    // point: gRoom has to follow the game server, and Global must not.
    bool EnsureGlobalRoom()
    {
        {
            lock_guard<mutex> lock(gGlobalRoomMutex);
            if (gGlobalRoom)
                return true;
        }

        // One joiner at a time. Two Global messages sent in quick succession would
        // otherwise both find a null room and both try to create one, leaking the
        // loser of the race.
        if (gGlobalRoomJoining.exchange(true))
            return false;                 // another send is joining; this one is dropped

        bool ok = false;
        const string payload = BuildGlobalTokenPayload(EffectivePlayerName().empty() ? string("Player") : EffectivePlayerName());
        OdinTokenGenerator* tokenGen = nullptr;
        if (!payload.empty() &&
            odin_token_generator_create(gCfgAccessKey.c_str(), &tokenGen) == ODIN_ERROR_SUCCESS &&
            tokenGen)
        {
            char token[1024] = {};
            uint32_t tokenLen = sizeof(token);
            if (odin_token_generator_sign(tokenGen, payload.c_str(), token, &tokenLen) ==
                    ODIN_ERROR_SUCCESS)
            {
                // TEXT ONLY: on_rpc is wired so incoming Global chat arrives, but
                // no on_datagram - voice datagrams from this room would be mixed
                // into the local player's audio with positions from a different
                // server entirely. Nothing audio may come out of this room.
                OdinRoomEvents events = {};
                events.on_rpc = OnRPC;

                OdinRoom* room = nullptr;
                if (odin_room_create(gCfgGateway.c_str(), token, &events, nullptr, &room) ==
                        ODIN_ERROR_SUCCESS && room)
                {
                    lock_guard<mutex> lock(gGlobalRoomMutex);
                    gGlobalRoom = room;
                    ok = true;
                    VLog("[voice] joined WORLDWIDE global text room");
                }
                else
                {
                    const char* lastErr = odin_error_get_last_error();
                    VLogF("[voice] global room create failed: %s",
                          (lastErr && lastErr[0]) ? lastErr : "(no detail)");
                }
            }
            odin_token_generator_free(tokenGen);
        }

        gGlobalRoomJoining.store(false);
        return ok;
    }

    // Close the worldwide text room. Safe to call when it was never opened.
    void CloseGlobalRoom()
    {
        OdinRoom* room = nullptr;
        {
            lock_guard<mutex> lock(gGlobalRoomMutex);
            room = gGlobalRoom;
            gGlobalRoom = nullptr;
        }
        if (room)
        {
            odin_room_close(room);
            odin_room_free(room);
            VLog("[voice] left the worldwide global text room");
        }
    }

    // Shared room teardown+recreate logic used by both SetPlayerName and ForceReconnect.
    // Tears down the current ODIN room, clears all peer/decoder state, and creates a fresh
    // room. Returns true on success. Also called by VoicePositionThread (outside this
    // namespace) for auto-rejoin after ForceReconnect.
    // One (re)join at a time. The room-health monitor and the position thread could both
    // reconnect in the same moment; each closed the old room and created a new one, and the
    // room created first was forgotten but stayed connected - a ghost copy of yourself in the
    // room (your name twice in the overlay, every room event twice; Linux test 2026-10-13).
    static mutex gReconnectMutex;
    static uint64_t gLastJoinMs = 0;
    static string gLastJoinName;

    bool ReconnectToRoom(const string& playerName)
    {
        lock_guard<mutex> once(gReconnectMutex);
        // A second request right behind the first (both saw the same dead room): the fresh
        // room is the answer - don't tear it down again.
        if (gRoom && gLastJoinName == playerName && gRoomBuiltForServerKey == CurrentGameServerKey() &&
            GetTickCount64() - gLastJoinMs < 2000)
        {
            VLog("[voice] reconnect: a rejoin just happened - keeping that room");
            return true;
        }

        // Tear down the old room
        OdinRoom* oldRoom = gRoom;
        gRoom = nullptr;
        if (oldRoom)
        {
            odin_room_close(oldRoom);
            odin_room_free(oldRoom);
        }

        // Clear peer state - the new room will give us a fresh peer list
        {
            lock_guard<mutex> lock(gPeerMutex);
            gPeerNames.clear();
            gPeerLastActive.clear();
            gPeerLastPacket.clear();
        }
        // Clear decoders - old peer IDs are invalid in the new room
        {
            lock_guard<mutex> dlock(gDecoderMutex);
            for (auto& pair : gDecoders)
            {
                if (pair.second)
                    odin_decoder_free(pair.second);
            }
            gDecoders.clear();
            gPeerPanSmooth.clear();
        }
        gOwnPeerId = 0;
        if (gEncoder)
        {
            lock_guard<mutex> elock(gEncoderMutex);
            if (gEncoder)
            {
                odin_encoder_free(gEncoder);
                gEncoder = nullptr;
            }
        }

        // No server address known yet (still at the menu / not connected) - there is no
        // room to join. Leave gRoom null; VoicePositionThread rejoins once we're actually
        // on a server. Return true so callers don't treat this as a failure to retry.
        const string payload = BuildTokenPayload(playerName);
        if (payload.empty())
        {
            gRoomBuiltForServerKey.clear();
            VLog("[voice] reconnect: no game server known yet - deferring room join");
            return true;
        }

        // Create a fresh token + room
        OdinTokenGenerator* tokenGen = nullptr;
        if (odin_token_generator_create(gCfgAccessKey.c_str(), &tokenGen) != ODIN_ERROR_SUCCESS || !tokenGen)
        {
            VLog("[voice] reconnect: token generator failed");
            return false;
        }

        // uid = display name + per-process session tag (see EnsureSessionTag) so a
        // zombie client from a prior launch can never collide with this join.
        char token[1024] = {};
        uint32_t tokenLen = sizeof(token);
        OdinError err = odin_token_generator_sign(tokenGen, payload.c_str(), token, &tokenLen);
        odin_token_generator_free(tokenGen);
        if (err != ODIN_ERROR_SUCCESS)
        {
            VLog("[voice] reconnect: token sign failed");
            return false;
        }

        OdinRoomEvents events = {};
        events.on_datagram = OnDatagram;
        events.on_rpc      = OnRPC;

        if (odin_room_create(gCfgGateway.c_str(), token, &events, nullptr, &gRoom) != ODIN_ERROR_SUCCESS || !gRoom)
        {
            const char* lastErr = odin_error_get_last_error();
            VLogF("[voice] reconnect: odin_room_create failed: %s", (lastErr && lastErr[0]) ? lastErr : "(no detail)");
            return false;
        }

        gRoomBuiltForServerKey = CurrentGameServerKey();
        gLastJoinMs = GetTickCount64();
        gLastJoinName = playerName;
        VLogF("[voice] reconnect: joined room for server \"%s\"", gRoomBuiltForServerKey.c_str());
        return true;
    }

    void SetPlayerName(const string& name)
    {
        if (name.empty())
            return;

        // Sanitize: strip quotes/backslashes that would break the JSON payload
        string clean;
        clean.reserve(name.size());
        for (char c : name)
        {
            if (c != '"' && c != '\\' && c != '\n' && c != '\r')
                clean += c;
        }
        if (clean.empty())
            return;

        gCfgPlayerName = clean;
        VoiceConfig::WriteLine("voice_player_name", clean);
        VLogF("[voice] player name changed to \"%s\" - reconnecting to ODIN room", clean.c_str());

        // Anonymous mode: join the room under the random name, not the real one.
        const string& roomName = EffectivePlayerName();
        if (ReconnectToRoom(roomName))
            VLogF("[voice] reconnected to ODIN room as \"%s\"%s", roomName.c_str(),
                  gCfgAnonymousMode.load() ? " (anonymous)" : "");
    }

    // The display name everywhere EXCEPT voice: the launcher's account
    // identity passed via -RVGuestName (the PC/machine name on the current
    // launcher). The ODIN room name stays on gCfgPlayerName
    // (voice_player_name) - voice identity is deliberately a separate
    // setting, so the in-game name always matches the account while the
    // voice name can be whatever the player configured.
    // UTF-8, from the same name the game signs in with (PatchClient.cpp ResolvedGuestName: -RVGuestName64 or
    // -RVGuestName). It used to cut each character to one byte, which garbled Chinese, Japanese, accented and
    // emoji names (owner 2026-10-30, name audit). Only when the launcher gave a name - not the PC-name fallback.
    string GetPlayerName()
    {
        static const string guest = []() -> string {
            const wchar_t* cmd = GetCommandLineW();
            if (!cmd || (!wcsstr(cmd, L"-RVGuestName64=") && !wcsstr(cmd, L"-RVGuestName="))) return {};
            const std::wstring& v = ResolvedGuestName();
            if (v.empty() || v.size() > 64) return {};
            const int n = WideCharToMultiByte(CP_UTF8, 0, v.c_str(), (int)v.size(), nullptr, 0, nullptr, nullptr);
            if (n <= 0) return {};
            string out((size_t)n, '\0');
            WideCharToMultiByte(CP_UTF8, 0, v.c_str(), (int)v.size(), &out[0], n, nullptr, nullptr);
            return out;
        }();
        return guest.empty() ? gCfgPlayerName : guest;
    }

    // Force a full ODIN room teardown (leave) + flag for auto-rejoin when back in a session.
    // Called from Hook.cpp's TickDeadEndRecovery when the ET-030 dead-end is confirmed.
    // The room is torn down immediately so other players see us leave. The rejoin happens
    // automatically in VoicePositionThread the next time a valid pawn + healthy connection
    // is found (i.e. back in a match or near other players).
    void ForceReconnect()
    {
        if (!gCfgEnabled || gCfgAccessKey.empty())
            return;   // voice not initialized - nothing to reconnect

        VLog("[voice] ForceReconnect: leaving ODIN room (dead-end recovery) - will rejoin when back in a session");

        // Tear down the room now - other players will see us leave immediately
        lock_guard<mutex> once(gReconnectMutex);   // never in the middle of a rejoin
        OdinRoom* oldRoom = gRoom;
        gRoom = nullptr;
        if (oldRoom)
        {
            odin_room_close(oldRoom);
            odin_room_free(oldRoom);
        }

        // Clear peer state
        {
            lock_guard<mutex> lock(gPeerMutex);
            gPeerNames.clear();
            gPeerLastActive.clear();
            gPeerLastPacket.clear();
        }
        {
            lock_guard<mutex> dlock(gDecoderMutex);
            for (auto& pair : gDecoders)
            {
                if (pair.second)
                    odin_decoder_free(pair.second);
            }
            gDecoders.clear();
            gPeerPanSmooth.clear();
        }
        gOwnPeerId = 0;
        if (gEncoder)
        {
            lock_guard<mutex> elock(gEncoderMutex);
            if (gEncoder)
            {
                odin_encoder_free(gEncoder);
                gEncoder = nullptr;
            }
        }

        // Mute until we rejoin
        gVoiceMutedByDisconnect = true;

        // Flag for auto-rejoin in VoicePositionThread
        gNeedsReconnect = true;
    }

    // Called from SaveTracer.cpp's existing disconnect/travel-error detection (the same
    // moment it calls SuppressOurTicksFor()) - the game server connection was lost, timed
    // out, or the player was kicked/returned to the main menu. Locally mutes voice: stops
    // transmitting and stops playing back remote audio. Deliberately does NOT touch the
    // ODIN room/encoder/decoders - see gVoiceMutedByDisconnect's own comment. Safe to call
    // more than once for the same disconnect (idempotent, matches SuppressOurTicksFor's own
    // "don't re-arm" caution in that same call site).
    void MuteForDisconnect()
    {
        const bool wasAlreadyMuted = gVoiceMutedByDisconnect.exchange(true);

        // Clear PRESENCE data only - NOT gPeerNames. Confirmed live (name-reset
        // investigation): this used to also clear gPeerNames "so the overlay goes quiet
        // instead of showing peers who are no longer in any shared session" - but that
        // reasoning doesn't hold given this function's own comment above: the ODIN
        // room/encoder/decoders are deliberately NOT touched here, meaning every peer is
        // still genuinely in the same ODIN room the whole time - only the GAME server
        // connection dropped, not the voice one. Clearing gPeerNames erased real names with
        // no future PeerJoined RPC ever coming to restore them (ODIN only tells us a peer's
        // name once, on join - see the "peers" array handling in OnRPC's Joined case),
        // permanently downgrading them to "Player <id>" even though they never left the
        // voice room. Same lock/shape as before, just gPeerNames dropped from what's cleared.
        {
            lock_guard<mutex> lock(gPeerMutex);
            gPeerLastActive.clear();
            gPeerLastPacket.clear();
        }

        if (!wasAlreadyMuted)
            VLog("[voice] muted - game server disconnected/timed out/kicked (names preserved)");
    }

    // Same as MuteForDisconnect() - kept as a distinctly-named alias (not a separate
    // implementation, see the incident notes on MuteForDisconnect() above) for the "our own
    // local pawn is gone" call site in VoicePositionThread (death/respawn transition, main
    // menu, Collectible World, or any other momentary gap). Originally a separate function
    // that only got the "preserve gPeerNames" fix on its own, which was itself a bug - both
    // call sites need identical behavior (mute + clear presence, keep names), so they now
    // share one real implementation to prevent the two drifting apart again.
    void MutePawnGap()
    {
        MuteForDisconnect();
    }
}

// Blocks worker threads until init completed; true only if voice actually came up.
// (Workers must not test gCfgEnabled directly - it is false until init reads the config,
// which is the race that once made the mic thread exit before the mic ever opened.)
static bool WaitForVoiceInit()
{
    int waited = 0;
    while (!gVoiceInitDone && waited < 60000)
    {
        if (ShutdownGuard::IsShuttingDown())
            return false;
        this_thread::sleep_for(chrono::milliseconds(50));
        waited += 50;
    }
    return gVoiceRunning;
}

// Diagnostics, reported once a second by VoiceStatsThread when they change.
static atomic<uint64_t> gStatPushes{0};        // odin_encoder_push calls
static atomic<uint64_t> gStatSent{0};          // datagrams sent
static atomic<uint64_t> gStatRecv{0};          // remote datagrams received (own ones dropped)
static atomic<uint64_t> gStatOwnDropped{0};    // own datagrams echoed back and dropped
static atomic<uint64_t> gStatMixedFrames{0};   // non-silent decoder frames mixed to speakers
static atomic<double>   gStatPeakIn{0.0};      // loudest mic sample while transmitting

// ---------------------------------------------------------------------------
// WASAPI - one shared-mode client per direction, always on the device MIX format.
// Requesting our own format first only ever produced a rejected-then-fallback dance in
// the logs; the mix format is float and shared mode converts to the hardware behind it.
// ---------------------------------------------------------------------------

struct WasapiEndpoint
{
    IMMDeviceEnumerator* Enumerator = nullptr;
    IMMDevice*           Device     = nullptr;
    IAudioClient*        Client     = nullptr;
    WAVEFORMATEX*        Format     = nullptr;   // the negotiated mix format
    bool                 Ok         = false;
};

static WasapiEndpoint       gCapture;
static IAudioCaptureClient* gCaptureSvc = nullptr;
static WasapiEndpoint       gRender;
static IAudioRenderClient*  gRenderSvc  = nullptr;

// 2026-08-27 SILENT-PLAYBACK FIX. Render used to open the eCommunications-role default
// device, same as capture. Windows lets Communications and Console (the normal
// "Default Device" everyone sees/controls in the volume mixer) point at DIFFERENT
// physical outputs - very common once any headset has ever been plugged in, since
// Windows auto-assigns new devices as the communications default. Users whose two
// roles differ got voice chat silently opened on a device they never look at (unplugged
// headset, disabled output, etc): datagrams arrived and decoded fine (their own logs
// would have shown normal recv/mixed counts), but the audio never reached their ears -
// while every other game sound, which uses the Console role, played normally. This is
// exactly the "works on my machine, nobody else can hear anything" pattern reported.
// Speakers now open on the Console-role device (falling back to Communications only if
// Console isn't available), matching where the rest of the game's audio already goes.
// Capture stays on Communications - a dedicated mic default for voice/comms apps is the
// expected, usually-correctly-configured case, and less likely to silently mismatch.
// Reads a device's friendly name ("Microphone (Blue Yeti)", "Speakers (Realtek)", ...).
// Returns empty on any failure - callers must treat that as "name unknown", not a match.
static string GetDeviceFriendlyName(IMMDevice* dev)
{
    string name;
    IPropertyStore* store = nullptr;
    if (dev && SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store)) && store)
    {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal)
        {
            char buf[256] = {};
            WideCharToMultiByte(CP_UTF8, 0, pv.pwszVal, -1, buf, sizeof(buf) - 1, nullptr, nullptr);
            name = buf;
        }
        PropVariantClear(&pv);
        store->Release();
    }
    return name;
}

// Case-insensitive substring test - config entries are meant to be typed by hand from
// what VLog prints, so they should not need to match case or be the full name.
static bool ContainsCaseInsensitive(const string& haystack, const string& needle)
{
    if (needle.empty())
        return false;
    string h = haystack, n = needle;
    transform(h.begin(), h.end(), h.begin(), [](unsigned char c) { return (char)tolower(c); });
    transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return (char)tolower(c); });
    return h.find(n) != string::npos;
}

// Logs every enabled device for this flow (mic list at capture time, speaker list at
// render time) so a user can see exactly what to type into voice_mic_device /
// voice_speaker_device. Also returns a match for `wantSubstring`, if one was requested.
static IMMDevice* ListAndPickDevice(IMMDeviceEnumerator* enumr, EDataFlow flow,
    const string& wantSubstring, const char* tag)
{
    IMMDevice* picked = nullptr;
    IMMDeviceCollection* devices = nullptr;
    if (FAILED(enumr->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &devices)) || !devices)
        return nullptr;

    UINT count = 0;
    devices->GetCount(&count);
    for (UINT i = 0; i < count; i++)
    {
        IMMDevice* dev = nullptr;
        if (FAILED(devices->Item(i, &dev)) || !dev)
            continue;
        const string name = GetDeviceFriendlyName(dev);
        VLogF("[voice] available %s device [%u]: %s", tag, i, name.empty() ? "(unnamed)" : name.c_str());

        if (!picked && !wantSubstring.empty() && ContainsCaseInsensitive(name, wantSubstring))
        {
            picked = dev;   // caller takes ownership; keep this reference, skip Release below
            continue;
        }
        dev->Release();
    }
    devices->Release();

    if (!wantSubstring.empty() && !picked)
        VLogF("[voice] %s: no device name matched \"%s\" - falling back to automatic pick",
            tag, wantSubstring.c_str());
    return picked;
}

static bool InitEndpoint(WasapiEndpoint& ep, EDataFlow flow, REFERENCE_TIME bufferHns,
    const char* tag, const string& wantSubstring)
{
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator), (void**)&ep.Enumerator);
    if (FAILED(hr) || !ep.Enumerator) { VLogF("[voice] %s: enumerator failed (0x%08X)", tag, hr); return false; }

    ERole role = (flow == eRender) ? eConsole : eCommunications;
    bool userPicked = false;

    ep.Device = ListAndPickDevice(ep.Enumerator, flow, wantSubstring, tag);
    if (ep.Device)
    {
        userPicked = true;
        VLogF("[voice] %s: using device selected in config (voice_%s_device)",
            tag, (flow == eRender) ? "speaker" : "mic");
    }
    else
    {
        hr = ep.Enumerator->GetDefaultAudioEndpoint(flow, role, &ep.Device);
        if ((FAILED(hr) || !ep.Device) && role != eCommunications)
        {
            VLogF("[voice] %s: no Console-role device, falling back to Communications role", tag);
            role = eCommunications;
            hr = ep.Enumerator->GetDefaultAudioEndpoint(flow, role, &ep.Device);
        }
    }
    if (FAILED(hr) || !ep.Device) { VLogF("[voice] %s: no default device (0x%08X)", tag, hr); return false; }

    hr = ep.Device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&ep.Client);
    if (FAILED(hr) || !ep.Client) { VLogF("[voice] %s: Activate failed (0x%08X)", tag, hr); return false; }

    hr = ep.Client->GetMixFormat(&ep.Format);
    if (FAILED(hr) || !ep.Format) { VLogF("[voice] %s: GetMixFormat failed (0x%08X)", tag, hr); return false; }

    hr = ep.Client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, bufferHns, 0, ep.Format, nullptr);
    if (FAILED(hr)) { VLogF("[voice] %s: Initialize failed (0x%08X)", tag, hr); return false; }

    UINT32 bufFrames = 0;
    ep.Client->GetBufferSize(&bufFrames);
    const string chosenName = GetDeviceFriendlyName(ep.Device);
    VLogF("[voice] %s: %u ch, %u Hz, %u bits, blockAlign=%u, buffer=%u frames (%s: %s)",
        tag, (unsigned)ep.Format->nChannels, (unsigned)ep.Format->nSamplesPerSec,
        (unsigned)ep.Format->wBitsPerSample, (unsigned)ep.Format->nBlockAlign, bufFrames,
        userPicked ? "config pick" : ((role == eConsole) ? "role=console" : "role=communications"),
        chosenName.empty() ? "(unnamed)" : chosenName.c_str());
    ep.Ok = true;
    return true;
}

static bool RunningUnderWine()
{
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    return ntdll && GetProcAddress(ntdll, "wine_get_version") != nullptr;
}

static bool InitWasapi()
{
    // Linux: the launcher plays the mix and records the mic itself (PulseAudio/PipeWire), so
    // Wine's audio layer is out of the way. It started the game, so it is normally listening
    // already; 4 s covers a slow first start. Without it (play.sh) - the game's own audio.
    const bool wine = RunningUnderWine();
    if ((gCfgAudioMode == "launcher" || (gCfgAudioMode != "game" && wine)) &&
        LauncherAudio::Start(4000))
    {
        gLauncherAudio = true;
        gCapture.Ok = gCfgMicEnabled.load();
        gRender.Ok = true;
        VLog("[voice] audio: mic + speakers through the rVclient launcher");
        return true;
    }
    if (wine) VLog("[voice] audio: Wine's audio (no launcher audio)");
    // 50 ms capture buffer (headroom against scheduling hiccups dropping mic samples),
    // 100 ms render buffer (so playback can stay topped up ahead of the device clock).
    // Listen-only mode: never even open the microphone device, so the OS (and the
    // user's antivirus) can see the game is not capturing anything.
    if (!gCfgMicEnabled.load())
    {
        VLog("[voice] microphone DISABLED by config (voice_mic_enabled=0) - listen-only mode");
    }
    else if (InitEndpoint(gCapture, eCapture, 500000, "capture", gCfgMicDeviceMatch))
    {
        HRESULT hr = gCapture.Client->GetService(__uuidof(IAudioCaptureClient), (void**)&gCaptureSvc);
        if (FAILED(hr) || !gCaptureSvc) { VLog("[voice] capture: GetService failed"); gCapture.Ok = false; }
    }
    if (InitEndpoint(gRender, eRender, 1000000, "render", gCfgSpeakerDeviceMatch))
    {
        HRESULT hr = gRender.Client->GetService(__uuidof(IAudioRenderClient), (void**)&gRenderSvc);
        if (FAILED(hr) || !gRenderSvc) { VLog("[voice] render: GetService failed"); gRender.Ok = false; }
    }
    // In listen-only mode the missing capture endpoint is intentional, not a failure.
    return (gCapture.Ok || !gCfgMicEnabled.load()) && gRender.Ok;
}

// ---------------------------------------------------------------------------
// ODIN room callbacks
// ---------------------------------------------------------------------------

static void OnDatagram(OdinRoom*, const OdinDatagramProperties* props,
    const uint8_t* bytes, uint32_t bytesLen, void*)
{
    if (!props || !bytes || bytesLen == 0)
        return;

    // Text-chat datagrams ride this same channel with a 4-byte magic prefix that
    // Opus voice packets never carry. Hand them to TextChat and stop - they must
    // NOT reach a voice decoder. (Own echoes are dropped inside TextChat too.)
    if (bytesLen >= 4 &&
        bytes[0] == TextChat::kMagic[0] && bytes[1] == TextChat::kMagic[1] &&
        bytes[2] == TextChat::kMagic[2] && bytes[3] == TextChat::kMagic[3])
    {
        TextChat::HandleIncomingDatagram(props->peer_id, bytes, bytesLen);
        return;
    }

    // The server echoes our own datagrams back. Decoding them played our own voice into
    // our own speakers a network round-trip late, layered under the remote copy - the
    // main source of the "garbled" sound. Drop them outright.
    if (gOwnPeerId != 0 && props->peer_id == gOwnPeerId)
    {
        gStatOwnDropped++;
        return;
    }

    lock_guard<mutex> lock(gDecoderMutex);
    auto it = gDecoders.find(props->peer_id);
    if (it == gDecoders.end())
    {
        OdinDecoder* dec = nullptr;
        if (odin_decoder_create(kOdinRate, false /*mono*/, &dec) != ODIN_ERROR_SUCCESS || !dec)
            return;
        gDecoders[props->peer_id] = dec;
        it = gDecoders.find(props->peer_id);
        VLogF("[voice] created decoder for remote peer %u", props->peer_id);
    }

    gStatRecv++;
    odin_decoder_push(it->second, bytes, bytesLen);

    // Track the real-time arrival of this datagram. The roster overlay uses this
    // as its liveness signal (peer is in the room iff we've had a packet from
    // them recently) - ODIN streams packets continuously for every live peer, so
    // this also catches ungraceful disconnects that never send a PeerLeft RPC.
    // Note: NOT the "is talking" signal - that's gPeerLastActive (non-silent
    // decoded audio), set in the playback loop.
    {
        const uint64_t nowMs = GetTickCount64();
        lock_guard<mutex> plock(gPeerMutex);
        gPeerLastPacket[props->peer_id] = nowMs;
    }
}

// Builds a fresh encoder for ownPeerId at inRate, with the same APM setup every encoder in
// this file uses, and installs it as gEncoder. Caller must hold gEncoderMutex. Frees whatever
// gEncoder pointed at first, if anything - used both for the first-ever creation (from
// OnRPC, once ownPeerId is known) and for a live mic-device hot-swap, where the new device's
// native rate can differ from the one the encoder was originally built for.
static void RebuildEncoderLocked(uint32_t ownPeerId, uint32_t inRate)
{
    if (gEncoder)
    {
        odin_encoder_free(gEncoder);
        gEncoder = nullptr;
    }

    if (odin_encoder_create(ownPeerId, inRate, false /*mono*/, &gEncoder) != ODIN_ERROR_SUCCESS || !gEncoder)
    {
        VLog("[voice] odin_encoder_create failed");
        return;
    }

    const OdinPipeline* pipe = odin_encoder_get_pipeline(gEncoder);
    if (pipe)
    {
        uint32_t apmId = 0;
        odin_pipeline_insert_apm_effect(pipe, 0, inRate, false, &apmId);
        OdinApmConfig apm = {};
        apm.echo_canceller           = false;
        apm.high_pass_filter         = true;
        apm.transient_suppressor     = true;
        apm.noise_suppression_level  = ODIN_NOISE_SUPPRESSION_LEVEL_MODERATE;
        apm.gain_controller_version  = ODIN_GAIN_CONTROLLER_VERSION_V2;
        odin_pipeline_set_apm_config(pipe, apmId, &apm);
    }

    VLogF("[voice] encoder ready: our peer id %u, input rate %u Hz", ownPeerId, inRate);
}

// Builds the outgoing encoder once the server has told us our real peer id. The rate handed
// to odin_encoder_create declares the rate of the audio WE feed in; ODIN's ingress resampler
// converts to its own 48 kHz internally.
static void CreateEncoderForPeer(uint32_t ownPeerId)
{
    lock_guard<mutex> hold(gEncoderMutex);
    if (gEncoder)
        return;   // only the FIRST creation is a no-op if one exists; hot-swap rebuilds explicitly

    const uint32_t inRate = (gCapture.Format && gCapture.Format->nSamplesPerSec > 0)
                          ? gCapture.Format->nSamplesPerSec : kOdinRate;
    RebuildEncoderLocked(ownPeerId, inRate);
}

static void OnRPC(OdinRoom* room, const char* json, void*)
{
    if (!json)
        return;
    const string msg(json);
    VLog(string("[voice] rpc: ") + msg.substr(0, 2000));

    // --- Incoming text chat on the peer MESSAGE channel -------------------------
    //
    // Counterpart to VoiceBridge::SendRoomMessage. ODIN delivers peer messages as
    // an RPC (the room only exposes on_datagram and on_rpc, and messages are not
    // datagrams), carrying the sender's peer_id and our base64 payload. Decode and
    // hand it to the same TextChat entry point the old datagram path used, so all
    // the downstream logic - parsing, proximity, mute, rate limit, forwarding to
    // the app - is unchanged.
    //
    // CONFIRMED WIRE FORMAT (captured live, 2026-09-04):
    //
    //   {"MessageReceived":{"sender_peer_id":23,"message":[56,49,82,68,...]}}
    //
    // Two things differ from what a reading of odin.h suggests, and BOTH were
    // wrong in the first attempt - which is why the messages were arriving the
    // whole time and still not showing:
    //   1. the sender field is "sender_peer_id", NOT "peer_id"
    //   2. "message" is a JSON ARRAY OF BYTE VALUES, not a quoted string
    // Those bytes are the ASCII of our base64 text, so the decode is: read the
    // int array -> chars -> base64-decode -> original datagram bytes. Verified:
    // the result starts with our 0xF3 0x54 0x43 0x01 magic.
    if (msg.find("\"MessageReceived\"") != string::npos)
    {
        uint32_t fromPeer = 0;
        const size_t pidKey = msg.find("\"sender_peer_id\"");
        if (pidKey != string::npos)
        {
            size_t p = pidKey + strlen("\"sender_peer_id\"");
            while (p < msg.size() && (msg[p] == ':' || msg[p] == ' ')) p++;
            for (; p < msg.size() && msg[p] >= '0' && msg[p] <= '9'; p++)
                fromPeer = fromPeer * 10 + (uint32_t)(msg[p] - '0');
        }

        const size_t mKey = msg.find("\"message\"");
        if (mKey != string::npos)
        {
            const size_t lb = msg.find('[', mKey);
            const size_t rb = (lb == string::npos) ? string::npos : msg.find(']', lb);
            if (lb != string::npos && rb != string::npos && rb > lb)
            {
                // "message":[N,N,N,...] -> each N is one ASCII char of the base64.
                string b64;
                b64.reserve((rb - lb) / 3);
                unsigned cur = 0;
                bool haveDigit = false;
                for (size_t i = lb + 1; i <= rb; i++)
                {
                    const char c = msg[i];
                    if (c >= '0' && c <= '9') { cur = cur * 10 + (unsigned)(c - '0'); haveDigit = true; }
                    else if (c == ',' || c == ']')
                    {
                        if (haveDigit && cur < 256) b64 += (char)cur;
                        cur = 0; haveDigit = false;
                    }
                }

                auto dec = [](char c) -> int {
                    if (c >= 'A' && c <= 'Z') return c - 'A';
                    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
                    if (c >= '0' && c <= '9') return c - '0' + 52;
                    if (c == '+') return 62;
                    if (c == '/') return 63;
                    return -1;
                };
                std::vector<uint8_t> out;
                out.reserve((b64.size() / 4) * 3);
                int acc = 0, bits = 0;
                for (char c : b64)
                {
                    const int d = dec(c);
                    if (d < 0) continue;          // '=' padding / whitespace
                    acc = (acc << 6) | d;
                    bits += 6;
                    if (bits >= 8)
                    {
                        bits -= 8;
                        out.push_back((uint8_t)((acc >> bits) & 0xFF));
                    }
                }

                if (out.size() >= 4 &&
                    out[0] == TextChat::kMagic[0] && out[1] == TextChat::kMagic[1] &&
                    out[2] == TextChat::kMagic[2] && out[3] == TextChat::kMagic[3])
                {
                    // Which ROOM this arrived on decides whether it is worldwide,
                    // not the channel byte the sender put in the payload. A message
                    // off the global room is global by definition, and trusting the
                    // sender's byte instead would let a crafted payload from another
                    // server present itself as Nearby - which the whole server-scoped
                    // room design exists to prevent.
                    bool fromGlobal = false;
                    {
                        lock_guard<mutex> lock(gGlobalRoomMutex);
                        fromGlobal = (gGlobalRoom != nullptr && room == gGlobalRoom);
                    }
                    VLogF("[voice] chat RPC recv from peer %u (%zu bytes)%s",
                          fromPeer, out.size(), fromGlobal ? " [global room]" : "");
                    TextChat::HandleIncomingDatagram(fromPeer, out.data(),
                                                     (uint32_t)out.size(), fromGlobal);
                }
                else
                {
                    VLogF("[voice] chat RPC recv from peer %u: %zu bytes but magic did not match",
                          fromPeer, out.size());
                }
                return;
            }
        }
    }

    // Everything below this point belongs to the VOICE room only.
    //
    // The global text room shares this callback, and its RPCs must not be allowed
    // to fall through: "Joined" would overwrite gOwnPeerId with the global room's
    // peer id (they are numbered per-room), which is the id the encoder and the
    // own-echo filter depend on. That would break voice outright.
    {
        bool isGlobal = false;
        {
            lock_guard<mutex> lock(gGlobalRoomMutex);
            isGlobal = (gGlobalRoom != nullptr && room == gGlobalRoom);
        }
        if (isGlobal)
        {
            // The room is only usable once this lands - see gGlobalPending.
            if (msg.find("\"Joined\"") != string::npos)
            {
                gGlobalRoomJoined.store(true);
                VLog("[voice] global text room JOINED - flushing queued messages");

                std::vector<std::vector<unsigned char>> pending;
                {
                    lock_guard<mutex> lock(gGlobalRoomMutex);
                    pending.swap(gGlobalPending);
                    for (const auto& p : pending)
                    {
                        const string j = BuildChatRpc(p.data(), (unsigned)p.size());
                        const bool ok = gGlobalRoom &&
                            odin_room_send_rpc(gGlobalRoom, j.c_str()) == ODIN_ERROR_SUCCESS;
                        VLogF("[voice] GLOBAL queued send %s (%zu bytes)",
                              ok ? "ok" : "FAILED", p.size());
                    }
                }
            }
            else if (msg.find("\"RoomLeft\"") != string::npos)
            {
                gGlobalRoomJoined.store(false);
            }
            return;   // nothing else in this function applies to the text room
        }
    }

    // {"Joined":{"own_peer_id":N,...}} - minimal hand-parse for the one number we need.
    const size_t key = msg.find("\"own_peer_id\":");
    if (key != string::npos)
    {
        uint32_t id = 0;
        bool haveDigit = false;
        for (size_t i = key + strlen("\"own_peer_id\":"); i < msg.size() && msg[i] >= '0' && msg[i] <= '9'; i++)
        {
            id = id * 10 + (uint32_t)(msg[i] - '0');
            haveDigit = true;
        }
        if (haveDigit && id != 0)
        {
            gOwnPeerId = id;

            // If we ever received our own echo before learning our id, a decoder for it
            // exists; remove it so it cannot be mixed.
            {
                lock_guard<mutex> lock(gDecoderMutex);
                auto it = gDecoders.find(id);
                if (it != gDecoders.end())
                {
                    odin_decoder_free(it->second);
                    gDecoders.erase(it);
                    VLogF("[voice] removed own-peer decoder %u", id);
                }
            }

            CreateEncoderForPeer(id);
        }

        // The Joined RPC also carries a "peers":[...] array of everyone ALREADY in
        // the room when we connected. PeerJoined only fires for peers arriving
        // AFTER us, so without this the roster overlay would miss anyone who was
        // here first. Walk every {"peer_id":N,...,"user_id":"Name"} object in the
        // array and seed gPeerNames the same way PeerJoined does.
        {
            size_t scan = msg.find("\"peers\"");
            if (scan != string::npos)
            {
                while (true)
                {
                    size_t pidPos = msg.find("\"peer_id\"", scan);
                    if (pidPos == string::npos)
                        break;
                    size_t p = pidPos + 9;
                    while (p < msg.size() && (msg[p] == ':' || msg[p] == ' ')) p++;
                    uint32_t pid = 0;
                    bool havePid = false;
                    for (; p < msg.size() && msg[p] >= '0' && msg[p] <= '9'; p++)
                    {
                        pid = pid * 10 + (uint32_t)(msg[p] - '0');
                        havePid = true;
                    }
                    size_t uidPos = msg.find("\"user_id\"", pidPos);
                    scan = pidPos + 9;   // advance regardless, so we can't loop forever
                    if (!havePid || pid == 0 || uidPos == string::npos)
                        continue;
                    size_t v = uidPos + 9;
                    while (v < msg.size() && (msg[v] == ':' || msg[v] == ' ')) v++;
                    if (v >= msg.size() || msg[v] != '"')
                        continue;
                    v++;
                    size_t vEnd = v;
                    while (vEnd < msg.size() && msg[vEnd] != '"') vEnd++;
                    if (vEnd <= v)
                        continue;
                    const string name = StripSessionTag(msg.substr(v, vEnd - v));
                    if (pid == gOwnPeerId)          // ourselves - the self row handles us
                        continue;
                    lock_guard<mutex> lock(gPeerMutex);
                    gPeerNames[pid] = name;
                    VLogF("[voice] existing peer %u in room: \"%s\"", pid, name.c_str());
                }
            }
        }
    }

    // Parse PeerJoined RPCs to build the peer_id -> name map.
    // The ODIN gateway sends separate RPC messages for each peer that joins:
    //   {"PeerJoined":{"peer_id":6,"user_id":"Jacob"}}
    // The "user_id" field is what we set as "uid" in the token payload (the player's
    // display name from voice_player_name in config). We also handle PeerLeft to clean up.
    if (msg.find("\"PeerJoined\"") != string::npos)
    {
        // Extract peer_id
        size_t pidPos = msg.find("\"peer_id\"");
        if (pidPos != string::npos)
        {
            uint32_t pid = 0;
            size_t numStart = pidPos + 9;
            while (numStart < msg.size() && (msg[numStart] == ':' || msg[numStart] == ' '))
                numStart++;
            bool haveDigit = false;
            for (size_t i = numStart; i < msg.size() && msg[i] >= '0' && msg[i] <= '9'; i++)
            {
                pid = pid * 10 + (uint32_t)(msg[i] - '0');
                haveDigit = true;
            }

            // Extract user_id (the player's display name)
            size_t uidPos = msg.find("\"user_id\"");
            if (uidPos != string::npos && haveDigit && pid != 0)
            {
                size_t valStart = uidPos + 9;
                while (valStart < msg.size() && (msg[valStart] == ':' || msg[valStart] == ' '))
                    valStart++;
                if (valStart < msg.size() && msg[valStart] == '"')
                {
                    valStart++;
                    size_t valEnd = valStart;
                    while (valEnd < msg.size() && msg[valEnd] != '"')
                        valEnd++;
                    if (valEnd > valStart)
                    {
                        string name = StripSessionTag(msg.substr(valStart, valEnd - valStart));
                        if (!name.empty())
                        {
                            lock_guard<mutex> lock(gPeerMutex);
                            gPeerNames[pid] = name;
                            VLogF("[voice] peer %u joined: \"%s\"", pid, name.c_str());
                        }
                    }
                }
            }
        }
    }

    // Parse PeerLeft RPCs to clean up the peer map
    //   {"PeerLeft":{"peer_id":6}}
    if (msg.find("\"PeerLeft\"") != string::npos)
    {
        size_t pidPos = msg.find("\"peer_id\"");
        if (pidPos != string::npos)
        {
            uint32_t pid = 0;
            size_t numStart = pidPos + 9;
            while (numStart < msg.size() && (msg[numStart] == ':' || msg[numStart] == ' '))
                numStart++;
            bool haveDigit = false;
            for (size_t i = numStart; i < msg.size() && msg[i] >= '0' && msg[i] <= '9'; i++)
            {
                pid = pid * 10 + (uint32_t)(msg[i] - '0');
                haveDigit = true;
            }
            if (haveDigit && pid != 0)
            {
                lock_guard<mutex> lock(gPeerMutex);
                gPeerNames.erase(pid);
                gPeerLastActive.erase(pid);
                gPeerLastPacket.erase(pid);
                VLogF("[voice] peer %u left", pid);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Voice overlay - a frameless, per-pixel-alpha panel, top-center. NO background
// box: text is drawn straight onto the scene with a soft dark shadow so it stays
// readable over bright scenery (UpdateLayeredWindow with a 32-bit premultiplied
// ARGB surface).
//
// What shows, and when (each line fades in/out on its own alpha):
//   - Nobody near, not talking: a faint "Voice chat connected" line.
//   - A player enters voice range: their name fades in, holds ~3 s, fades out.
//   - A player is talking: a mic icon + their name fade in, hold while they
//     speak, and fade out ~1 s after they stop.
//   - A player in range but silent (past the intro): nothing.
//   - Ourselves: shown (name, green mic) only while holding V.
//
// Signals:
//   - presence: gPeerLastPacket within ~3 s (ODIN streams packets for every live
//     peer, so this catches ungraceful disconnects a PeerLeft RPC would miss).
//   - talking: gPeerLastActive - set in the playback loop only for decoded
//     frames that clear a speech-level gate (comfort noise doesn't count).
//   - self talking: gPTTDown (the V key).
// ---------------------------------------------------------------------------

// One eased 0..1 fade value with independent rise/fall rates.
struct FadeVal
{
    float v = 0.0f;
    void step(bool target, float dtMs, float riseMs, float fallMs)
    {
        const float rate = target ? (dtMs / riseMs) : -(dtMs / fallMs);
        v += rate;
        if (v < 0.0f) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
    }
};
// Where the who's-talking list goes: top centre of the GAME's client area (windowed, moved, a second
// monitor), not the desktop's. Falls back to the desktop when the game window is not found.
static BOOL CALLBACK VoiceFindGameWindow(HWND h, LPARAM l)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(h)) return TRUE;
    wchar_t cls[32];
    if (!GetClassNameW(h, cls, 32) || wcscmp(cls, L"UnrealWindow") != 0) return TRUE;
    *reinterpret_cast<HWND*>(l) = h;
    return FALSE;
}
static POINT VoiceOverlayOrigin(int W)
{
    HWND game = nullptr;
    EnumWindows(VoiceFindGameWindow, reinterpret_cast<LPARAM>(&game));
    RECT cr{};
    POINT org{ 0, 0 };
    if (game && GetClientRect(game, &cr) && ClientToScreen(game, &org) && cr.right > 200)
        return { org.x + (cr.right - W) / 2, org.y + 14 };
    RECT desktop;
    GetWindowRect(GetDesktopWindow(), &desktop);
    return { (desktop.right - W) / 2, 14 };
}

static DWORD WINAPI WhosTalkingOverlayThread(LPVOID)
{
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"RVVoiceOverlay";
    static bool classRegistered = false;
    if (!classRegistered)
    {
        RegisterClassW(&wc);
        classRegistered = true;
    }

    // Fixed-size layered surface; content is drawn centered/among the top rows and
    // the rest stays fully transparent, so an oversized canvas costs nothing.
    const int W = 460, H = 320;
    const int rowH = 26;
    const int shadowOff = 1;   // text drop-shadow offset (px)

    POINT origin = VoiceOverlayOrigin(W);
    int winX = origin.x, winY = origin.y;
    ULONGLONG lastPlaced = GetTickCount64();

    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName, L"", WS_POPUP,
        winX, winY, W, H, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd)
        return 0;
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);

    // --- 32-bit top-down DIB we render into, then push with UpdateLayeredWindow ---
    HDC screenDC = GetDC(nullptr);
    HDC memDC    = CreateCompatibleDC(screenDC);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = W;
    bi.bmiHeader.biHeight      = -H;         // top-down
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(screenDC, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HBITMAP oldBmp = (HBITMAP)SelectObject(memDC, dib);
    ReleaseDC(nullptr, screenDC);

    // ANTIALIASED (not CLEARTYPE): subpixel-LCD text does not composite correctly
    // through a per-pixel-alpha layered window - it fringes. Bold + big so names
    // stay legible over bright, busy scenery.
    HFONT font = CreateFontW(21, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    HFONT oldFont = (HFONT)SelectObject(memDC, font);

    // Emoji glyphs (mic for talkers) need an emoji-capable face; plain "Segoe UI"
    // renders them as tofu boxes.
    HFONT emojiFont = CreateFontW(18, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI Emoji");

    SetBkMode(memDC, TRANSPARENT);

    // Per-entry animation state that must persist across frames. Keyed by peer_id;
    // kSelfKey is our own row.
    const uint32_t kSelfKey = 0xFFFFFFFFu;
    struct EntryAnim
    {
        uint64_t firstSeenMs = 0;   // when this peer first entered voice range
        FadeVal  fade;              // eased on-screen alpha for the row
        bool     seenThisFrame = false;
    };
    map<uint32_t, EntryAnim> anim;
    FadeVal idleFade;               // "Voice chat connected" line

    uint64_t lastFrameMs = GetTickCount64();

    // Draw UTF-16 text at (px,py) with a THICK opaque black halo (2px) so names
    // stay readable over any scenery, then the body glyph in `rgb`. GDI writes
    // RGB only; the per-row alpha fixup afterwards derives the alpha channel and
    // multiplies in the row's fade. `haloDark` marks pixels that are halo (so the
    // fixup can make them near-opaque regardless of their dark colour).
    auto paintText = [&](HFONT f, const wchar_t* s, int px, int py, COLORREF rgb)
    {
        if (!s || !*s) return;
        SelectObject(memDC, f);
        // Halo: 8 offsets at radius 1 (cheap) - enough black backing to read over
        // scenery once the fixup makes those pixels near-opaque.
        SetTextColor(memDC, RGB(1, 1, 1));   // (1,1,1) not (0,0,0): stays "painted" for the fixup
        static const int ox[8] = { -1, 0, 1,-1, 1,-1, 0, 1 };
        static const int oy[8] = { -1,-1,-1, 0, 0, 1, 1, 1 };
        for (int k = 0; k < 8; k++)
        {
            RECT r = { px + ox[k], py + oy[k], W, py + rowH + oy[k] };
            DrawTextW(memDC, s, -1, &r, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        }
        SetTextColor(memDC, rgb);
        RECT rb = { px, py, W, py + rowH };
        DrawTextW(memDC, s, -1, &rb, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    };

    // Turn everything drawn into rows [y0,y1) into proper premultiplied ARGB, with
    // the whole band's alpha scaled by `fade` (0..1). Painted pixels: bright body
    // glyphs -> near-opaque; dark halo -> ~85% opaque backing. Untouched -> clear.
    auto fixupBand = [&](int y0, int y1, float fade)
    {
        if (y0 < 0) y0 = 0;
        if (y1 > H) y1 = H;
        if (fade < 0.0f) fade = 0.0f;
        if (fade > 1.0f) fade = 1.0f;
        for (int y = y0; y < y1; y++)
        {
            uint8_t* px = (uint8_t*)bits + (size_t)y * W * 4;
            for (int x = 0; x < W; x++, px += 4)
            {
                if (px[3] != 0) continue;   // already fixed up by an earlier (overlapping) band
                const int b = px[0], g = px[1], r = px[2];
                const int lum = (r > g ? (r > b ? r : b) : (g > b ? g : b));
                if (lum == 0) { continue; }
                // Halo pixels are very dark (came from the (1,1,1) pass, AA'd up a
                // little). Give them a strong fixed backing alpha; give bright body
                // pixels an alpha from their own coverage.
                int alpha = (lum <= 40) ? 215 : (200 + (lum - 40) / 4);
                if (alpha > 255) alpha = 255;
                alpha = (int)(alpha * fade + 0.5f);
                px[0] = (uint8_t)((b * alpha) / 255);
                px[1] = (uint8_t)((g * alpha) / 255);
                px[2] = (uint8_t)((r * alpha) / 255);
                px[3] = (uint8_t)alpha;
            }
        }
    };

    // Composite a rounded dark "pill" UNDER whatever is already in the DIB for the
    // rect [x0,y0)-(x1,y1). Text/halo were written by fixupBand as premultiplied
    // ARGB; here we blend a dark plate beneath them so bright scenery can't bleed
    // through. `fade` scales the whole plate's opacity so it appears/disappears with
    // its row. `rad` is the corner radius in px.
    auto underlayPill = [&](int x0, int y0, int x1, int y1, int rad, float fade)
    {
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > W) x1 = W;
        if (y1 > H) y1 = H;
        if (fade < 0.0f) fade = 0.0f;
        if (fade > 1.0f) fade = 1.0f;
        // plate colour + base opacity (~65%)
        const int pr = 15, pg = 17, pb = 23;
        const float baseA = 0.65f * fade;
        if (baseA <= 0.003f) return;
        const int r2 = rad * rad;
        for (int y = y0; y < y1; y++)
        {
            const int dyTop = (y0 + rad) - y;         // >0 only in the top-corner band
            const int dyBot = y - (y1 - 1 - rad);     // >0 only in the bottom-corner band
            uint8_t* row = (uint8_t*)bits + (size_t)y * W * 4;
            for (int x = x0; x < x1; x++)
            {
                // rounded-corner coverage (1.0 inside, 0.0 outside, soft 1px edge)
                float cov = 1.0f;
                const int dxL = (x0 + rad) - x;
                const int dxR = x - (x1 - 1 - rad);
                int cx = 0, cy = 0;
                if (dxL > 0 && dyTop > 0) { cx = dxL; cy = dyTop; }
                else if (dxR > 0 && dyTop > 0) { cx = dxR; cy = dyTop; }
                else if (dxL > 0 && dyBot > 0) { cx = dxL; cy = dyBot; }
                else if (dxR > 0 && dyBot > 0) { cx = dxR; cy = dyBot; }
                if (cx || cy)
                {
                    const int d2 = cx * cx + cy * cy;
                    if (d2 > r2 + rad) cov = 0.0f;
                    else if (d2 > r2 - rad) cov = 0.5f;   // cheap 1px antialias ring
                }
                if (cov <= 0.0f) continue;

                uint8_t* px = row + x * 4;
                const float plateA = baseA * cov;              // 0..~0.65
                const int   dstA   = px[3];                    // premultiplied dst alpha
                // out = plate (under) OVER-composited with dst (over):
                //   outA   = dstA + plateA*(1-dstA)
                //   outRGB = dstRGB(premult) + plateRGB*plateA*(1-dstA)
                const float keep = (1.0f - (dstA / 255.0f));
                const float addA = plateA * keep;             // 0..1
                const int   ai   = (int)(addA * 255.0f + 0.5f);
                int nb = px[0] + (int)(pb * addA + 0.5f);
                int ng = px[1] + (int)(pg * addA + 0.5f);
                int nr = px[2] + (int)(pr * addA + 0.5f);
                int na = dstA + ai;
                px[0] = (uint8_t)(nb > 255 ? 255 : nb);
                px[1] = (uint8_t)(ng > 255 ? 255 : ng);
                px[2] = (uint8_t)(nr > 255 ? 255 : nr);
                px[3] = (uint8_t)(na > 255 ? 255 : na);
            }
        }
    };

    // Measure the on-screen width of a string in `font` so a pill can hug it.
    auto textWidth = [&](HFONT f, const wchar_t* s) -> int
    {
        if (!s || !*s) return 0;
        SelectObject(memDC, f);
        SIZE sz = {};
        GetTextExtentPoint32W(memDC, s, (int)wcslen(s), &sz);
        return sz.cx;
    };

    VLog("[voice] voice overlay started");

    while (gVoiceRunning && !ShutdownGuard::IsShuttingDown())
    {
        const uint64_t nowMs = GetTickCount64();
        const float dtMs = (float)(nowMs - lastFrameMs);
        lastFrameMs = nowMs;

        // Re-assert topmost every ~1s. WS_EX_TOPMOST at creation is NOT sticky:
        // any window that goes topmost AFTER us (Discord / Steam / GeForce overlay,
        // Game Bar, a toast, the game toggling display mode) can sit above us and
        // our layered window silently sinks behind it - "we don't see the overlay
        // like before". SWP_NOACTIVATE keeps focus on the game; no move/resize.
        {
            static uint64_t sLastTopmost = 0;
            if (nowMs - sLastTopmost >= 1000)
            {
                sLastTopmost = nowMs;
                SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                    SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            }
        }

        // --- OVERLAY Z-ORDER DIAGNOSTIC (every ~3s) --------------------------------
        // Logs: our HWND, its style/exstyle, rect, IsWindowVisible, whether it still
        // carries WS_EX_TOPMOST, and identifies the window DIRECTLY ABOVE us in the
        // z-order (its class, title, owning process exe). If something is covering
        // the overlay, this names it. Cheap: a few Win32 queries once every 3s.
        {
            static uint64_t sLastZLog = 0;
            if (nowMs - sLastZLog >= 3000)
            {
                sLastZLog = nowMs;

                RECT wr = {}; GetWindowRect(hwnd, &wr);
                const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
                const LONG_PTR st = GetWindowLongPtrW(hwnd, GWL_STYLE);
                const bool vis = IsWindowVisible(hwnd) != 0;
                const bool iconic = IsIconic(hwnd) != 0;

                char zb[320];
                _snprintf_s(zb, sizeof(zb), _TRUNCATE,
                    "hwnd=%p vis=%d iconic=%d topmost=%d layered=%d rect=(%ld,%ld)-(%ld,%ld) ex=0x%08llx st=0x%08llx",
                    (void*)hwnd, vis ? 1 : 0, iconic ? 1 : 0,
                    (ex & WS_EX_TOPMOST) ? 1 : 0, (ex & WS_EX_LAYERED) ? 1 : 0,
                    wr.left, wr.top, wr.right, wr.bottom,
                    (unsigned long long)ex, (unsigned long long)st);
                RVLog::Line("OVERLAYZ", zb);

                // Walk UP the z-order from our window; the first *visible* non-tool
                // window whose rect overlaps ours is what a user would see on top.
                HWND above = hwnd;
                int hops = 0;
                for (;;)
                {
                    above = GetWindow(above, GW_HWNDPREV);   // PREV = higher in z-order
                    if (!above || ++hops > 40) break;
                    if (!IsWindowVisible(above)) continue;

                    RECT ar = {};
                    if (!GetWindowRect(above, &ar)) continue;
                    // does it actually cover any of our pixels?
                    const bool overlaps = !(ar.right <= wr.left || ar.left >= wr.right ||
                                            ar.bottom <= wr.top || ar.top >= wr.bottom);
                    if (!overlaps) continue;

                    wchar_t cls[128] = {}; GetClassNameW(above, cls, 128);
                    wchar_t ttl[160] = {}; GetWindowTextW(above, ttl, 160);
                    const LONG_PTR aex = GetWindowLongPtrW(above, GWL_EXSTYLE);

                    DWORD apid = 0; GetWindowThreadProcessId(above, &apid);
                    wchar_t exe[MAX_PATH] = L"?";
                    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, apid);
                    if (hp)
                    {
                        DWORD n = MAX_PATH;
                        QueryFullProcessImageNameW(hp, 0, exe, &n);
                        CloseHandle(hp);
                    }

                    // narrow to just the exe name
                    const wchar_t* slash = wcsrchr(exe, L'\\');
                    const wchar_t* exeName = slash ? slash + 1 : exe;

                    char clsA[128], ttlA[160], exeA[128];
                    WideCharToMultiByte(CP_UTF8, 0, cls,     -1, clsA, sizeof(clsA), 0, 0);
                    WideCharToMultiByte(CP_UTF8, 0, ttl,     -1, ttlA, sizeof(ttlA), 0, 0);
                    WideCharToMultiByte(CP_UTF8, 0, exeName, -1, exeA, sizeof(exeA), 0, 0);

                    char cb[420];
                    _snprintf_s(cb, sizeof(cb), _TRUNCATE,
                        "  COVERED BY: hwnd=%p pid=%lu exe='%s' class='%s' title='%s' topmost=%d layered=%d rect=(%ld,%ld)-(%ld,%ld)",
                        (void*)above, apid, exeA, clsA, ttlA,
                        (aex & WS_EX_TOPMOST) ? 1 : 0, (aex & WS_EX_LAYERED) ? 1 : 0,
                        ar.left, ar.top, ar.right, ar.bottom);
                    RVLog::Line("OVERLAYZ", cb);
                    break;
                }
                if (hops > 40 || !above)
                {
                    char nb[96];
                    _snprintf_s(nb, sizeof(nb), _TRUNCATE,
                        "  nothing visible found covering the overlay (hops=%d)", hops);
                    RVLog::Line("OVERLAYZ", nb);
                }
            }
        }

        // --- timing knobs ---
        const uint64_t talkTimeoutMs     = 250;    // "still talking" grace (jitter tail)
        const uint64_t presenceTimeoutMs = 3000;   // "still in the room" (packet keepalive)
        const uint64_t pruneMs           = 10000;  // drop peer maps entirely after this
        const uint64_t introHoldMs       = 15000;  // how long a name stays after coming into range
        const float    fadeInMs          = 180.0f;
        const float    fadeOutMs         = 700.0f;

        // --- Collect current voice peers we've heard from recently. Name from
        //     gPeerNames, else "Player <id>". "talking" = recent speech-gated
        //     audio (gPeerLastActive). ---
        struct RosterEntry { uint32_t key; string name; bool isSelf; bool talking; bool muted = false; bool named = false; };
        vector<RosterEntry> roster;
        {
            const uint32_t ownId = gOwnPeerId.load();
            lock_guard<mutex> lock(gPeerMutex);
            for (const auto& p : gPeerLastPacket)
            {
                const uint32_t pid = p.first;
                if (pid == ownId) continue;
                if (nowMs - p.second >= presenceTimeoutMs) continue;

                auto nameIt = gPeerNames.find(pid);
                string name = (nameIt != gPeerNames.end() && !nameIt->second.empty())
                            ? nameIt->second
                            : ("Player " + std::to_string(pid));
                auto act = gPeerLastActive.find(pid);
                bool talking = (act != gPeerLastActive.end() && nowMs - act->second < talkTimeoutMs);
                roster.push_back({pid, name, false, talking, false, nameIt != gPeerNames.end() && !nameIt->second.empty()});
            }

            // Prune the TIMESTAMP maps for peers we haven't heard from in a while,
            // so presence/talking logic stays cheap and a stray late packet can't
            // flip someone back to "present" for one frame.
            //
            // Do NOT prune gPeerNames here. A peer_id -> name entry comes from the
            // PeerJoined RPC, which fires ONCE when they join the ODIN room - not
            // when they wander back into voice range. Proximity is client-side; ODIN
            // still considers them joined the whole time. If we drop the name on a
            // proximity timeout, a re-approach has no name to show and falls back to
            // "Player <id>". gPeerNames is bounded by the room size (a handful) and
            // is cleared properly by the PeerLeft RPC / room teardown.
            for (auto it = gPeerLastPacket.begin(); it != gPeerLastPacket.end(); )
            {
                if (nowMs - it->second >= pruneMs && it->first != ownId)
                {
                    gPeerLastActive.erase(it->first);
                    it = gPeerLastPacket.erase(it);
                }
                else ++it;
            }
        }

        // Proximity filter: reported live, players were seeing names of people who weren't
        // actually near them. Root cause: gPeerLastPacket above tracks "have we heard a
        // datagram from this peer recently," which is true for EVERYONE in the shared ODIN
        // room, not just people actually within voice_range in-game - ODIN streams packets
        // continuously to every room member regardless of distance and only attenuates
        // VOLUME by proximity internally, it never stops delivering packets from someone far
        // away. The roster above was never actually proximity-filtered, just room-presence-
        // filtered, which is a much larger set. Reuses the exact same odin-scaled distance
        // math VoicePositionThread's open-mic detection already uses (odin-scaled: >=1.0
        // means outside voice_range) - separate lock acquisition (gDecoderMutex, never held
        // at the same time as gPeerMutex above - this file never nests those two, and
        // shouldn't start here) rather than nesting locks. A peer who hasn't sent a position
        // yet (their very first datagrams) or has no decoder at all is kept rather than
        // hidden - same "never silently drop a peer for lacking position data" rule the
        // panning/distance-fade code already follows - so a genuinely-nearby brand-new peer
        // never flickers out of the list for a frame just because their position hasn't
        // arrived yet.
        // Gate on gLocalPosValid, not gLocalFacingValid. The two are set by DIFFERENT
        // calls (SafeGetPawnForwardRight vs the position write), so facing-valid does
        // NOT actually imply the position has been published - and filtering by
        // distance against the {0,0,0} default hides every genuinely-nearby peer,
        // since the origin is ~14 odin units from where players actually stand.
        if (gLocalPosValid.load())
        {
            const float localX = gLocalPosX.load(), localY = gLocalPosY.load(), localZ = gLocalPosZ.load();
            lock_guard<mutex> dlock(gDecoderMutex);
            roster.erase(std::remove_if(roster.begin(), roster.end(), [&](const RosterEntry& e)
            {
                auto decIt = gDecoders.find(e.key);
                if (decIt == gDecoders.end() || !decIt->second)
                    return false;   // no decoder yet - keep, don't penalize a brand-new peer

                // KO'd / spectating (their 0x04 mask, see VoicePositionThread): never "nearby".
                {
                    OdinPosition flag;
                    uint32_t fn = 1;
                    if (odin_decoder_get_positions(decIt->second, 0x04, &flag, &fn) == ODIN_ERROR_SUCCESS && fn > 0 && flag.x >= 0.5f)
                        return true;
                }

                OdinPosition peerPos;
                uint32_t n = 1;
                if (odin_decoder_get_positions(decIt->second, 0x01, &peerPos, &n) != ODIN_ERROR_SUCCESS || n == 0)
                    return false;   // no position yet - keep, same reasoning as above

                const float dx = peerPos.x - localX, dy = peerPos.y - localY, dz = peerPos.z - localZ;
                return (dx * dx + dy * dy + dz * dz) >= 1.0f;   // odin-scaled: outside voice_range
            }), roster.end());
        }

        // Voice chat switched off live: nothing to show. Clearing the roster here also
        // makes the NEAR diff below tell the launcher everyone has gone.
        const bool voiceOff = gVoiceUserOff.load();
        if (voiceOff)
            roster.clear();

        if (VoiceControls::Enabled())
        {
            std::vector<VoiceControls::Peer> controlsPeers;
            if (!VoiceBridge::InGlobalFallbackRoom())
                for (const auto& e : roster)
                    if (!IsAnonymousName(e.name) || e.talking)
                        controlsPeers.push_back({e.name, e.talking, e.named});
            VoiceControls::PublishPeers(controlsPeers);
        }

        // --- Publish the nearby roster to the launcher ---------------------------
        //
        // Why here: the launcher's "Nearby Players" list was almost always empty even
        // when someone was standing right next to you. The ONLY place that ever sent a
        // NEAR| line was TextChat's datagram handler, so a player showed up in the app
        // exclusively if they TYPED IN CHAT - walk up to someone silently and the app
        // never heard about them. The in-game voice overlay had it right the whole time
        // because it builds its own roster on this thread from ODIN presence + the
        // proximity filter directly above, independent of chat.
        //
        // So drive the app from the same roster the overlay draws: at this point
        // `roster` is exactly "peers present in the room AND within voice_range", which
        // is the definition the app's Nearby tab wants. Self is already excluded above
        // (pid == ownId is skipped) and is not added until further below.
        //
        // Diffed against the last published set so we only send on an actual transition
        // - this thread ticks continuously and a line per peer per frame would flood the
        // pipe. A name that drops out of the roster (walked away, left the room, voice
        // timed out) sends NEAR|<name>|0, which is what the launcher turns into a
        // "recent player" now.
        {
            static std::set<std::string> s_LastNearNames;
            std::set<std::string> cur;

            // Same cross-server rule the nearby TEXT path uses: while the room is not
            // provably this server's own room, "nearby" cannot be established at all -
            // proximity is measured in raw world coordinates that carry no server
            // identity, so a player on another server standing at similar coordinates
            // reads as adjacent. Publishing an EMPTY set (rather than skipping the block)
            // matters: it lets the loop below emit NEAR|<name>|0 for anyone previously
            // listed, so the launcher clears them out instead of leaving a stale row
            // pinned in the Nearby tab.
            if (!VoiceBridge::InGlobalFallbackRoom())
            {
                for (const RosterEntry& e : roster)
                    if (!e.isSelf && !e.name.empty())
                    {
                        // Anonymous peers only appear in the launcher Nearby box while
                        // actively talking, so their name can't be used to stream-snipe.
                        if (IsAnonymousName(e.name) && !e.talking)
                            continue;
                        cur.insert(e.name);
                    }
            }

            for (const std::string& n : cur)
                if (!s_LastNearNames.count(n))
                    Bridge::Send("NEAR|" + n + "|1");

            for (const std::string& n : s_LastNearNames)
                if (!cur.count(n))
                    Bridge::Send("NEAR|" + n + "|0");

            s_LastNearNames.swap(cur);
        }

        // Ourselves - a row while holding V, OR while the hands-free open-mic window is
        // active (see gOpenMicWindowActive), OR continuously while manually muted. The
        // open-mic case gets "(open mic)" appended to the name so it's clear the mic is
        // live without a key press; the muted case gets "(muted)" and a distinct color (see
        // the muted flag on RosterEntry/DrawRow) so a player who steps away still sees the
        // reminder when they glance back - unlike talking/open-mic, this one must NOT fade
        // out on its own, only when the player unmutes. PTT/open-mic labels are baked
        // straight into the display string rather than threading a field through
        // EntryAnim/DrawRow (the fade-state map is keyed by kSelfKey, a fixed peer_id, not
        // by name, so a label change here doesn't disturb fade continuity); muted needed an
        // actual field since it also changes color, not just text.
        if (!voiceOff)
        {
            // Anonymous mode: use the random name, and ONLY show our own row while
            // PTT is actively held - no open-mic label, no muted reminder. The whole
            // point of anonymous is that nobody knows you're there unless you choose
            // to speak.
            const bool anon = gCfgAnonymousMode.load();
            const string& selfName = anon ? (gAnonName.empty() ? (EnsureAnonymousName(), gAnonName) : gAnonName) : gCfgPlayerName;
            const string& displayName = selfName.empty() ? (anon ? string("Anon") : string("You")) : selfName;
            const bool manuallyMuted = gVoiceMutedManually.load();
            // Open mic sending counts as talking too (owner 11-26: the overlay only lit up on V).
            const bool pttTalking = gPTTDown.load() || (gCfgOpenMic.load() && gOpenMicSending.load());
            const bool openMic = !pttTalking && gOpenMicWindowActive.load();
            if (anon)
            {
                // Anonymous: show while holding PTT, and also show a muted
                // reminder so the player knows their mic is off. No open-mic
                // row — open mic is disabled in anonymous mode.
                if (manuallyMuted)
                    roster.push_back({kSelfKey, displayName + " - mic muted", true, true, true});
                else if (pttTalking)
                    roster.push_back({kSelfKey, displayName, true, true});
            }
            else
            {
                if (manuallyMuted)
                    roster.push_back({kSelfKey, displayName + " - mic muted", true, true, true});
                else if (pttTalking)
                    roster.push_back({kSelfKey, displayName, true, true});
                else if (openMic)
                    roster.push_back({kSelfKey, displayName + " (open mic)", true, true});
            }
        }

        // --- Decide each entry's TARGET visibility, then ease its fade. ---
        // An entry is drawn if: it's talking, OR it's within introHoldMs of first
        // coming into range. Otherwise it fades out.
        for (auto& a : anim) a.second.seenThisFrame = false;

        struct DrawRow { string name; bool isSelf; bool talking; float alpha; bool muted = false; };
        vector<DrawRow> drawRows;

        for (const auto& e : roster)
        {
            EntryAnim& a = anim[e.key];
            a.seenThisFrame = true;
            if (a.firstSeenMs == 0)
                a.firstSeenMs = nowMs;

            // Only show a row while the person is actively talking (mic on), or
            // while our own mic is manually muted (a useful self-status reminder).
            // "In range" proximity intros are hidden now - the overlay should only
            // appear when someone is actually speaking.
            const bool target = e.talking || e.muted;
            a.fade.step(target, dtMs, fadeInMs, fadeOutMs);

            if (a.fade.v > 0.004f)
                drawRows.push_back({e.name, e.isSelf, e.talking, a.fade.v, e.muted});
        }

        // Age out anim entries whose peer is gone AND whose fade has finished, so
        // firstSeenMs resets (a re-approach gets a fresh intro).
        for (auto it = anim.begin(); it != anim.end(); )
        {
            if (!it->second.seenThisFrame && it->second.fade.v <= 0.004f)
                it = anim.erase(it);
            else
            {
                if (!it->second.seenThisFrame)
                    it->second.fade.step(false, dtMs, fadeInMs, fadeOutMs);
                ++it;
            }
        }

        // Show "Voice chat connected" for a few seconds right after we actually
        // join the ODIN room (own_peer_id becomes non-zero). It then fades out,
        // and the overlay only reappears when someone talks.
        static uint32_t sLastOwnPeerId = 0;
        static uint64_t sJoinedAtMs = 0;
        const uint32_t ownPeerId = gOwnPeerId.load();
        if (ownPeerId != 0 && sLastOwnPeerId == 0)
            sJoinedAtMs = nowMs;
        sLastOwnPeerId = ownPeerId;

        const uint64_t kConnectedNotifyMs = 4000;
        const bool showConnected = (ownPeerId != 0) && (nowMs - sJoinedAtMs < kConnectedNotifyMs);
        const bool idle = showConnected;
        idleFade.step(idle, dtMs, 220.0f, 500.0f);

        // Off: drop everything immediately rather than fading, so the overlay window
        // hides on this frame (nLines == 0 below).
        if (voiceOff)
        {
            anim.clear();
            drawRows.clear();
            idleFade.v = 0.0f;
        }

        // Stable order: talkers first, then alphabetical.
        std::sort(drawRows.begin(), drawRows.end(), [](const DrawRow& a, const DrawRow& b) {
            if (a.talking != b.talking) return a.talking;
            return a.name < b.name;
        });

        // --- Cheap change-detection: build a signature of exactly what would be
        //     drawn this frame (names, talk flags, alpha to ~1/16, idle alpha).
        //     If it's identical to last frame, skip the entire redraw + blit -
        //     the overlay only costs CPU while something is actually animating. ---
        static string  sPrevSig;
        static bool    sHavePrev = false;
        string sig;
        sig.reserve(64 + drawRows.size() * 24);
        {
            char hdr[32];
            _snprintf_s(hdr, sizeof(hdr), _TRUNCATE, "i%d;", (int)(idleFade.v * 16.0f + 0.5f));
            sig += hdr;
            // Game in front or not is part of "what's on screen": without it a still list (nobody talking,
            // e.g. right after muting) skipped the frame below - and with it the hide-on-alt-tab check - so
            // the overlay stayed on top of the desktop / launcher / Discord.
            sig += GameHasFocus() ? "F;" : "f;";
            for (const auto& r : drawRows)
            {
                char b[24];
                _snprintf_s(b, sizeof(b), _TRUNCATE, "%d%d%d|", r.talking ? 1 : 0,
                    r.isSelf ? 1 : 0, (int)(r.alpha * 16.0f + 0.5f));
                sig += b;
                sig += r.name;
                sig += ';';
            }
        }
        // Follow the game window, and stay above the other overlays (the spectate HUD re-asserts its own
        // place on top twice a second, which used to bury this list while spectating).
        bool placeChanged = false;
        if (GetTickCount64() - lastPlaced >= 1000)
        {
            lastPlaced = GetTickCount64();
            const POINT o = VoiceOverlayOrigin(W);
            placeChanged = o.x != winX || o.y != winY;
            winX = o.x; winY = o.y;
            if (IsWindowVisible(hwnd))
                SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        }
        if (sHavePrev && sig == sPrevSig && !placeChanged)
        {
            MSG m;
            while (PeekMessageW(&m, hwnd, 0, 0, PM_REMOVE))
                DispatchMessageW(&m);
            this_thread::sleep_for(chrono::milliseconds(50));
            continue;
        }
        sPrevSig = sig;
        sHavePrev = true;

        // --- Render frame into the DIB, one row at a time so each row's fade
        //     scales its own alpha band. Only clear/blit the height we use. ---
        const int leftX  = 14;
        const int iconW  = 22;
        const int topPad = 10;
        int rowY = topPad;

        const bool idleVisible = idleFade.v > 0.004f;
        const int nLines = (idleVisible ? 1 : 0) + (int)drawRows.size();
        int usedH = topPad + nLines * rowH + 6;
        if (nLines == 0) usedH = 1;   // collapse to a transparent 1px line when quiet
        if (usedH < 1)   usedH = 1;
        if (usedH > H)   usedH = H;
        memset(bits, 0, (size_t)W * usedH * 4);   // clear only what we draw into

        // Hide the overlay window completely when there is nothing to show.
        // Bringing it back is cheap; SW_SHOWNOACTIVATE keeps it from stealing focus.
        // Also hidden while the player is in another window (alt-tab): only over the game.
        static bool sWindowVisible = true;
        if (nLines == 0 || !GameHasFocus())
        {
            if (sWindowVisible)
            {
                ShowWindow(hwnd, SW_HIDE);
                sWindowVisible = false;
            }
        }
        else
        {
            if (!sWindowVisible)
            {
                ShowWindow(hwnd, SW_SHOWNOACTIVATE);
                sWindowVisible = true;
            }
        }

        // pill geometry: a little margin left of the icon, a little past the name.
        const int pillPadX = 8;     // horizontal padding inside the pill
        const int pillPadY = 3;     // vertical padding
        const int pillRad  = 9;
        const int nameX    = leftX + iconW + 4;

        if (idleFade.v > 0.004f)
        {
            const wchar_t* label = L"Voice chat connected";
            const int tw = textWidth(font, label);
            const int px0 = leftX - pillPadX;
            const int px1 = nameX + tw + pillPadX;
            const int py0 = rowY + 1 - pillPadY;
            const int py1 = rowY + rowH - 1 + pillPadY;

            paintText(emojiFont, L"\U0001F3A7", leftX, rowY, RGB(150, 205, 165));
            paintText(font, label, nameX, rowY + 1, RGB(230, 233, 240));
            fixupBand(rowY - 3, rowY + rowH + 3, idleFade.v * 0.92f);
            underlayPill(px0, py0, px1, py1, pillRad, idleFade.v * 0.92f);
            rowY += rowH;
        }

        for (const auto& r : drawRows)
        {
            wstring wname(r.name.begin(), r.name.end());
            const int tw = textWidth(font, wname.c_str());
            const int px0 = leftX - pillPadX;
            const int px1 = nameX + tw + pillPadX;
            const int py0 = rowY + 1 - pillPadY;
            const int py1 = rowY + rowH - 1 + pillPadY;

            // Muted takes priority over the mic icon (there's nothing to show a mic for -
            // transmission is hard-blocked) and gets a warning-red name instead of the
            // normal green/white/grey palette, so it reads as distinctly different at a
            // glance from "connected but silent" or "currently talking".
            if (r.muted)
            {
                paintText(font, wname.c_str(), nameX, rowY + 1, RGB(235, 100, 100));
            }
            else
            {
                if (r.talking)
                {
                    const COLORREF mic = r.isSelf ? RGB(120, 235, 160) : RGB(245, 245, 250);
                    paintText(emojiFont, L"\U0001F399", leftX, rowY, mic);
                }
                const COLORREF nameCol = r.talking
                                       ? (r.isSelf ? RGB(130, 245, 170) : RGB(255, 255, 255))
                                       : RGB(230, 233, 240);
                paintText(font, wname.c_str(), nameX, rowY + 1, nameCol);
            }
            fixupBand(rowY - 3, rowY + rowH + 3, r.alpha);
            underlayPill(px0, py0, px1, py1, pillRad, r.alpha);
            rowY += rowH;
        }

        // --- Push to screen (only the used sub-rect) ---
        POINT ptSrc = { 0, 0 };
        POINT ptDst = { winX, winY };
        SIZE  sz    = { W, usedH };
        BLENDFUNCTION bf = {};
        bf.BlendOp = AC_SRC_OVER;
        bf.SourceConstantAlpha = 255;
        bf.AlphaFormat = AC_SRC_ALPHA;
        HDC hdcWin = GetDC(hwnd);
        UpdateLayeredWindow(hwnd, hdcWin, &ptDst, &sz, memDC, &ptSrc, 0, &bf, ULW_ALPHA);
        ReleaseDC(hwnd, hdcWin);

        MSG msg;
        while (PeekMessageW(&msg, hwnd, 0, 0, PM_REMOVE))
            DispatchMessageW(&msg);

        this_thread::sleep_for(chrono::milliseconds(33));
    }

    SelectObject(memDC, oldFont);
    SelectObject(memDC, oldBmp);
    DeleteObject(dib);
    DeleteDC(memDC);
    DeleteObject(font);
    DeleteObject(emojiFont);
    DestroyWindow(hwnd);
    VLog("[voice] voice overlay stopped");
    return 0;
}

// ---------------------------------------------------------------------------
// Init thread: config -> ODIN handshake -> WASAPI
// ---------------------------------------------------------------------------

static DWORD WINAPI VoiceInitThreadImpl(LPVOID)
{
    VLog("[voice] init starting");

    if (!ReadVoiceConfig() || gCfgAccessKey.empty())
    {
        gVoiceInitSkippedDisabled = !gCfgEnabled;
        VLog("[voice] voice disabled or no access key configured");
        return 0;
    }

    if (!EnsureOdinInitialized())
        return 0;   // EnsureOdinInitialized() already logged the failure

    // WASAPI first, so the capture rate is known before the encoder gets created in OnRPC.
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (!InitWasapi())
    {
        VLog("[voice] WASAPI init failed - voice unavailable");
        odin_shutdown();
        return 0;
    }

    // Room join is fully DEFERRED to VoicePositionThread. Creating the ODIN
    // room at init could join while we're still in a menu/locker room if a
    // server address happened to already be known, and the overlay/voice only
    // makes sense once we're actually in a session with a valid pawn.
    VLog("[voice] ready - room join deferred until in a session");

    gVoiceRunning = true;
    gWhosTalkingRunning = true;
    CreateThread(nullptr, 0, WhosTalkingOverlayThread, nullptr, 0, nullptr);
    return 0;
}

// Wrapper so gVoiceInitDone is set on every exit path.
static DWORD WINAPI VoiceInitThread(LPVOID param)
{
    DWORD r = VoiceInitThreadImpl(param);
    gVoiceInitDone = true;
    if (!gVoiceRunning)
        VLog("[voice] init finished WITHOUT starting voice");
    return r;
}

// ---------------------------------------------------------------------------
// Mic capture -> encoder -> datagrams
// ---------------------------------------------------------------------------

// The encoder side of the mic path, shared by WASAPI and the launcher: push mono samples at the
// encoder's rate and send what comes out.
static void PushMicToEncoder(const float* mono, uint32_t n)
{
    lock_guard<mutex> hold(gEncoderMutex);
    if (!gEncoder)   // appears only after the Joined RPC delivers our peer id
        return;
    odin_encoder_push(gEncoder, mono, n);
    gStatPushes++;
    uint8_t dg[2048];
    uint32_t dgLen = sizeof(dg);
    while (odin_encoder_pop(gEncoder, dg, &dgLen) == ODIN_ERROR_SUCCESS)
    {
        if (gRoom)
            odin_room_send_datagram(gRoom, dg, dgLen);
        gStatSent++;
        dgLen = sizeof(dg);
    }
}

// Open mic noise gate (2026-11-26): true while the player is speaking. `peak` = this frame's loudest
// sample after mic volume (0..1). Opens at the threshold and holds 300 ms after the last loud frame
// (no chopped word ends). One mic thread runs at a time, so a function-static is enough.
static bool OpenMicGate(double peak)
{
    static ULONGLONG lastLoud = 0;
    // Diagnostics (owner 11-26): every 2 s while open mic is on, the loudest mic peak and whether the gate opened -
    // tells "mic too quiet for the threshold" apart from a real fault. One log line per 2 s, nothing else.
    static ULONGLONG diagAt = 0;
    static double diagPeak = 0.0;
    static bool diagOpened = false;
    if (!gCfgOpenMic.load()) { gOpenMicSending.store(false); return false; }
    const ULONGLONG now = GetTickCount64();
    const double level = (double)gCfgOpenMicLevel.load();
    if (peak >= level) lastLoud = now;
    const bool open = lastLoud && now - lastLoud < 300;
    gOpenMicSending.store(open);
    if (peak > diagPeak) diagPeak = peak;
    diagOpened = diagOpened || open;
    if (!diagAt) diagAt = now;
    if (now - diagAt >= 2000)
    {
        VLogF("[voice] open mic: loudest %.3f, opens at %.3f -> %s", diagPeak, level, diagOpened ? "SENT" : "stayed closed");
        diagAt = now; diagPeak = 0.0; diagOpened = false;
    }
    return open;
}

// Mic thread when the launcher does the audio: 20 ms mono frames at 48 kHz (the encoder's rate,
// so it never needs a rebuild). Same transmit rules as the WASAPI path; listen-only (mic off)
// closes the launcher's mic and feeds silence so position/routing stays alive.
static DWORD WINAPI LauncherMicLoop()
{
    bool micOpen = gCfgMicEnabled.load() && !gVoiceUserOff.load();
    LauncherAudio::SetMicOpen(micOpen);
    VLog(micOpen ? "[voice] mic through the launcher (Push to Talk)" : "[voice] listen-only: launcher mic closed");
    float frame[LauncherAudio::kFrame];
    vector<float> silence(LauncherAudio::kFrame, 0.0f);
    auto next = chrono::steady_clock::now();
    while (gVoiceRunning && !ShutdownGuard::IsShuttingDown())
    {
        const bool wantMic = gCfgMicEnabled.load() && !gVoiceUserOff.load();
        if (wantMic != micOpen)
        {
            micOpen = wantMic;
            LauncherAudio::SetMicOpen(micOpen);
            VLog(micOpen ? "[voice] launcher mic opened" : "[voice] launcher mic closed (listen-only)");
        }
        if (micOpen && LauncherAudio::PopMic(frame))
        {
            const float micVol = gMicVolume.load();
            double rawPeak = 0.0;   // open mic gate: loudest sample after mic volume
            if (gCfgOpenMic.load())
                for (uint32_t i = 0; i < LauncherAudio::kFrame; i++) { const double a = fabs((double)frame[i] * micVol); if (a > rawPeak) rawPeak = a; }
            const bool transmitting = (gPTTDown || gOpenMicWindowActive.load() || OpenMicGate(rawPeak))
                                    && !gVoiceMutedByDisconnect.load()
                                    && !gVoiceMutedManually.load();
            double peak = 0.0;
            for (uint32_t i = 0; i < LauncherAudio::kFrame; i++)
            {
                float v = transmitting ? frame[i] * micVol : 0.0f;   // not transmitting: silence keeps the encoder clock
                if (v >  1.0f) v =  1.0f;
                if (v < -1.0f) v = -1.0f;
                frame[i] = v;
                const double a = v < 0 ? -v : v;
                if (a > peak) peak = a;
            }
            if (transmitting && peak > gStatPeakIn)
                gStatPeakIn = peak;
            PushMicToEncoder(frame, LauncherAudio::kFrame);
            next = chrono::steady_clock::now() + chrono::milliseconds(20);
            continue;   // drain whatever else is queued
        }
        // No mic frame (mic closed, launcher gone, or not here yet): keep the encoder clock
        // running with silence every 20 ms, like listen-only.
        const auto now = chrono::steady_clock::now();
        if (now >= next)
        {
            PushMicToEncoder(silence.data(), LauncherAudio::kFrame);
            next = now + chrono::milliseconds(20);
        }
        this_thread::sleep_for(chrono::milliseconds(5));
    }
    LauncherAudio::SetMicOpen(false);
    VLog("[voice] mic thread stopped");
    return 0;
}

static DWORD WINAPI VoiceMicThread(LPVOID)
{
    if (!WaitForVoiceInit())
        return 0;
    if (gLauncherAudio.load())
        return LauncherMicLoop();

    // Unified mic thread: supports live mode switching between Push to Talk (mic open,
    // transmits on PTT key) and Listen Only (mic closed, feeds silence so position/routing
    // stays alive). gCfgMicEnabled is atomic - VoiceLive::SetMicEnabled() can flip it from
    // the game thread (Audio tab's VoiceChatMethodToggle) at any time; this thread picks up
    // the change on the next iteration and opens/closes the mic device accordingly.
    bool micActive = gCfgMicEnabled.load();

    if (micActive)
    {
        if (gCapture.Ok && gCaptureSvc)
        {
            gCapture.Client->Start();
            VLog("[voice] mic capture started (Push to Talk)");
        }
        else
        {
            VLog("[voice] mic thread: capture unavailable, falling back to silence");
            micActive = false;
        }
    }
    else
    {
        VLog("[voice] listen-only: feeding silence so position/routing stays alive");
    }

    vector<float> mono;
    const uint32_t silenceFrame = kOdinRate / 50;   // 20 ms at the encoder rate
    vector<float> silence(silenceFrame, 0.0f);

    while (gVoiceRunning && !ShutdownGuard::IsShuttingDown())
    {
        // --- Live mode switch check ---
        const bool wantMic = gCfgMicEnabled.load() && !gVoiceUserOff.load();
        if (wantMic != micActive)
        {
            if (wantMic)
            {
                // Listen Only -> Push to Talk: open the mic device.
                VLog("[voice] live mode switch: Listen Only -> Push to Talk, opening mic");
                if (InitEndpoint(gCapture, eCapture, 500000, "capture", gCfgMicDeviceMatch))
                {
                    HRESULT hr = gCapture.Client->GetService(__uuidof(IAudioCaptureClient), (void**)&gCaptureSvc);
                    if (FAILED(hr) || !gCaptureSvc)
                    {
                        VLog("[voice] live mode switch: capture GetService failed, staying silent");
                        gCapture.Ok = false;
                    }
                    else
                    {
                        gCapture.Client->Start();
                        // Rebuild the encoder with the new device's sample rate - the
                        // listen-only silence path used kOdinRate (48000), but the mic
                        // may have a different native rate. Without this rebuild, the
                        // encoder runs at the wrong rate and causes voice delay/echo.
                        const uint32_t ownPeer = gOwnPeerId;
                        if (ownPeer != 0 && gCapture.Format)
                        {
                            lock_guard<mutex> hold(gEncoderMutex);
                            RebuildEncoderLocked(ownPeer, gCapture.Format->nSamplesPerSec);
                        }
                        VLog("[voice] mic capture started (live mode switch, encoder rebuilt)");
                    }
                }
                else
                {
                    VLog("[voice] live mode switch: InitEndpoint failed, staying silent");
                }
            }
            else
            {
                // Push to Talk -> Listen Only: stop and close the mic device.
                VLog("[voice] live mode switch: Push to Talk -> Listen Only, closing mic");
                if (gCapture.Client) gCapture.Client->Stop();
                if (gCaptureSvc) { gCaptureSvc->Release(); gCaptureSvc = nullptr; }
                if (gCapture.Format) { CoTaskMemFree(gCapture.Format); gCapture.Format = nullptr; }
                if (gCapture.Client) { gCapture.Client->Release(); gCapture.Client = nullptr; }
                if (gCapture.Device) { gCapture.Device->Release(); gCapture.Device = nullptr; }
                if (gCapture.Enumerator) { gCapture.Enumerator->Release(); gCapture.Enumerator = nullptr; }
                gCapture.Ok = false;
                // Rebuild the encoder at kOdinRate (48000) - the silence path below
                // feeds kOdinRate/50 samples per frame. If the encoder was created at
                // the mic's native rate (e.g. 44100), the frame size mismatch (960 vs
                // 882) causes odin_encoder_push to malfunction and stop producing
                // datagrams - the server then stops routing audio to us and we hear
                // nothing. Rebuilding at kOdinRate keeps the silence frame size correct.
                const uint32_t ownPeer = gOwnPeerId;
                if (ownPeer != 0)
                {
                    lock_guard<mutex> hold(gEncoderMutex);
                    RebuildEncoderLocked(ownPeer, kOdinRate);
                    VLog("[voice] encoder rebuilt at 48000 for listen-only silence path");
                }
            }
            micActive = wantMic;
        }

        // --- Listen-only path: feed silence so the encoder clock keeps running ---
        if (!micActive)
        {
            this_thread::sleep_for(chrono::milliseconds(20));
            lock_guard<mutex> hold(gEncoderMutex);
            if (!gEncoder)   // appears only after the Joined RPC, same as the mic path
                continue;
            odin_encoder_push(gEncoder, silence.data(), silenceFrame);
            gStatPushes++;
            uint8_t dg[2048];
            uint32_t dgLen = sizeof(dg);
            while (odin_encoder_pop(gEncoder, dg, &dgLen) == ODIN_ERROR_SUCCESS)
            {
                if (gRoom)
                    odin_room_send_datagram(gRoom, dg, dgLen);
                gStatSent++;
                dgLen = sizeof(dg);
            }
            continue;
        }

        // --- Mic capture path ---
        // Live device hot-swap: this thread is the ONLY one that ever touches gCapture/
        // gCaptureSvc, so no lock is needed around the swap itself (see DeviceSwapRequest's
        // own comment). Stop the old device, close it out, open the requested one via the
        // same InitEndpoint() the initial startup used, then rebuild the encoder - a
        // different mic can have a different native sample rate, and the encoder was told
        // the OLD rate at creation.
        string requestedMic;
        if (gMicSwapRequest.TakeIfPending(requestedMic))
        {
            VLogF("[voice] mic hot-swap requested: \"%s\"", requestedMic.c_str());
            gCapture.Client->Stop();

            if (gCaptureSvc) { gCaptureSvc->Release(); gCaptureSvc = nullptr; }
            if (gCapture.Format) { CoTaskMemFree(gCapture.Format); gCapture.Format = nullptr; }
            if (gCapture.Client) { gCapture.Client->Release(); gCapture.Client = nullptr; }
            if (gCapture.Device) { gCapture.Device->Release(); gCapture.Device = nullptr; }
            // InitEndpoint() below unconditionally overwrites Enumerator without releasing
            // whatever it already pointed at - fine when it only ever ran once at startup,
            // a leak now that hot-swap can call it repeatedly. Release it here first.
            if (gCapture.Enumerator) { gCapture.Enumerator->Release(); gCapture.Enumerator = nullptr; }
            gCapture.Ok = false;

            if (InitEndpoint(gCapture, eCapture, 500000, "capture", requestedMic))
            {
                HRESULT hr = gCapture.Client->GetService(__uuidof(IAudioCaptureClient), (void**)&gCaptureSvc);
                if (FAILED(hr) || !gCaptureSvc)
                {
                    VLog("[voice] mic hot-swap: GetService failed, mic is now unavailable");
                    gCapture.Ok = false;
                }
                else
                {
                    gCapture.Client->Start();
                    gCfgMicDeviceMatch = requestedMic;   // keep GetPreferredMicDevice() in sync

                    const uint32_t ownPeer = gOwnPeerId;
                    if (ownPeer != 0)
                    {
                        lock_guard<mutex> hold(gEncoderMutex);
                        RebuildEncoderLocked(ownPeer, gCapture.Format->nSamplesPerSec);
                    }
                    VLogF("[voice] mic hot-swap complete: now using \"%s\"", requestedMic.c_str());
                }
            }
            else
            {
                VLog("[voice] mic hot-swap: failed to open requested device, mic is now unavailable");
            }
        }

        // Drain every packet the device has ready, then sleep briefly.
        for (;;)
        {
            if (!gCapture.Ok || !gCaptureSvc)
                break;   // hot-swap above may have left capture unavailable this iteration
            uint32_t packetLen = 0;
            if (FAILED(gCaptureSvc->GetNextPacketSize(&packetLen)) || packetLen == 0)
                break;

            BYTE* data = nullptr;
            DWORD flags = 0;
            if (FAILED(gCaptureSvc->GetBuffer(&data, &packetLen, &flags, nullptr, nullptr)) || !data)
                break;

            const uint32_t ch = (gCapture.Format->nChannels > 0) ? gCapture.Format->nChannels : 1;
            const bool silentPacket = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
            const float* src = (const float*)data;
            const float micVol = gMicVolume.load();   // live mic volume (0-2, launcher slider)
            double rawPeak = 0.0;   // open mic gate: loudest (channel-averaged) sample after mic volume
            if (gCfgOpenMic.load() && !silentPacket)
            {
                const uint32_t chs = (gCapture.Format->nChannels > 0) ? gCapture.Format->nChannels : 1;
                for (uint32_t i = 0; i < packetLen; i++)
                {
                    float sum = 0.0f;
                    for (uint32_t c = 0; c < chs; c++) sum += src[i * chs + c];
                    const double a = fabs((double)(sum / (float)chs) * micVol);
                    if (a > rawPeak) rawPeak = a;
                }
            }
            const bool transmitting = (gPTTDown || gOpenMicWindowActive.load() || OpenMicGate(rawPeak))
                                    && !silentPacket
                                    && !gVoiceMutedByDisconnect.load()
                                    && !gVoiceMutedManually.load();

            mono.clear();
            mono.reserve(packetLen);
            double peak = 0.0;
            for (uint32_t i = 0; i < packetLen; i++)
            {
                float v = 0.0f;
                if (transmitting)
                {
                    float sum = 0.0f;
                    for (uint32_t c = 0; c < ch; c++)
                        sum += src[i * ch + c];
                    v = sum / (float)ch;
                    // Apply mic volume scaling (live, from Audio tab slider)
                    v *= micVol;
                    if (v >  1.0f) v =  1.0f;
                    if (v < -1.0f) v = -1.0f;
                    const double a = v < 0 ? -v : v;
                    if (a > peak) peak = a;
                }
                // not transmitting: feed silence so the encoder clock keeps running
                mono.push_back(v);
            }
            if (transmitting && peak > gStatPeakIn)
                gStatPeakIn = peak;

            // The encoder appears only after the Joined RPC delivers our peer id.
            if (!mono.empty())
            {
                lock_guard<mutex> hold(gEncoderMutex);
                if (gEncoder)
                {
                    odin_encoder_push(gEncoder, mono.data(), (uint32_t)mono.size());
                    gStatPushes++;

                    uint8_t dg[2048];
                    uint32_t dgLen = sizeof(dg);
                    while (odin_encoder_pop(gEncoder, dg, &dgLen) == ODIN_ERROR_SUCCESS)
                    {
                        odin_room_send_datagram(gRoom, dg, dgLen);
                        gStatSent++;
                        dgLen = sizeof(dg);
                    }
                }
            }

            gCaptureSvc->ReleaseBuffer(packetLen);
        }

        this_thread::sleep_for(chrono::milliseconds(5));
    }

    if (micActive && gCapture.Client)
        gCapture.Client->Stop();
    VLog("[voice] mic thread stopped");
    return 0;
}

// ---------------------------------------------------------------------------
// Decoders -> mix -> render device
//
// Spatial audio: each remote peer's decoded voice is panned left/right by their position
// (via odin_decoder_get_positions() - the position that peer's own VoicePositionThread sent,
// already tracked by ODIN from their datagrams, no new network traffic) relative to the
// local player's position + facing (gLocalPos*/gLocalFwd*/gLocalRight*, published by our own
// VoicePositionThread every 100ms). Distance-based volume falloff is unrelated and already
// handled entirely inside ODIN before decode - this only adds direction.
// ---------------------------------------------------------------------------

// Constant-power (equal-power) left/right gains for a peer positioned at `peerPos` relative
// to a listener at `localPos` facing `fwd` with right-hand axis `right`. Full pan strength -
// a peer directly to the side reads as close to hard-left/hard-right (confirmed as the
// desired feel over a more conservative capped pan). Falls back to centered (0.707/0.707,
// i.e. no directional info) if the peer/listener are at the same point (degenerate normalize)
// so a peer is never silently dropped by a zero-length direction vector.
static void ComputeStereoPan(const OdinPosition& peerPos,
    float localX, float localY, float localZ,
    float fwdX, float fwdY, float fwdZ,
    float rightX, float rightY, float rightZ,
    float* outPanL, float* outPanR)
{
    float dx = peerPos.x - localX;
    float dy = peerPos.y - localY;
    float dz = peerPos.z - localZ;
    const float lenSq = dx * dx + dy * dy + dz * dz;
    if (lenSq < 1e-8f)
    {
        *outPanL = 0.70710678f;
        *outPanR = 0.70710678f;
        return;
    }
    const float invLen = 1.0f / sqrtf(lenSq);
    dx *= invLen; dy *= invLen; dz *= invLen;

    const float x = dx * rightX + dy * rightY + dz * rightZ;   // -1..1, left/right component
    const float y = dx * fwdX   + dy * fwdY   + dz * fwdZ;     // -1..1, front/back component
    const float angle = atan2f(x, y);                          // 0 = straight ahead
    float panPos = angle / 1.57079633f;                        // normalize by pi/2 -> roughly -1..1
    if (panPos < -1.0f) panPos = -1.0f;
    if (panPos >  1.0f) panPos =  1.0f;

    *outPanL = sqrtf(0.5f * (1.0f - panPos));
    *outPanR = sqrtf(0.5f * (1.0f + panPos));
}

// One 20 ms frame of every peer's voice, panned / faded and scaled to the speaker volume:
// the WASAPI render loop and the launcher path both play exactly this.
static void MixVoiceFrame(float* mixL, float* mixR)
{
    const bool spatialOn = gCfgSpatialAudio.load() && gLocalFacingValid.load();
    const float localX = gLocalPosX.load(), localY = gLocalPosY.load(), localZ = gLocalPosZ.load();
    const float fwdX = gLocalFwdX.load(), fwdY = gLocalFwdY.load(), fwdZ = gLocalFwdZ.load();
    const float rightX = gLocalRightX.load(), rightY = gLocalRightY.load(), rightZ = gLocalRightZ.load();
    // Disconnect mute: still drain every decoder below (skipping odin_decoder_pop
    // would let its internal buffer back up, causing a delay/garble burst once we
    // resume) but discard the result - nothing gets mixed to speakers or counted as
    // "talking" while muted, and mixL/mixR stay silent for this tick.
    const bool mutedByDisconnect = gVoiceMutedByDisconnect.load();

    // Per-peer mute. The mute list is keyed by NAME (it is set from the
    // launcher, where a name is all the user ever sees), but the mixer
    // works in peer ids - so the two have to be joined somewhere, and the
    // only place holding both is gPeerNames.
    //
    // Resolved to a set of peer ids ONCE per frame rather than per peer
    // inside the loop below: that loop already holds gDecoderMutex, and
    // taking gPeerMutex inside it would nest two locks on the audio thread
    // every frame - both a lock-order hazard against any code that takes
    // them the other way round, and needless work at 50 Hz.
    //
    // Muting is applied by DISCARDING the decoded frame, not by skipping
    // the pop. Skipping would let that decoder's internal buffer back up
    // and produce a delayed garble burst on unmute - the same reasoning as
    // the disconnect mute above.
    static std::set<uint32_t> mutedPeers;   // reused to avoid per-frame allocation
    mutedPeers.clear();
    {
        lock_guard<mutex> lock(gPeerMutex);
        for (const auto& np : gPeerNames)
            if (!np.second.empty() && VoiceControls::IsMuted(np.second))
                mutedPeers.insert(np.first);
    }

    {
        lock_guard<mutex> lock(gDecoderMutex);
        const uint64_t nowMs = GetTickCount64();
        for (auto& pair : gDecoders)
        {
            OdinDecoder* dec = pair.second;
            if (!dec) continue;

            float pcm[kOdinFrame] = {};
            bool  isSilent = true;
            // This peer is muted by the user: pop it (so its buffer does not
            // back up) but mix nothing, and do not mark it as talking - a
            // muted player should go quiet AND stop lighting up the overlay.
            const bool mutedPeer = mutedPeers.count(pair.first) != 0;
            // Failed pops leave pcm untouched, so mix only on success + audible.
            if (odin_decoder_pop(dec, pcm, kOdinFrame, &isSilent) == ODIN_ERROR_SUCCESS && !isSilent
                && !mutedByDisconnect && !mutedPeer)
            {
                gStatMixedFrames++;

                // Spatial audio: pan this peer left/right by their position relative
                // to ours. Centered (no-op) if the feature is off, our own facing
                // hasn't been sampled yet, or this peer hasn't sent a position yet
                // (their very first datagrams, before their own VoicePositionThread
                // has ticked) - never silently drop a peer for lacking position data.
                float panL = 0.70710678f, panR = 0.70710678f;
                // Our OWN distance-based volume fade, layered on top of whatever
                // ODIN's SDK does internally - its header documents OdinPosition only
                // as "calculate the peer proximity" with no documented falloff curve
                // or tunable gain API, so this guarantees a smooth, known fade
                // regardless of ODIN's internal behavior. 1.0 = no extra attenuation.
                float distGain = 1.0f;
                // Facing muffle: this peer's OWN facing (channel 0x02, see
                // VoicePositionThread's broadcast) relative to the direction from them
                // to us - attenuates their voice when they're facing away, like real
                // voice projection. Independent of panning (which uses OUR facing) and
                // distance fade (range only) - all three multiply together. 1.0 = no
                // extra attenuation (facing us, feature off, or no facing data yet).
                float faceGain = 1.0f;
                const bool distanceFadeOn = gCfgDistanceFade.load();
                const bool facingMuffleOn = gCfgFacingMuffle.load();
                if (spatialOn || distanceFadeOn || facingMuffleOn)
                {
                    OdinPosition peerPos;
                    uint32_t posCount = 1;
                    // No position yet (peer's very first datagrams, before their own
                    // VoicePositionThread has ticked) - stay at the defaults above
                    // (centered, full volume) rather than silently penalizing them.
                    if (odin_decoder_get_positions(dec, 0x01, &peerPos, &posCount) == ODIN_ERROR_SUCCESS
                        && posCount > 0)
                    {
                        if (spatialOn)
                        {
                            ComputeStereoPan(peerPos, localX, localY, localZ,
                                fwdX, fwdY, fwdZ, rightX, rightY, rightZ, &panL, &panR);
                        }
                        const float dx = peerPos.x - localX;
                        const float dy = peerPos.y - localY;
                        const float dz = peerPos.z - localZ;
                        if (distanceFadeOn)
                        {
                            // Already odin-scaled: 1.0 unit == voice_range game units
                            // (same scale VoicePositionThread publishes gLocalPos* in).
                            float t = sqrtf(dx * dx + dy * dy + dz * dz);
                            if (t > 1.0f) t = 1.0f;
                            // Smoothstep: eases in/out instead of a straight linear
                            // ramp, so the fade feels natural rather than mechanical.
                            distGain = 1.0f - (t * t * (3.0f - 2.0f * t));
                        }
                        if (facingMuffleOn)
                        {
                            OdinPosition peerFacing;
                            uint32_t faceCount = 1;
                            // Peer hasn't sent facing yet (their VoicePositionThread
                            // hasn't ticked, or their client predates this feature and
                            // never sends channel 0x02 at all) - stay at full gain
                            // rather than silently penalizing them for a channel they
                            // simply never populate.
                            if (odin_decoder_get_positions(dec, 0x02, &peerFacing, &faceCount) == ODIN_ERROR_SUCCESS
                                && faceCount > 0)
                            {
                                const float lenSq = dx * dx + dy * dy + dz * dz;
                                if (lenSq >= 1e-8f)
                                {
                                    // Direction FROM the peer TO us (opposite of the dx/dy/dz
                                    // above, which points from us to them), dotted with their
                                    // facing - 1.0 = they're looking straight at us, -1.0 =
                                    // straight away. Their facing vector is sent as a unit
                                    // vector already; only our side of the dot needs normalizing.
                                    const float invLen = 1.0f / sqrtf(lenSq);
                                    const float toUsX = -dx * invLen, toUsY = -dy * invLen, toUsZ = -dz * invLen;
                                    float facingDot = toUsX * peerFacing.x + toUsY * peerFacing.y + toUsZ * peerFacing.z;
                                    if (facingDot < -1.0f) facingDot = -1.0f;
                                    if (facingDot >  1.0f) facingDot =  1.0f;
                                    // Map [-1..1] -> [0.4..1.0]: facing fully away still
                                    // reads as "muffled", never fully silent - this is a
                                    // projection effect, not a hard directional cutoff.
                                    faceGain = 0.7f + 0.3f * facingDot;
                                }
                            }
                        }
                    }
                }

                // Smooth panL/panR/distGain/faceGain toward these freshly computed
                // targets instead of snapping straight to them. Position (and
                // therefore pan/distance/facing) is only sampled every 100ms
                // (VoicePositionThread's cadence) but mixed every ~20ms here - without
                // smoothing, the stereo image would hold flat for up to 100ms then
                // jump to a new value, which reads as a stepped left-center-right
                // transition rather than a continuous pan as a peer moves or you turn
                // (reported live: "spatial audio good but wanted smooth transition
                // from left to center to right"). One-pole exponential filter, ~80ms
                // time-to-mostly-settle - fast enough to feel responsive, slow enough
                // to erase the 100ms step. Skipped on a peer's very first mixed frame
                // (PeerPanState::init false) so a brand new peer doesn't audibly glide
                // in from dead-center over ~80ms - they should just appear correctly
                // placed immediately, same as before this smoothing was added.
                {
                    PeerPanState& sm = gPeerPanSmooth[pair.first];
                    if (!sm.init)
                    {
                        sm.panL = panL; sm.panR = panR;
                        sm.distGain = distGain; sm.faceGain = faceGain;
                        sm.init = true;
                    }
                    else
                    {
                        const float a = 0.22f;   // smoothing coefficient, see comment above
                        sm.panL      += (panL      - sm.panL)      * a;
                        sm.panR      += (panR      - sm.panR)      * a;
                        sm.distGain  += (distGain  - sm.distGain)  * a;
                        sm.faceGain  += (faceGain  - sm.faceGain)  * a;
                    }
                    panL = sm.panL; panR = sm.panR;
                    distGain = sm.distGain; faceGain = sm.faceGain;
                }

                for (uint32_t i = 0; i < kOdinFrame; i++)
                {
                    mixL[i] += pcm[i] * panL * distGain * faceGain;
                    mixR[i] += pcm[i] * panR * distGain * faceGain;
                }

                // "Is this peer TALKING?" for the roster mic icon. ODIN's
                // isSilent flag alone is not enough - it stays false for
                // comfort noise / room tone between words, which kept the
                // mic icon lit forever after someone stopped speaking.
                // Require the frame's actual level to clear a real
                // speech threshold before counting it as talking.
                float peak = 0.0f;
                double sumSq = 0.0;
                for (uint32_t i = 0; i < kOdinFrame; i++)
                {
                    const float a = fabsf(pcm[i]);
                    if (a > peak) peak = a;
                    sumSq += (double)pcm[i] * pcm[i];
                }
                const float rms = (float)sqrt(sumSq / kOdinFrame);
                // ~ -45 dBFS RMS or a >0.05 peak - comfortably above line
                // noise, low enough to catch quiet talkers.
                if (rms > 0.0056f || peak > 0.05f)
                {
                    lock_guard<mutex> plock(gPeerMutex);
                    gPeerLastActive[pair.first] = nowMs;
                }
            }
        }
    }

    // live speaker volume (0-2, launcher slider); 0 while "Mute everyone" is on
    const float spkVol = gMuteAll.load() ? 0.0f : gSpeakerVolume.load();
    for (uint32_t i = 0; i < kOdinFrame; i++)
    {
        mixL[i] *= spkVol;
        mixR[i] *= spkVol;
        if (mixL[i] >  1.0f) mixL[i] =  1.0f;
        if (mixL[i] < -1.0f) mixL[i] = -1.0f;
        if (mixR[i] >  1.0f) mixR[i] =  1.0f;
        if (mixR[i] < -1.0f) mixR[i] = -1.0f;
    }
}

// Playback when the launcher does the audio: one frame every 20 ms by the steady clock (the
// launcher keeps a short queue in front of the sound card and evens out the drift).
static DWORD WINAPI LauncherPlaybackLoop()
{
    VLog("[voice] playback through the launcher");
    auto next = chrono::steady_clock::now();
    while (gVoiceRunning && !ShutdownGuard::IsShuttingDown())
    {
        float mixL[kOdinFrame] = {};
        float mixR[kOdinFrame] = {};
        MixVoiceFrame(mixL, mixR);
        LauncherAudio::SendPlayback(mixL, mixR);
        next += chrono::milliseconds(20);
        const auto now = chrono::steady_clock::now();
        if (next < now - chrono::milliseconds(200)) next = now;   // fell far behind (hitch): don't burst
        this_thread::sleep_until(next);
    }
    VLog("[voice] playback stopped");
    return 0;
}

static DWORD WINAPI VoicePlaybackThread(LPVOID)
{
    if (!WaitForVoiceInit())
        return 0;
    if (gLauncherAudio.load())
        return LauncherPlaybackLoop();
    if (!gRender.Ok || !gRenderSvc)
    {
        VLog("[voice] playback thread: render unavailable");
        return 0;
    }

    UINT32 bufferFrames = 0;
    gRender.Client->GetBufferSize(&bufferFrames);
    gRender.Client->Start();
    VLog("[voice] playback started");

    while (gVoiceRunning && !ShutdownGuard::IsShuttingDown())
    {
        // Live device hot-swap: this thread is the ONLY one that ever touches gRender/
        // gRenderSvc, same reasoning as VoiceMicThread's mic swap. No decoder rebuild needed
        // here - every decoder is created at the fixed kOdinRate (48000) regardless of which
        // render device is in use, so only the WASAPI endpoint itself needs to change.
        string requestedSpeaker;
        if (gSpeakerSwapRequest.TakeIfPending(requestedSpeaker))
        {
            VLogF("[voice] speaker hot-swap requested: \"%s\"", requestedSpeaker.c_str());
            gRender.Client->Stop();

            if (gRenderSvc) { gRenderSvc->Release(); gRenderSvc = nullptr; }
            if (gRender.Format) { CoTaskMemFree(gRender.Format); gRender.Format = nullptr; }
            if (gRender.Client) { gRender.Client->Release(); gRender.Client = nullptr; }
            if (gRender.Device) { gRender.Device->Release(); gRender.Device = nullptr; }
            if (gRender.Enumerator) { gRender.Enumerator->Release(); gRender.Enumerator = nullptr; }
            gRender.Ok = false;

            if (InitEndpoint(gRender, eRender, 1000000, "render", requestedSpeaker))
            {
                HRESULT hr = gRender.Client->GetService(__uuidof(IAudioRenderClient), (void**)&gRenderSvc);
                if (FAILED(hr) || !gRenderSvc)
                {
                    VLog("[voice] speaker hot-swap: GetService failed, speaker is now unavailable");
                    gRender.Ok = false;
                }
                else
                {
                    gRender.Client->GetBufferSize(&bufferFrames);
                    gRender.Client->Start();
                    gCfgSpeakerDeviceMatch = requestedSpeaker;   // keep GetPreferredSpeakerDevice() in sync
                    VLogF("[voice] speaker hot-swap complete: now using \"%s\"", requestedSpeaker.c_str());
                }
            }
            else
            {
                VLog("[voice] speaker hot-swap: failed to open requested device, speaker is now unavailable");
            }
        }

        if (!gRender.Ok || !gRenderSvc)
        {
            this_thread::sleep_for(chrono::milliseconds(10));
            continue;   // hot-swap above may have left render unavailable this iteration
        }

        UINT32 padding = 0;
        if (FAILED(gRender.Client->GetCurrentPadding(&padding)))
        {
            this_thread::sleep_for(chrono::milliseconds(10));
            continue;
        }

        // Keep the render buffer topped up: write 20 ms frames while there is room, so
        // the device never drains to empty between writes. Each written frame pops each
        // decoder exactly once, locking the decoder pace to the device clock.
        uint32_t freeFrames = bufferFrames - padding;
        while (freeFrames >= kOdinFrame)
        {
            float mixL[kOdinFrame] = {};
            float mixR[kOdinFrame] = {};
            MixVoiceFrame(mixL, mixR);

            BYTE* out = nullptr;
            if (FAILED(gRenderSvc->GetBuffer(kOdinFrame, &out)) || !out)
                break;

            // Write the panned stereo mix to the device's real channel count. The device is
            // confirmed stereo 48kHz float in normal operation (see this file's top-of-file
            // notes); dstCh==2 is the expected/common path. A dstCh==1 (mono) device sums L+R
            // instead of only ever playing the left channel. Any other channel count (rare,
            // e.g. multichannel speakers) repeats L/R across pairs so nothing goes silent.
            const uint32_t dstCh = (gRender.Format->nChannels > 0) ? gRender.Format->nChannels : 1;
            float* dst = (float*)out;
            if (dstCh == 1)
            {
                for (uint32_t i = 0; i < kOdinFrame; i++)
                    dst[i] = (mixL[i] + mixR[i]) * 0.5f;
            }
            else
            {
                for (uint32_t i = 0; i < kOdinFrame; i++)
                    for (uint32_t c = 0; c < dstCh; c++)
                        dst[i * dstCh + c] = (c % 2 == 0) ? mixL[i] : mixR[i];
            }
            gRenderSvc->ReleaseBuffer(kOdinFrame, 0);

            freeFrames -= kOdinFrame;
        }

        this_thread::sleep_for(chrono::milliseconds(5));
    }

    gRender.Client->Stop();
    VLog("[voice] playback stopped");
    return 0;
}

// ---------------------------------------------------------------------------
// Position -> ODIN proximity
// ---------------------------------------------------------------------------

// Position + facing come from the game thread's published sample
// (VoiceLive::PublishLocalPawn). These threads used to walk the global UObject
// array themselves 10x a second (FindObjects<APlayerController>) - off the game
// thread, which raced map travel/GC (2026-08-27 IsA crash) and hitched load-in.
static bool SafeGetPawnLocation(float* outX, float* outY, float* outZ)
{
    std::lock_guard<std::mutex> lock(gPawnSampleMutex);
    if (!gPawnSample.valid) return false;
    *outX = gPawnSample.pos[0];
    *outY = gPawnSample.pos[1];
    *outZ = gPawnSample.pos[2];
    return true;
}

// Local forward/right basis for spatial panning - same published sample.
static bool SafeGetPawnForwardRight(float* fwdX, float* fwdY, float* fwdZ,
                                     float* rightX, float* rightY, float* rightZ)
{
    std::lock_guard<std::mutex> lock(gPawnSampleMutex);
    if (!gPawnSample.valid) return false;
    *fwdX = gPawnSample.fwd[0]; *fwdY = gPawnSample.fwd[1]; *fwdZ = gPawnSample.fwd[2];
    *rightX = gPawnSample.right[0]; *rightY = gPawnSample.right[1]; *rightZ = gPawnSample.right[2];
    return true;
}

// Confirmed live: the lobby/locker-room screen has a real possessed PC->Pawn (the base
// game's own frontend character-preview setup, nothing this mod does), so "does a pawn
// exist" is NOT a reliable "are we actually in a match" signal - it let the open-mic
// icebreaker fire in the lobby against a nearby party member's preview character, reported
// live as "I can hear my mic on a fresh restart, in the lobby, no match ever entered."
// USheikMainMenu is the frontend/lobby/locker-room screen widget - GameDetect.cpp's
// WaitForMainMenu() and the watchdogs in FriendsUI.cpp/LeagueUI.cpp/FrontendPanelsUI.cpp/
// Hook.cpp/SaveTracer.cpp all already treat "a visible USheikMainMenu exists" as the
// definitive "we are at the menu, not in a match" signal, calling FindObjects/IsVisible()
// directly with no SEH guard themselves - but those all run on the GAME thread through the
// existing watchdog loop, which wraps each Tick call in CrashGuard::RunGuarded. This function
// runs on VoicePositionThread, a background thread NOT covered by that per-tick guard, so a
// fault here would only be caught by the top-level handler (which just logs and lets the
// process die) instead of being recovered from - confirmed live: FindObjects<T>() walking the
// engine's live global UObject array raced a menu/world transition and crashed the whole game
// (ACCESS_VIOLATION, read to 0xffffffffffffffff) within seconds of this function shipping.
// Fix: this function itself stays unguarded (FindObjects<T>() returns a std::vector, and
// __try/__except cannot coexist with C++ object unwinding in the same function - MSVC error
// C2712), but its ONE call site (VoicePositionThread, below) now goes through
// CrashGuard::RunGuarded exactly like the game-thread watchdogs do, so a fault here is
// contained to "skip this 100ms tick" instead of taking the whole game down.
// "In a frontend menu" - NOT just the main menu.
//
// USheikMainMenu::IsVisible() is false while the Locker Room is open: the frontend
// swaps which screen is visible, so on the Locker Room screen the live state reads
// "MainMenu: count=3 visible=0 | LockerRoom: count=3 visible=1" (confirmed from the
// MENULOG diagnostic). Checking only the main menu therefore left voice fully
// connected in the Locker Room - a room slot held, peer traffic still flowing, and
// other players still seeing us present - which is exactly what this gate is meant
// to prevent.
//
// So check the Locker Room screen too, using the same USheikLockerRoom::IsVisible()
// test CharacterMenu.cpp already uses for its own locker detection.
static bool IsAtMainMenu()
{
    auto Menus = UObject::FindObjects<USheikMainMenu>();
    for (USheikMainMenu* Menu : Menus)
    {
        if (Menu && Menu->IsVisible())
            return true;
    }

    auto Lockers = UObject::FindObjects<USheikLockerRoom>();
    for (USheikLockerRoom* LR : Lockers)
    {
        if (LR && LR->IsVisible())
            return true;
    }

    return false;
}

// DISABLED (2026-08-29) - shipped in v1.7.4, reverted in v1.7.5: broke voice chat completely
// in real matches. The theory (UWorld::GameState->CurrentGameFlow.State ==
// EGFS_MatchInProgress as a general "we are in a real match" signal, to also cover
// Collectible World beyond what IsAtMainMenu() catches for the lobby) was built from static
// SDK analysis only, never verified against a real live match before shipping - confirmed
// live that the field's actual runtime value during a real match did not equal
// EGFS_MatchInProgress the way assumed, so the gate below (!IsInRealMatch()) was true for
// the ENTIRE match, every tick, meaning VoicePositionThread never reached position sync/
// proximity/open-mic at all - not a crash, just total silent voice failure. Kept here
// (disabled, not deleted) in case the underlying idea is worth revisiting LATER, but only
// with proper live verification of what CurrentGameFlow.State actually reads as during a
// real match BEFORE wiring it back into the live gate - see the fizzy-mixing-pascal plan
// file / conversation history for the full incident.
#if 0
static bool IsInRealMatch()
{
    __try
    {
        UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
        if (!World || !World->GameState)
            return false;
        if (!World->GameState->IsA(ASheikGameStateCommon::StaticClass()))
            return false;   // frontend/lobby/Collectible World/etc - no real match gamestate at all

        ASheikGameStateCommon* GS = static_cast<ASheikGameStateCommon*>(World->GameState);
        return GS->CurrentGameFlow.State == EGameFlowState::EGFS_MatchInProgress;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;   // can't tell - treat as "not in a match", same fail-safe direction as IsAtMainMenu's SEH counterparts
    }
}
#endif

// Confirmed live (fizzy-mixing-pascal plan diagnostic pass, 2026-08-29): NEITHER
// GameState->CurrentGameFlow.State NOR GameInstance->IsInMatch() can tell Collectible World
// apart from a real match/Playground on this project's private RVServer - both read
// identically (EGFS_FreeRoamMode / true) in both worlds, almost certainly because
// RVServer's own custom match-start path (dllmain.cpp's ExecStartBR/ExecStartFromMD) never
// drives the replicated game-flow state machine the way Epic's original EOS-backed
// matchmaking would have. This is not a coding mistake to fix - the field/function
// themselves simply don't distinguish these worlds here, confirmed by direct observation,
// not another guess. The one thing that DID reliably differ in the same live test was the
// world's own name (logged via UObject::GetFullName(), already used throughout
// SaveTracer.cpp) - "World CollectibleWorld.CollectibleWorld" vs "World
// Island_P_3.Island_P_3" (Playground) - so detect it directly instead.
//
// NOT SEH-guarded, same reason IsAtMainMenu() above isn't: GetFullName() returns a
// std::string, and MSVC's __try/__except cannot coexist with C++ object unwinding in the
// same function (error C2712) - confirmed by trying to guard this directly, same as
// IsAtMainMenu()'s FindObjects<T> vector hit the same wall. GetFullName() is a plain member
// function call on an already-null-checked pointer, called unguarded throughout
// SaveTracer.cpp already, so this matches established practice. Its one call site
// (VoicePositionThread, below) goes through CrashGuard::RunGuarded exactly like
// IsAtMainMenu()'s call site does, for the same background-thread-crash-safety reason.
static bool IsInCollectibleWorld()
{
    UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
    if (!World)
        return false;
    return World->GetFullName().find("CollectibleWorld") != string::npos;
}

// Same SEH-guard shape as SafeGetPawnLocation/SafeGetPawnForwardRight. Reads the raw
// UNetConnection::LastReceiveTime field - the actual timestamp of the last packet received
// from the game server - the same way GameDetect.cpp already safely reads UWorld::GWorld[0]
// (a raw engine global, no UFunction call, no object scan). Used to detect a connection
// timeout OURSELVES instead of waiting for the engine's own HandleNetworkError/
// HandleTravelError/etc to fire, which can lag a real timeout by many seconds (see the
// disconnect-mute coverage gap this closes, near VoicePositionThread's staleness check
// below). GWorld/NetDriver/ServerConnection can all legitimately be null (between world
// transitions, or simply not in a networked session) - that's "can't tell", not a crash.
static bool SafeGetLastReceiveTime(double* outTime)
{
    __try
    {
        UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
        if (!World || !World->NetDriver || !World->NetDriver->ServerConnection)
            return false;
        *outTime = World->NetDriver->ServerConnection->LastReceiveTime;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static DWORD WINAPI VoicePositionThread(LPVOID)
{
    if (!WaitForVoiceInit())
        return 0;

    VLog("[voice] position sync started");
    const float scale = 1.0f / gCfgRange;

    // Faster disconnect detection: track OUR OWN elapsed time since ServerConnection's
    // LastReceiveTime last actually changed, rather than depending on the engine's own
    // (much slower) timeout announcement. See SafeGetLastReceiveTime's comment.
    double lastSeenReceiveTime = 0.0;
    uint64_t lastReceiveChangeMs = 0;
    uint64_t lastRecvReadableMs = GetTickCount64();   // last tick we could read LastReceiveTime
    bool haveBaseline = false;
    const uint64_t kConnectionStaleMs = 8000;

    int logTick = 0;
    bool wasOutsideProximityContext = false;   // edge-detect so the reset below only logs/fires once per arrival (menu OR Collectible World)
    while (gVoiceRunning && !ShutdownGuard::IsShuttingDown())
    {
        this_thread::sleep_for(chrono::milliseconds(100));

        // Voice chat switched off live from the launcher: leave the room and stay out.
        // ForceReconnect() also sets gNeedsReconnect, so switching back on rejoins through
        // the normal path below once we're in a session.
        if (gVoiceUserOff.load())
        {
            gInSessionRecently.store(false);
            gVoiceMutedByDisconnect = true;
            haveBaseline = false;
            wasOutsideProximityContext = false;
            {
                lock_guard<mutex> olock(gOpenMicMutex);
                gOpenMicPeers.clear();
                gOpenMicWindowActive = false;
            }
            if (gRoom != nullptr)
            {
                VLog("[voice] voice chat turned off - leaving ODIN room");
                VoiceLive::ForceReconnect();
            }
            continue;
        }

        // REVERTED (2026-08-29): a v1.7.4 attempt to generalize this to "is a real match
        // actually in progress" (UWorld::GameState->CurrentGameFlow.State ==
        // EGFS_MatchInProgress, meant to also cover Collectible World) broke voice chat
        // completely in real matches - confirmed live. Whatever the actual runtime value of
        // that field is during a real match, it did not equal EGFS_MatchInProgress the way
        // assumed from the SDK dump alone, so !isInRealMatch was true for the ENTIRE match,
        // every tick, forever - not a crash, just VoicePositionThread continuing past this
        // gate on every single iteration and never reaching position sync/proximity/open-mic
        // at all. Reverted back to the v1.7.3 main-menu-only check (proven correct in
        // production) until the match-state signal can be verified against a real live match
        // rather than static SDK analysis alone - see the fizzy-mixing-pascal plan file /
        // conversation history for the abandoned IsInRealMatch() attempt if this needs
        // revisiting with proper live verification first.
        //
        // At the main menu / lobby / locker-room: never run proximity or open-mic detection,
        // no matter what PC->Pawn resolves to (see IsAtMainMenu's comment - the lobby has
        // a real possessed pawn from the game's own frontend character preview, so pawn
        // presence alone doesn't mean "in a match"). Belt-and-suspenders full reset of every
        // peer/open-mic tracking map the instant we arrive here, on top of the targeted
        // disconnect-driven clears elsewhere - guarantees nothing "already near this player"
        // can ever carry over into a fresh session.
        //
        // Read from the game-thread-cached frontend state instead of walking the engine's
        // live UObject array ourselves. This used to call IsAtMainMenu() (which does
        // FindObjects<USheikMainMenu/USheikLockerRoom>()/IsVisible()) guarded by
        // CrashGuard::RunGuarded - but even a captured ACCESS_VIOLATION there was the first
        // symptom of the write-corruption that escalated into hard heap-corruption kills
        // (0xc0000374) SEH guards cannot catch, because iterating the global object array
        // while the game thread is mid-teardown/reconstruction (Open Frontend, Locker Room
        // entry, join-server travel) raced it and corrupted the heap. The menu answer is now
        // computed once per tick on the GAME thread (Hook.cpp's LoadingHookDetour ->
        // VoiceLive::PublishFrontendState), where the array is stable, and cached here. The
        // engine UObject code in IsAtMainMenu()/IsInCollectibleWorld() is intentionally no
        // longer reachable from this background thread.
        bool isAtMenu = VoiceLive::AtMainMenu();

        // Collectible World: confirmed live (fizzy-mixing-pascal plan diagnostic pass) that
        // NEITHER candidate "are we in a real match" signal can tell it apart from a real
        // match/Playground - GameState->CurrentGameFlow.State reads EGFS_FreeRoamMode (0) in
        // BOTH Collectible World AND Playground on this project's private RVServer (almost
        // certainly because RVServer's own custom match-start path, ExecStartBR/
        // ExecStartFromMD in dllmain.cpp, never drives the replicated game-flow state machine
        // the way Epic's original EOS-backed matchmaking would have), and
        // GameInstance->IsInMatch() reads true in BOTH as well. Confirmed this is not a
        // coding mistake in the v1.7.4 attempt - the field/function themselves simply do not
        // distinguish these two worlds on this setup, no matter how they're read. The only
        // signal that DID reliably differ between them in the same live test was the world's
        // own name (World->GetFullName() logged "World CollectibleWorld.CollectibleWorld" vs
        // "World Island_P_3.Island_P_3"), so detect it directly rather than inferring it from
        // an unreliable game-flow field.
        // Cached from the game thread like isAtMenu above - it calls World->GetFullName(),
        // which also walks engine object memory and is unsafe off-thread.
        bool isInCollectibleWorld = VoiceLive::InCollectibleWorld();

        if (isAtMenu || isInCollectibleWorld)
        {
            gInSessionRecently.store(false);   // not in a proximity session - room-health monitor stands down
            if (!wasOutsideProximityContext)
            {
                wasOutsideProximityContext = true;
                haveBaseline = false;
                {
                    lock_guard<mutex> olock(gOpenMicMutex);
                    gOpenMicPeers.clear();
                    gOpenMicWindowActive = false;
                }
                // Confirmed live (name-reset investigation): this used to also clear
                // gPeerNames here - neither the main menu nor Collectible World is a real
                // ODIN room disconnect (the room/room-membership never actually changes), so
                // wiping gPeerNames left NO future event that would ever restore a peer's
                // real name - confirmed by a live log showing "gPeerNames has 0 entries"
                // minutes after the last real PeerJoined/PeerLeft RPC, with the peer never
                // having left the room. Only clear PRESENCE data here, same fix applied to
                // MuteForDisconnect()/MutePawnGap() below for the same underlying reason.
                {
                    lock_guard<mutex> plock(gPeerMutex);
                    gPeerLastActive.clear();
                    gPeerLastPacket.clear();
                }
                {
                    lock_guard<mutex> dlock(gDecoderMutex);
                    gPeerPanSmooth.clear();
                }
                VLog(isAtMenu
                    ? "[voice] at main menu - cleared proximity/open-mic presence state (names preserved)"
                    : "[voice] in Collectible World - cleared proximity/open-mic presence state (names preserved)");

                // Leave the ODIN room entirely while in a menu context (main menu,
                // lobby, Locker Room) or Collectible World. Muting alone was not
                // enough: the room connection stayed open, so we still occupied a
                // slot, still received peer traffic, and other players still saw us
                // as present in a server's voice room while we were sitting in a
                // menu. Tearing the room down is what actually makes us leave.
                //
                // Latched by wasOutsideProximityContext (this whole block runs once
                // per entry into the menu context, not per tick) so we can never
                // thrash odin_room_close/create - that race is exactly what the
                // room-health monitor's own comment warns about.
                //
                // Rejoin is automatic and needs no extra code: ForceReconnect() sets
                // gNeedsReconnect, and the handler further down only fires once
                // there is a valid pawn AND a healthy connection - i.e. actually
                // back in a session, not still sitting in the menu.
                if (gRoom != nullptr)
                {
                    VLog(isAtMenu
                        ? "[voice] leaving ODIN room - in a menu, will rejoin when back in a session"
                        : "[voice] leaving ODIN room - in Collectible World, will rejoin when back in a session");
                    VoiceLive::ForceReconnect();
                }
            }
            continue;
        }
        wasOutsideProximityContext = false;

        float px = 0, py = 0, pz = 0;
        if (!SafeGetPawnLocation(&px, &py, &pz))
        {
            // No valid local pawn right now - reported live as still being able to hear
            // others (or being heard) during whatever gap this is (death/respawn transition,
            // a world/pawn teardown, or the Collectible World case that world-name detection
            // didn't catch). Rather than guess at WHICH specific gap this is, mute the same
            // way a server disconnect already does - VoiceLive::MutePawnGap() (stops transmit
            // + playback, clears PRESENCE data only, keeps peer display names - see its own
            // comment for why MuteForDisconnect() itself was wrong here, confirmed live: it
            // broke a peer's name back to "Player <id>" for anyone still genuinely in the
            // room). Auto-clears itself the moment a valid pawn exists again AND the
            // connection isn't stale (see the connectionStale check below, which already
            // does this exchange) - so voice resumes automatically with no separate "resume"
            // logic needed.
            haveBaseline = false;   // left the session entirely - don't compare across the gap
            gInSessionRecently.store(false);   // not in a session - room-health monitor stands down
            VoiceLive::MutePawnGap();
            continue;
        }

        // Faster disconnect detection: a valid pawn can persist locally for a while after the
        // server actually stops responding (a real timeout, as opposed to a clean kick/travel
        // error) - the engine's own HandleNetworkError/etc can lag the real moment by many
        // seconds. Watch ServerConnection::LastReceiveTime ourselves: if it hasn't advanced at
        // all for kConnectionStaleMs of real (wall-clock) time, the server has gone silent
        // regardless of what the engine's higher-level state machine has decided yet.
        bool connectionStale = false;
        {
            const uint64_t nowMs = GetTickCount64();
            double recvTime = 0.0;
            if (SafeGetLastReceiveTime(&recvTime))
            {
                lastRecvReadableMs = nowMs;   // we could read the field this tick
                if (!haveBaseline || recvTime != lastSeenReceiveTime)
                {
                    lastSeenReceiveTime = recvTime;
                    lastReceiveChangeMs = nowMs;
                    haveBaseline = true;
                }
                else if (nowMs - lastReceiveChangeMs >= kConnectionStaleMs)
                {
                    connectionStale = true;
                }
            }
            else
            {
                haveBaseline = false;   // no ServerConnection right now - nothing to judge staleness against
            }
        }

        if (connectionStale)
        {
            VoiceLive::MuteForDisconnect();
            VLog("[voice] muted - no data from the game server in 8s (connection timeout, detected locally)");
        }

        // "We can't currently read ServerConnection::LastReceiveTime" is normal at some
        // frontend / map-transition states - but if it stays unreadable for a long stretch
        // while we DO have a valid pawn, we're almost certainly back in the game and the old
        // connectionStale verdict is just stuck. Treat that as "assume connected" so the mute
        // unlatch below can fire (same spirit as IsAtMainMenu's own can't-tell handling).
        const bool recvFieldUnreadableLong =
            !haveBaseline && (GetTickCount64() - lastRecvReadableMs) > 10000;
        const bool believeConnected = !connectionStale || recvFieldUnreadableLong;

        // A valid pawn AND a healthy (non-stale) connection means we're actually back in a
        // session - auto-clear any mute that MuteForDisconnect() set (see its own comment /
        // gVoiceMutedByDisconnect). This thread already polls pawn validity every 100ms for
        // proximity anyway, so this is the natural "we're back" signal - no separate
        // reconnect/game-thread hook needed.
        if (believeConnected && gVoiceMutedByDisconnect.exchange(false))
            VLog("[voice] un-muted - back in a session with a valid pawn");

        // Publish "in a real session where voice should work" for VoiceStatsThread's ODIN
        // room-health monitor. (We only reach here after SafeGetPawnLocation() succeeded
        // earlier in the loop, so a valid pawn is implied.)
        gInSessionRecently.store(believeConnected);

        // Auto-rejoin the ODIN room after ForceReconnect() tore it down during dead-end
        // recovery. Only rejoin when we're actually back in a session (valid pawn + healthy
        // connection) - not while sitting at the dead-end screen. This ensures other players
        // see us leave immediately on disconnect, and see us rejoin only when we're really
        // back in the game (near them or in a match).
        if (!connectionStale && gNeedsReconnect.load())
        {
            VLog("[voice] back in a session after dead-end recovery - rejoining ODIN room");
            if (VoiceLive::ReconnectToRoom(EffectivePlayerName()))
            {
                VLogF("[voice] rejoined ODIN room as \"%s\"%s", EffectivePlayerName().c_str(),
                      gCfgAnonymousMode.load() ? " (anonymous)" : "");
                gNeedsReconnect = false;
            }
            else
            {
                VLog("[voice] rejoin failed, will retry on next tick");
            }
        }

        // Server-scoped room management (cross-server voice leak fix). We're in a real
        // session here (valid pawn + healthy connection). Two cases need a (re)join:
        //   1. Deferred join: init couldn't join any room because no server was known yet,
        //      and SaveTracer has since captured the "open ip:port" we connected with.
        //   2. Server switch: the player left one server and connected to another without a
        //      full client restart - the live server key no longer matches the one the
        //      current room was built for, so we must leave the old server's room and join
        //      the new one.
        // Skipped entirely while gNeedsReconnect is pending (handled just above) so the two
        // paths don't fight over gRoom.
        // Server address: the game thread binds the room when a match world loads
        // (PatchClient PublishVoiceAndPresenceState -> VoiceBridge::SetGameServer from
        // -RVGameServer / RVGameServer.txt). The old off-thread FindObjects<UConsole>
        // console-history scan that lived here was removed - it walked the UObject
        // array from this thread every 2s.

        if (!connectionStale && !gNeedsReconnect.load())
        {
            const string liveKey = CurrentGameServerKey();
            // gRoom == nullptr means we are in a session with no room at all - join the
            // global room now so Global chat and voice work immediately; we move to the
            // server-scoped room as soon as SaveTracer captures the address. Comparing
            // against gRoomBuiltForServerKey also covers the server-switch case (and the
            // global -> server-scoped promotion, since "" != the new key).
            if (gRoom == nullptr || gRoomBuiltForServerKey != liveKey)
            {
                VLogF("[voice] %s for server \"%s\" (was \"%s\")",
                    gRoom == nullptr ? "deferred room join" : "server switch - rejoining",
                    liveKey.c_str(), gRoomBuiltForServerKey.c_str());
                if (VoiceLive::ReconnectToRoom(EffectivePlayerName()))
                    VLogF("[voice] room now bound to server \"%s\"", CurrentGameServerKey().c_str());
                else
                    VLog("[voice] server-scoped room join failed - will retry next tick");
            }
        }

        // ODIN culls peers by RELATIVE distance, so raw world coordinates scaled by the
        // voice range are all it needs: two players voice_range apart are 1.0 ODIN units
        // apart. No map-centre offset (breaks on maps with different origins) and no
        // clamping (collapses everyone outside the clamp box onto its surface).
        OdinPosition pos;
        pos.x = px * scale;
        pos.y = py * scale;
        pos.z = pz * scale;

        // Publish our own position in the SAME (odin-scaled) space peer positions arrive in
        // via odin_decoder_get_positions() - VoicePlaybackThread's panning math then never
        // needs to know gCfgRange or mix unscaled/scaled units. Direction is scale-invariant
        // anyway (only used after normalizing), so which scale is used doesn't change the
        // pan result - this just keeps both sides consistent and simple.
        gLocalPosX = pos.x; gLocalPosY = pos.y; gLocalPosZ = pos.z;
        gLocalPosValid = true;   // we now have a REAL local position, not the {0,0,0} default

        // Facing, for panning. Sampled at the same 100ms cadence as position - a voice's
        // left/right image doesn't need to track head-snap-fast; this matches how often the
        // position itself (which also affects the pan angle) is refreshed.
        float fx, fy, fz, rx, ry, rz;
        if (SafeGetPawnForwardRight(&fx, &fy, &fz, &rx, &ry, &rz))
        {
            gLocalFwdX = fx; gLocalFwdY = fy; gLocalFwdZ = fz;
            gLocalRightX = rx; gLocalRightY = ry; gLocalRightZ = rz;
            gLocalFacingValid = true;
        }

        // Hands-free "open mic" window: check every known peer's distance and open/hold/
        // close their icebreaker window. Same 100ms cadence this thread already runs at;
        // reuses `pos`, the odin-scaled position already computed above for
        // odin_encoder_set_position, so no extra distance math or unit conversion needed.
        // Also gated on !gVoiceMutedByDisconnect: a disconnect clears any in-progress/pending
        // window immediately (matching MuteForDisconnect()'s own roster-clearing behavior),
        // so reconnecting always starts a genuinely fresh window rather than resuming a
        // countdown that was silently ticking during the outage.
        if (gCfgOpenMicIntro.load() && !gCfgAnonymousMode.load() && !gVoiceMutedByDisconnect.load())
        {
            const uint64_t nowMs = GetTickCount64();
            // Names first, without the other locks held (no new lock nesting).
            map<uint32_t, string> names;
            {
                lock_guard<mutex> plock(gPeerMutex);
                names = gPeerNames;
            }
            lock_guard<mutex> dlock(gDecoderMutex);
            lock_guard<mutex> olock(gOpenMicMutex);
            for (auto& it : gOpenMicPeers)
                it.second.inRangeThisTick = false;

            for (auto& pair : gDecoders)
            {
                OdinPosition peerPos;
                uint32_t n = 1;
                if (odin_decoder_get_positions(pair.second, 0x01, &peerPos, &n) != ODIN_ERROR_SUCCESS || n == 0)
                    continue;
                const float dx = peerPos.x - pos.x, dy = peerPos.y - pos.y, dz = peerPos.z - pos.z;
                if (dx * dx + dy * dy + dz * dz >= 1.0f)   // odin-scaled: >=1.0 == out of voice_range
                    continue;

                auto nm = names.find(pair.first);
                const string key = (nm != names.end() && !nm->second.empty()) ? nm->second
                                                                              : "#" + to_string(pair.first);
                OpenMicPeerState& st = gOpenMicPeers[key];
                st.inRangeThisTick = true;
                st.lastInRangeMs = nowMs;
                if (st.firstInRangeMs == 0)
                    st.firstInRangeMs = nowMs;
            }

            bool anyActive = false;
            const uint64_t kOpenMicForgetMs = 60000;
            for (auto it = gOpenMicPeers.begin(); it != gOpenMicPeers.end(); )
            {
                if (!it->second.inRangeThisTick)
                {
                    // Out of range (or between room rejoins): forgotten after a minute, so a
                    // real re-approach later gets a fresh window but a rejoin blip doesn't.
                    if (nowMs - it->second.lastInRangeMs > kOpenMicForgetMs)
                        it = gOpenMicPeers.erase(it);
                    else
                        ++it;
                    continue;
                }
                if (nowMs - it->second.firstInRangeMs < kOpenMicWindowMs)
                    anyActive = true;
                ++it;
            }
            gOpenMicWindowActive = anyActive;
        }
        else if (gOpenMicWindowActive.load() || !gOpenMicPeers.empty())
        {
            // Either the feature just got turned off live, or we're disconnect-muted - don't
            // leave stale tracking/an open window active in either case.
            lock_guard<mutex> olock(gOpenMicMutex);
            gOpenMicPeers.clear();
            gOpenMicWindowActive = false;
        }

        // Re-check gEncoder under the lock right before use (not just at the top of the
        // loop) - a mic hot-swap on another thread can free/replace it between iterations,
        // and SafeGetPawnLocation above can take a moment.
        {
            lock_guard<mutex> hold(gEncoderMutex);
            if (!gEncoder)
                continue;
            odin_encoder_set_position(gEncoder, 0x01, &pos);

            // Also publish our own facing direction on a SECOND channel mask (0x02) -
            // ODIN's header explicitly supports this ("to assign different positions to
            // multiple masks, call this function once per mask"). OdinPosition is reused
            // here purely as a 3-float carrier for a UNIT DIRECTION VECTOR, not a literal
            // position - no new SDK feature or network channel needed, just a second slot
            // in the same position-update mechanism already proven for panning. Lets
            // VoicePlaybackThread know which way a peer is facing so it can attenuate
            // their voice when they're facing away from the listener (see the "facing
            // muffle" block there) - a plain position-only channel has no way to express
            // orientation at all. Skipped on the very first tick(s) before
            // SafeGetPawnForwardRight has succeeded once (gLocalFacingValid still false) -
            // sending a stale/zero vector would read as "facing +X" to every listener.
            if (gLocalFacingValid.load())
            {
                OdinPosition facing;
                facing.x = gLocalFwdX.load();
                facing.y = gLocalFwdY.load();
                facing.z = gLocalFwdZ.load();
                odin_encoder_set_position(gEncoder, 0x02, &facing);
            }

            // A THIRD mask (0x04): whether we are out of the match (KO'd / spectating). A KO'd
            // player's camera follows whoever they watch, so their position jumped in and out of
            // everyone's range and they flickered between Nearby and Out of range in the Voice
            // Controls panel and the launcher (owner, 2026-11-02). x = 1 means out. Older clients
            // never send this mask; a listener then reads nothing and treats them as in the match.
            {
                bool out = false;
                { std::lock_guard<std::mutex> lock(gPawnSampleMutex); out = gPawnSample.out; }
                OdinPosition flag;
                flag.x = out ? 1.0f : 0.0f; flag.y = 0.0f; flag.z = 0.0f;
                odin_encoder_set_position(gEncoder, 0x04, &flag);
            }
        }

        if ((++logTick % 100) == 0)   // every ~10 s
            VLogF("[voice] pos world=(%.0f, %.0f, %.0f) odin=(%.3f, %.3f, %.3f)",
                px, py, pz, pos.x, pos.y, pos.z);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Push-to-talk
// ---------------------------------------------------------------------------

// True when any window of THIS process is in the foreground. GetAsyncKeyState is global,
// so without this check two clients on one machine both transmit the same microphone the
// moment V is held anywhere - their overlapping streams garble each other.
static bool ThisProcessHasFocus()
{
    HWND fg = GetForegroundWindow();
    if (!fg)
        return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

static DWORD WINAPI VoicePTTThread(LPVOID)
{
    if (!WaitForVoiceInit())
        return 0;

    bool last = false;
    bool muteKeyWasDown = false;   // rising-edge state for the master mute hotkey
    while (gVoiceRunning && !ShutdownGuard::IsShuttingDown())
    {
        const bool voiceOff = gVoiceUserOff.load();
        // Open Mic mode (2026-11-27): the mic sends on its own - the push-to-talk key does nothing there (it kept sending).
        const bool down = !voiceOff && !gCfgOpenMic.load() && ((GetAsyncKeyState(gCfgPTTKey.load()) & 0x8000) != 0) && ThisProcessHasFocus();
        gPTTDown = down;
        if (down != last)
        {
            VLog(down ? "[voice] PTT down" : "[voice] PTT up");
            last = down;
        }

        // Master mute hotkey - same focus-gating as PTT (GetAsyncKeyState is
        // system-global, so without ThisProcessHasFocus() two clients on one PC would
        // toggle each other's mute). Rising-edge only: fires once per physical press,
        // not once per 16ms poll while held.
        const bool muteKeyDown = !voiceOff && ((GetAsyncKeyState(gCfgMuteKey.load()) & 0x8000) != 0) && ThisProcessHasFocus();
        if (muteKeyDown && !muteKeyWasDown)
        {
            const bool wasMuted = gVoiceMutedManually.load();
            gVoiceMutedManually.store(!wasMuted);
            const bool nowMuted = !wasMuted;
            VLog(nowMuted ? "[voice] mic muted (manual)" : "[voice] mic unmuted (manual)");
            VoiceDeviceTest::ShowToast(nowMuted ? "Mic muted" : "Mic unmuted");
        }
        muteKeyWasDown = muteKeyDown;

        this_thread::sleep_for(chrono::milliseconds(16));
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Stats (diagnostics; logs only when the numbers move) + ODIN-room health monitor
// ---------------------------------------------------------------------------

// True when the ODIN room appears dead: peers are known to be in the room (gPeerNames
// non-empty, from Joined/PeerJoined RPCs) but no datagram has arrived for kRoomStaleMs,
// OR odin_room_get_connection_stats reports rx datagrams frozen while we're still sending,
// OR the stats call / room handle itself is unusable. ODIN streams keepalive/comfort-noise
// datagrams continuously for every live peer, so a multi-second gap with peers present is a
// dead transport, not just silence.
static const uint64_t kRoomStaleMs = 6000;

static bool RoomLooksDead(uint64_t nowMs,
                          uint64_t& lastRecvSeenMs, uint64_t lastRecvCount, uint64_t recvCount,
                          uint64_t& lastRxDgSeenMs, uint64_t& lastRxDg,
                          bool sending)
{
    // --- app-level: gStatRecv (OnDatagram increments) ---
    size_t peerCount = 0;
    {
        lock_guard<mutex> lock(gPeerMutex);
        peerCount = gPeerNames.size();
    }
    if (recvCount != lastRecvCount)
        lastRecvSeenMs = nowMs;
    const bool appSilentTooLong =
        (peerCount > 0) && (nowMs - lastRecvSeenMs >= kRoomStaleMs);

    // --- transport-level: ODIN's own connection stats ---
    bool statsBad = false;
    if (gRoom)
    {
        OdinConnectionStats st = {};
        if (odin_room_get_connection_stats(gRoom, &st) == ODIN_ERROR_SUCCESS)
        {
            if (st.udp_rx_datagrams != lastRxDg)
            {
                lastRxDg = st.udp_rx_datagrams;
                lastRxDgSeenMs = nowMs;
            }
            else if (sending && (nowMs - lastRxDgSeenMs >= kRoomStaleMs))
            {
                statsBad = true;   // we're transmitting but nothing is coming back at all
            }
        }
        else
        {
            statsBad = true;       // can't even read stats off the room handle
        }
    }
    else
    {
        statsBad = true;           // no room object while we believe we should be connected
    }

    return appSilentTooLong || statsBad;
}

static DWORD WINAPI VoiceStatsThread(LPVOID)
{
    if (!WaitForVoiceInit())
        return 0;

    uint64_t lp = 0, ls = 0, lr = 0, lo = 0, lm = 0;

    // room-health monitor state
    const uint64_t startMs      = GetTickCount64();
    uint64_t lastRecvSeenMs     = startMs;
    uint64_t lastRxDgSeenMs     = startMs;
    uint64_t lastRxDg           = 0;
    int      deadStreak         = 0;      // consecutive 1s checks the room looked dead
    int      failStreak         = 0;      // consecutive failed ReconnectToRoom attempts
    uint64_t nextAllowedReconnectMs = 0;  // backoff gate

    // Join-race guard: odin_room_create succeeded but the "Joined" RPC (which gives us
    // gOwnPeerId + builds the encoder + the peer name list) never arrived. Without it we
    // can neither transmit nor know who's in the room. Fire one reconnect ~5s in, once.
    // The deadline / handled flag re-arm whenever a NEW room appears (gRoom transitions
    // null -> non-null) so a deferred or server-switch join gets its own fair 5s window
    // rather than inheriting an already-expired one from process start.
    uint64_t joinDeadlineMs = startMs + 5000;
    bool joinRaceHandled = false;
    bool sawRoom = (gRoom != nullptr);

    // BUG FIX (found live 2026-08-30): the first version of this monitor judged a
    // freshly-reconnected room again on the very next 1s tick. A brand-new room takes a
    // few seconds to complete the Joined handshake and for peers to resume sending, so it
    // still looked "dead" by the same yardstick -> reconnect -> still looks dead ->
    // reconnect ... forever, every ~7s, which is WORSE than doing nothing (the room never
    // stays up long enough for audio to actually flow). A reconnect must buy the new room
    // real quiet time before it's judged again.
    const uint64_t kPostReconnectGraceMs = 15000;
    uint64_t reconnectGraceUntilMs = 0;

    while (gVoiceRunning && !ShutdownGuard::IsShuttingDown())
    {
        this_thread::sleep_for(chrono::milliseconds(1000));
        const uint64_t nowMs = GetTickCount64();

        // Prune peer maps: remove any peer we haven't heard a packet from in 60s.
        // Without this the maps grow unbounded across many room joins/leaves.
        {
            const uint64_t kStalePeerMs = 60000;
            lock_guard<mutex> plock(gPeerMutex);
            for (auto it = gPeerLastPacket.begin(); it != gPeerLastPacket.end(); )
            {
                if (nowMs - it->second > kStalePeerMs)
                {
                    const uint32_t pid = it->first;
                    it = gPeerLastPacket.erase(it);
                    gPeerLastActive.erase(pid);
                }
                else
                    ++it;
            }
        }

        const uint64_t p = gStatPushes, s = gStatSent, r = gStatRecv,
                       o = gStatOwnDropped, m = gStatMixedFrames;

        // Re-arm the join-race guard each time a fresh room appears (deferred join, or a
        // server switch via VoicePositionThread's server-scoped (re)join).
        const bool haveRoomNow = (gRoom != nullptr);
        if (haveRoomNow && !sawRoom)
        {
            joinDeadlineMs = nowMs + 5000;
            joinRaceHandled = false;
        }
        sawRoom = haveRoomNow;

        // --- join-race guard: room created but no "Joined" RPC after ~5s ---------------
        // Rare + actionable -> always logged (RVLog, not the debug-only VLog) so a future
        // "can't hear anyone" report carries it.
        if (!joinRaceHandled && gVoiceRunning && gRoom &&
            gOwnPeerId.load() == 0 && nowMs >= joinDeadlineMs)
        {
            joinRaceHandled = true;
            RVLog::Line("VOICE", "room health: no Joined RPC 5s after connect (own peer id 0) - reconnecting");
            if (VoiceLive::ReconnectToRoom(EffectivePlayerName()))
                RVLog::Line("VOICE", "room health: join-race reconnect OK");
            else
                RVLog::Line("VOICE", "room health: join-race reconnect failed - room monitor will retry");
            lastRecvSeenMs = nowMs;
            lastRxDgSeenMs = nowMs;
            lastRxDg = 0;
            deadStreak = 0;
            reconnectGraceUntilMs = nowMs + kPostReconnectGraceMs;
        }

        // --- ODIN room health monitor ---------------------------------------------------
        // Only judge the room when we should genuinely have working voice: in a real
        // session (valid pawn + non-stale game connection), voice enabled, not already in
        // the dead-end recovery's own rejoin path, not still muted-by-the-user, AND not
        // within the post-reconnect grace period (a freshly (re)connected room needs real
        // time to complete the Joined handshake and for peers to resume sending before it's
        // fair to judge it again - see kPostReconnectGraceMs's comment).
        // gRoom != nullptr: when the room join is deferred (no game server known yet, or the
        // server-scoped (re)join hasn't completed) there is deliberately no room - the
        // health monitor must stand down, not try to "reconnect" a room that VoicePositionThread
        // is about to create itself (that would be two threads racing odin_room_free/create).
        const bool shouldHaveVoice =
            gCfgEnabled && gInSessionRecently.load() && !gNeedsReconnect.load() &&
            gRoom != nullptr && nowMs >= reconnectGraceUntilMs;

        if (shouldHaveVoice)
        {
            const bool sending = (s != ls);   // we transmitted something in the last second
            const bool dead = RoomLooksDead(nowMs, lastRecvSeenMs, lr, r,
                                            lastRxDgSeenMs, lastRxDg, sending);
            if (dead)
            {
                deadStreak++;
                // Require 2 consecutive dead seconds (debounce) AND respect the backoff.
                if (deadStreak >= 2 && nowMs >= nextAllowedReconnectMs)
                {
                    RVLog::Line("VOICE", "room health: ODIN room looks dead (" +
                        std::to_string(deadStreak) + " checks) - reconnecting");
                    if (VoiceLive::ReconnectToRoom(EffectivePlayerName()))
                    {
                        RVLog::Line("VOICE", "room health: reconnect OK - grace period " +
                            std::to_string(kPostReconnectGraceMs / 1000) + "s before re-judging");
                        failStreak = 0;
                        deadStreak = 0;
                        lastRecvSeenMs = nowMs;
                        lastRxDgSeenMs = nowMs;
                        lastRxDg = 0;
                        gVoiceMutedByDisconnect.store(false);  // fresh room is healthy
                        // Give the new room real quiet time before it can be judged/torn down
                        // again - this is what stops the reconnect-every-7s thrash.
                        reconnectGraceUntilMs = nowMs + kPostReconnectGraceMs;
                        nextAllowedReconnectMs = reconnectGraceUntilMs;
                    }
                    else
                    {
                        failStreak++;
                        const uint64_t backoff =
                            (failStreak >= 5) ? 30000 : (1000ull << failStreak);   // 2,4,8,16,30..s
                        nextAllowedReconnectMs = nowMs + backoff;
                        if (failStreak <= 5)
                            RVLog::Line("VOICE", "room health: reconnect failed (attempt " +
                                std::to_string(failStreak) + ") - retry in " +
                                std::to_string(backoff) + "ms");
                    }
                }
            }
            else
            {
                deadStreak = 0;
                failStreak = 0;
            }
        }
        else
        {
            // Either not in a proximity session, or still inside the post-reconnect grace
            // period - keep the timers fresh so judging doesn't resume with a stale
            // baseline (which would otherwise look like an instant new "gap" the moment
            // shouldHaveVoice goes true again).
            deadStreak = 0;
            lastRecvSeenMs = nowMs;
            lastRxDgSeenMs = nowMs;
        }

        // --- diagnostic STATS line (unchanged behaviour: only logs when numbers move) ---
        if (p == lp && s == ls && r == lr && o == lo && m == lm)
            continue;

        float rtt = 0.0f;
        uint64_t rxDg = 0;
        if (gRoom)
        {
            OdinConnectionStats st = {};
            if (odin_room_get_connection_stats(gRoom, &st) == ODIN_ERROR_SUCCESS)
            {
                rtt = st.rtt;
                rxDg = st.udp_rx_datagrams;
            }
        }
        VLogF("[voice] STATS push=+%llu sent=+%llu recv=+%llu ownDropped=+%llu mixed=+%llu peakIn=%.3f rtt=%.0fms rxDg=%llu",
            (unsigned long long)(p - lp), (unsigned long long)(s - ls),
            (unsigned long long)(r - lr), (unsigned long long)(o - lo),
            (unsigned long long)(m - lm), (double)gStatPeakIn,
            (double)rtt, (unsigned long long)rxDg);
        lp = p; ls = s; lr = r; lo = o; lm = m;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

void StartVoiceThreads()
{
    // A replay window (My Matches / Match History, and the panel's Review Replay - the launcher starts it with
    // -RVReplayWindow) is only watching a recording: it never joins voice (owner 2026-10-30).
    if (wcsstr(GetCommandLineW(), L"-RVReplayWindow") != nullptr)
    {
        VLog("[voice] replay window - voice chat stays off");
        return;
    }
    CreateThread(nullptr, 0, VoiceInitThread,     nullptr, 0, nullptr);
    CreateThread(nullptr, 0, VoiceMicThread,      nullptr, 0, nullptr);
    CreateThread(nullptr, 0, VoicePlaybackThread, nullptr, 0, nullptr);
    CreateThread(nullptr, 0, VoicePositionThread, nullptr, 0, nullptr);
    CreateThread(nullptr, 0, VoicePTTThread,      nullptr, 0, nullptr);
    CreateThread(nullptr, 0, VoiceStatsThread,    nullptr, 0, nullptr);
}

void StopVoiceThreads()
{
    // Signal all voice threads to exit their loops. The threads check these flags
    // (and ShutdownGuard::IsShuttingDown) on every iteration, so they will exit on
    // their own within one sleep interval. We do NOT block here - during process
    // termination the OS will reap any thread that is mid-sleep.
    gVoiceRunning.store(false);
    gWhosTalkingRunning.store(false);

    // Tear down the ODIN room so remote peers see us leave immediately rather
    // than waiting for the process to die. Safe if never started (gRoom == null).
    OdinRoom* room = gRoom;
    gRoom = nullptr;
    if (room)
    {
        odin_room_close(room);
        odin_room_free(room);
    }

    // Release the encoder/decoders.
    {
        lock_guard<mutex> lk(gEncoderMutex);
        if (gEncoder) { odin_encoder_free(gEncoder); gEncoder = nullptr; }
    }
    {
        lock_guard<mutex> lk(gDecoderMutex);
        for (auto& kv : gDecoders) { odin_decoder_free(kv.second); }
        gDecoders.clear();
    }

    // Stop WASAPI clients so the OS releases the audio endpoints.
    if (gCapture.Client) gCapture.Client->Stop();
    if (gRender.Client)  gRender.Client->Stop();

    VLog("[voice] StopVoiceThreads - all flags cleared, resources released");
}

// ---------------------------------------------------------------------------
// VoiceDevices - read-only device enumeration + config accessors for VoiceDeviceUI.cpp
// (the in-game Audio tab). Only ever reads device names/config; never opens/activates a
// device - that stays exclusively owned by gCapture/gRender in this file, and by
// VoiceDeviceTest.cpp's own short-lived test sessions.
// ---------------------------------------------------------------------------
namespace VoiceDevices
{
    static vector<string> ListDeviceNames(EDataFlow flow)
    {
        vector<string> names;
        IMMDeviceEnumerator* enumr = nullptr;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                __uuidof(IMMDeviceEnumerator), (void**)&enumr)) || !enumr)
            return names;

        IMMDeviceCollection* devices = nullptr;
        if (SUCCEEDED(enumr->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &devices)) && devices)
        {
            UINT count = 0;
            devices->GetCount(&count);
            for (UINT i = 0; i < count; i++)
            {
                IMMDevice* dev = nullptr;
                if (FAILED(devices->Item(i, &dev)) || !dev)
                    continue;
                const string name = GetDeviceFriendlyName(dev);
                if (!name.empty())
                    names.push_back(name);
                dev->Release();
            }
            devices->Release();
        }
        enumr->Release();
        return names;
    }

    vector<string> ListMicNames()     { return ListDeviceNames(eCapture); }
    vector<string> ListSpeakerNames() { return ListDeviceNames(eRender); }

    string GetPreferredMicDevice()     { return gCfgMicDeviceMatch; }
    string GetPreferredSpeakerDevice() { return gCfgSpeakerDeviceMatch; }
}

// ---------------------------------------------------------------------------
// VoiceBridge - the only handles TextChat.cpp gets into the live voice session.
// ---------------------------------------------------------------------------
namespace VoiceBridge
{
    bool SendRoomDatagram(const unsigned char* bytes, unsigned int len)
    {
        if (!bytes || len == 0 || !gRoom)
            return false;
        return odin_room_send_datagram(gRoom, bytes, len) == ODIN_ERROR_SUCCESS;
    }

    // --- Text chat transport: the RPC "message" channel, not the datagram one ----
    //
    // WHY THIS EXISTS. Text chat used to ride odin_room_send_datagram() with a
    // hand-built buffer carrying a 4-byte magic prefix. Locally that returns
    // ODIN_ERROR_SUCCESS, so our log said "sent" every time - but the other player
    // never got anything, for a whole session, while VOICE flowed fine in both
    // directions (recv=+50/mixed=+50 the entire time).
    //
    // The reason is in odin.h: odin_room_send_datagram is documented as "Sends an
    // ENCODED VOICE PACKET". Real voice datagrams come out of odin_encoder_pop(),
    // so they carry the encoder's framing/sequencing and a peer binding the SFU
    // understands. Our raw buffer never went through an encoder, so the server has
    // nothing valid to route and drops it instead of relaying. Every previous fix
    // attempt looked at the RECEIVE side (proximity, rooms, positions) - but the
    // message was dying at the server, before any receiver code ever ran. The only
    // reason we saw our own text at all is the deliberate local echo in
    // SendOnChannel (m.self = true), which never touches the network.
    //
    // ODIN separates "datagram" (media) from "message" (arbitrary peer payload) -
    // see OdinCipher, which has encrypt_datagram AND encrypt_message as distinct
    // paths, the message one keyed by peer_id. Messages are not delivered through
    // on_datagram; the room only has two inbound callbacks (on_datagram, on_rpc),
    // so a peer message arrives as an RPC. We therefore SEND it as an RPC too.
    //
    // Payload is base64 so arbitrary bytes survive a JSON string field intact.
    // Shared by both rooms - the wire format is identical, only the destination
    // differs, so the encoding lives in one place.

    bool SendRoomMessage(const unsigned char* bytes, unsigned int len)
    {
        if (!bytes || len == 0 || !gRoom)
            return false;

        const string json = BuildChatRpc(bytes, len);
        const bool ok = odin_room_send_rpc(gRoom, json.c_str()) == ODIN_ERROR_SUCCESS;
        VLogF("[voice] chat RPC send %s (%u bytes)", ok ? "ok" : "FAILED", len);
        return ok;
    }

    bool SendGlobalRoomMessage(const unsigned char* bytes, unsigned int len)
    {
        if (!bytes || len == 0)
            return false;

        // Join lazily on the first Global message. Most players never use the tab,
        // and holding a second room open for all of them would be a connection per
        // player for nothing.
        if (!VoiceLive::EnsureGlobalRoom())
            return false;

        lock_guard<mutex> lock(gGlobalRoomMutex);
        if (!gGlobalRoom)
            return false;

        // NOT JOINED YET - queue it. Sending now would return SUCCESS and deliver
        // nothing: the handle exists but the connection does not, and the room's
        // "joined" status is several hundred ms away. That is what made the very
        // first Global message of a session appear only to the sender.
        if (!gGlobalRoomJoined.load())
        {
            if (gGlobalPending.size() < kGlobalPendingMax)
            {
                gGlobalPending.emplace_back(bytes, bytes + len);
                VLogF("[voice] GLOBAL chat queued (%u bytes) - room still joining", len);
            }
            else
            {
                VLog("[voice] GLOBAL chat dropped - queue full, room never joined");
            }
            // Reported as sent: it will go out, and the local echo has already
            // been shown. Returning false here would make the UI say it failed.
            return true;
        }

        const string json = BuildChatRpc(bytes, len);
        const bool ok = odin_room_send_rpc(gGlobalRoom, json.c_str()) == ODIN_ERROR_SUCCESS;
        VLogF("[voice] GLOBAL chat RPC send %s (%u bytes)", ok ? "ok" : "FAILED", len);
        return ok;
    }

    unsigned int OwnPeerId() { return gOwnPeerId.load(); }

    std::string PlayerName()
    {
        // Anonymous mode: present the random per-session name, not the real one.
        const string& n = EffectivePlayerName();
        return n.empty() ? std::string("Player") : n;
    }

    bool PeerWithinVoiceRange(unsigned int peerId, bool* outHavePos)
    {
        if (outHavePos) *outHavePos = false;

        // OUR OWN position must be known before any distance means anything.
        //
        // gLocalPos* default to {0,0,0}, and in odin space that is a real coordinate
        // (the map origin), not a "no data" sentinel. A player standing in Playground
        // sits around odin (-3.2, -14.0, 0.2) - roughly 14 units from the origin -
        // while "in range" is <= 1.0. So before VoicePositionThread publishes the
        // first real sample, EVERY peer measured ~14 units away and counted as
        // known-far.
        //
        // That is what broke nearby text chat: TextChat::HandleIncomingDatagram
        // drops a CH_NEARBY message when havePos is true and inRange is false. The
        // peer had a decoder and a position (so havePos was true), we compared it
        // against our own placeholder origin, and the message was silently discarded
        // even though both players were standing next to each other. The fail-open
        // rule never fired, because from the caller's point of view we DID have
        // position data - it was just ours that was missing.
        //
        // Report "no position" instead, so every caller takes its fail-open path
        // until we genuinely know where we are.
        if (!gLocalPosValid.load())
            return false;

        const float lx = gLocalPosX.load(), ly = gLocalPosY.load(), lz = gLocalPosZ.load();

        lock_guard<mutex> lock(gDecoderMutex);
        auto it = gDecoders.find(peerId);
        if (it == gDecoders.end() || !it->second)
            return false;

        OdinPosition peerPos{};
        uint32_t n = 0;
        if (odin_decoder_get_positions(it->second, 0x01, &peerPos, &n) != ODIN_ERROR_SUCCESS || n == 0)
            return false;   // decoder exists but no position sample yet

        if (outHavePos) *outHavePos = true;

        // Peer positions come back ALREADY scaled by 1/gCfgRange (odin space):
        // "within range" == distance <= 1.0 in that space. Same test the
        // playback loop uses to decide whether to play a peer at all.
        const float dx = peerPos.x - lx, dy = peerPos.y - ly, dz = peerPos.z - lz;
        return (dx * dx + dy * dy + dz * dz) <= 1.0f;
    }

    // True whenever "everyone in my ODIN room is on my game server" is NOT provable.
    // Nearby chat must be suppressed while this holds - that room can contain players
    // from other servers, and proximity alone cannot tell them apart (ODIN positions
    // are raw world coordinates with no server identity, so two players on different
    // servers standing at similar coordinates look adjacent).
    //
    // This deliberately tests the room we are ACTUALLY JOINED TO
    // (gRoomBuiltForServerKey), not merely the server address we have learned
    // (gGameServerKey). Those two are not the same thing, and assuming they were is
    // what let cross-server nearby chat through:
    //
    //   SaveTracer captures "open <ip:port>" and sets gGameServerKey immediately, but
    //   the ODIN room is only re-joined later, by VoicePositionThread's reconciliation
    //   (100ms tick, and ReconnectToRoom can fail and retry). In between - and for as
    //   long as the rejoin keeps failing - gGameServerKey names the NEW server while
    //   the socket is still in the OLD server's room, or in the worldwide fallback.
    //   The old check (gGameServerKey.empty()) returned false there, so the guard
    //   opened while we were still receiving another server's traffic.
    //
    // Conditions for nearby to be trusted, all required:
    //   - a room object exists
    //   - we know our own game server address
    //   - the room we are in was built FOR that exact address
    // NOTE on locking: gRoomBuiltForServerKey is written by the voice threads WITHOUT
    // holding gGameServerMutex (see ReconnectToRoom / VoiceInitThread), and it is
    // assigned from CurrentGameServerKey(), which takes that mutex itself. So this
    // must NOT hold gGameServerMutex across reading both - copy the server key out
    // under the lock, then compare against the room key outside it. A torn read here
    // is harmless in the only direction that matters: any mismatch or in-flight change
    // resolves to "true" (suppress nearby), which is the safe answer.
    bool InGlobalFallbackRoom()
    {
        string serverKey;
        {
            lock_guard<mutex> lock(gGameServerMutex);
            serverKey = gGameServerKey;
        }

        if (serverKey.empty())
            return true;                                 // no server known yet
        if (!gRoom)
            return true;                                 // no room at all
        const string roomKey = gRoomBuiltForServerKey;   // snapshot once
        if (roomKey.empty())
            return true;                                 // room is the worldwide fallback
        return roomKey != serverKey;                     // room belongs to a DIFFERENT server
    }

    bool InSession() { return gInSessionRecently.load(); }

    // Cross-server voice leak fix: SaveTracer.cpp calls this with the "host:port" the client
    // connected to (parsed from the "open ip:port" console command) - or "" the instant a
    // disconnect / return-to-menu is detected. The value picks the ODIN room id (see the
    // "Server-scoped ODIN room id" section): distinct server -> distinct room -> players on
    // other Rumbleverse servers are never in your voice/text room. Passing "" leaves the
    // current room up (VoiceLive::MuteForDisconnect already silences it locally); the next
    // real "open" re-latches and VoicePositionThread rejoins the correct room. Idempotent -
    // a repeated identical address is ignored, so it's safe to call on every "open".
    void SetGameServer(const std::string& hostPort)
    {
        const string norm = NormalizeServerKey(hostPort);
        {
            lock_guard<mutex> lock(gGameServerMutex);
            if (norm == gGameServerKey)
                return;   // no change
            gGameServerKey = norm;
        }
        if (norm.empty())
            RVLog::Line("VOICE", "game server cleared (disconnect/menu) - voice room stays until next connect");
        else
            RVLog::Line("VOICE", "game server = \"" + norm + "\" - voice room will bind to this server");

        // Push the change to Discord now rather than waiting for its 5s poll.
        // Polling alone loses a switch that happens and reverts inside one tick,
        // leaving the profile advertising a server the player already left.
        DiscordPresence::NotifyServerChanged();
        // The actual odin_room_create / teardown happens on VoicePositionThread's next tick
        // (it owns gRoom's lifecycle and only (re)joins when genuinely back in a session).
    }

    std::string GameServer()
    {
        lock_guard<mutex> lock(gGameServerMutex);
        return gGameServerKey;
    }
}
