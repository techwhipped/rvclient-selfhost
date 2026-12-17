// PatchBridge.cpp - slim named-pipe bridge for the PatchClient build.
//
// The full client's Bridge.cpp carries the whole launcher protocol, including
// the wardrobe/party/friends surfaces that are native-owned now. This is the
// same pipe and the same wire format, implementing only what the slimmed
// launcher still speaks:
//
//   in : SETCFG|key|val            -> RVVoiceConfig.txt + live VoiceLive apply
//        MUTE|name|0/1             -> local mute set (voice + text chat honor it)
//        SEND|ch|text              -> TextChat::SendFromApp
//        JOIN|host:port            -> DiscordPresence::QueueJoin (game-thread exec)
//        SRVNAME|host:port|name    -> DiscordPresence::SetServerName (presence shows the name)
//        MICTEST|start|dev / stop  -> MICTEST|failed reply (no loopback in this build)
//        COMMUNITY_STATUS|..       -> stored only (no in-game consumer here)
//        REFRESH                   -> full snapshot on next game-thread tick
//   out: SELF|name, SRV|server, AUDIODEV + AUDIODEV_END, VOICECFG|method|micvolume|spkvolume,
//        STATE|insession, STATE|gamemode, MSG|ch|name|text, NEAR|name|0/1,
//        MICTEST|state
//
// Threading: the pipe thread handles every inbound command except nothing -
// SETCFG/SEND/MUTE are all thread-safe by design (file write + atomics + ODIN
// calls), JOIN is parked for the game thread via DiscordPresence. The only
// game-thread work is SendSnapshot(), driven from Bridge::Tick() which
// PatchClient's LoadingHookDetour pumps.

#include "pch.h"
#include "ClientConfig.h"
#include "Bridge.h"
#include "Logger.h"
#include "TextChat.h"
#include "VoiceControls.h"
#include "VoiceMuteModel.h"
#include "Voice.h"
#include "DiscordPresence.h"
#include "ShutdownGuard.h"
#include "Notice.h"
#include "Weather.h"
#include "WorldStorm.h"
#include "WorldTornado.h"

// PatchClient.cpp: a one-time replay pass from the launcher, parked for the game thread.
void PatchQueueReplay(const std::string& pass);
// PatchClient.cpp: stop the replay that is playing and go back to the menu.
void PatchStopReplay();
void PatchReplayCommand(const std::string& line);   // the launcher drives the replay (REPLAYCMD)


#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <string>
#include <vector>
#include <set>
#include <map>
#include <mutex>
#include <thread>
#include <atomic>
#include <cstdio>
#include <mmdeviceapi.h>

using namespace std;

extern std::atomic<bool> g_RvAuthRetryNow;   // PatchClient.cpp login loop
void RVSetBackendParty(const std::string& id, int size, bool leader);   // PatchClient.cpp (party joins)
void RVQueueAutoMatch(const std::string& config, const std::string& region);   // PatchClient.cpp (auto-queue)
void RVCancelAutoMatch();
void RVQueueCustomMatch(const std::string& config, const std::string& code,
                        int joinTimer, bool openToPublic, bool create);   // PatchClient.cpp (custom matches)
void RVRequestRestrictedUnlock();   // PatchClient.cpp (RestrictedMatchCreation entitlement)
void RVRequestGateProbe();          // PatchClient.cpp (Restricted Matches gate inputs)
void RVSetPrivateFollow(const std::string& address);   // PatchClient.cpp (Play Again on a private server)
void RVSetHostKey(const std::string& key);   // PatchClient.cpp (console access, live from the admin page)
bool RVIsAtMenu();                  // PatchClient.cpp (Frontend / entry world: on no server)

static void BLog(const string& msg) { RVLog::Line("BRIDGE", msg); }

// ---------------------------------------------------------------------------
// Pipe name - "rvclient-bridge", overridable for dev/parallel instances via
// -RVBridgePipe=<name> on the game command line or RVCLIENT_BRIDGE_PIPE env.
// ---------------------------------------------------------------------------
static std::wstring gPipeName = L"\\\\.\\pipe\\rvclient-bridge";

static unsigned short gWinePort = 47817;   // the Wine bridge port: kWineBridgePort unless overridden

// Under Wine the bridge is a TCP port, and a port - unlike a pipe name - is one per machine. A
// second game on the same box (the launcher's replay window) therefore needs its own, or whichever
// started first keeps the only bridge there is. Same two ways in as the pipe name.
static void ResolveWinePort()
{
    char val[32] = { 0 };
    wchar_t* cmd = GetCommandLineW();
    const wchar_t* p = wcsstr(cmd, L"-RVBridgePort=");
    if (p)
    {
        p += 14;
        int i = 0;
        while (p[i] >= L'0' && p[i] <= L'9' && i < 31) val[i] = (char)p[i], i++;
        val[i] = 0;
    }
    if (val[0] == 0)
    {
        DWORD n = GetEnvironmentVariableA("RVCLIENT_BRIDGE_PORT", val, sizeof(val));
        if (n == 0 || n >= sizeof(val)) val[0] = 0;
    }
    const int want = val[0] ? atoi(val) : 0;
    if (want > 1024 && want < 65536) gWinePort = (unsigned short)want;
}

static void ResolvePipeName()
{
    char pipeName[256] = { 0 };
    wchar_t* cmd = GetCommandLineW();
    const wchar_t* p = wcsstr(cmd, L"-RVBridgePipe=");
    if (p)
    {
        p += 14;
        int i = 0;
        while (p[i] && p[i] != L' ' && i < 255)
            pipeName[i] = (char)p[i], i++;
        pipeName[i] = 0;
    }
    if (pipeName[0] == 0)
    {
        DWORD n = GetEnvironmentVariableA("RVCLIENT_BRIDGE_PIPE", pipeName, sizeof(pipeName));
        if (n == 0 || n >= sizeof(pipeName))
            pipeName[0] = 0;
    }
    if (pipeName[0] != 0)
        gPipeName = L"\\\\.\\pipe\\" + std::wstring(pipeName, pipeName + strlen(pipeName));
}

// Strips '|' and newlines - the wire format is pipe-delimited.
static string WireSafe(const string& s)
{
    string out = s;
    for (char& c : out)
        if (c == '|' || c == '\r' || c == '\n') c = ' ';
    return out;
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
static std::atomic<bool> gRunning{ false };
static std::atomic<bool> gConnected{ false };
static std::thread       gThread;
static HANDLE            gPipe = INVALID_HANDLE_VALUE;
static std::mutex        gWriteLock;
static std::mutex        gMuteLock;
static std::set<string>  gMuted;
static std::atomic<bool> gSnapshotRequested{ false };
static ULONGLONG         gLastStatePush = 0;
static std::string       gCommunityStatus;

// ---------------------------------------------------------------------------
// Outbound
// ---------------------------------------------------------------------------
// Outbound lines are QUEUED and written by the pipe thread - callers (the game
// thread's Tick among them) never touch the pipe handle. The old direct
// WriteFile on a synchronous pipe serialized behind the pipe thread's pending
// ReadFile, so the game thread blocked until the launcher next spoke: the
// "freeze as soon as rVclient connects" launch hang.
static std::string gOutQueue;               // guarded by gWriteLock
static HANDLE      gSendEvent = nullptr;    // auto-reset, signals the pipe thread
static const size_t kMaxQueuedBytes = 256 * 1024;

void Bridge::Send(const std::string& line)
{
    if (!gConnected.load()) return;
    {
        std::lock_guard<std::mutex> lk(gWriteLock);
        if (gOutQueue.size() + line.size() + 1 > kMaxQueuedBytes)
            return;   // launcher not draining - drop rather than grow unbounded
        gOutQueue += line;
        gOutQueue += '\n';
    }
    if (gSendEvent) SetEvent(gSendEvent);
}

bool Bridge::IsConnected() { return gConnected.load(); }

bool Bridge::IsMuted(const std::string& playerName)
{
    std::lock_guard<std::mutex> lk(gMuteLock);
    for (const auto& name : gMuted)
        if (VoiceMuteModel::Key(name) == VoiceMuteModel::Key(playerName)) return true;
    return false;
}

std::vector<std::string> Bridge::MutedNames()
{
    std::lock_guard<std::mutex> lock(gMuteLock);
    return {gMuted.begin(), gMuted.end()};
}

// Last value sent per state key, so the 2s cadence only puts CHANGED lines on
// the wire. Game-thread only; cleared by a full snapshot.
static std::map<string, string> gLastSent;

static void SendIfChanged(const string& key, const string& line, bool force)
{
    auto it = gLastSent.find(key);
    if (!force && it != gLastSent.end() && it->second == line) return;
    gLastSent[key] = line;
    Bridge::Send(line);
}

// Game-thread only - reads GameState/world for STATE pushes. Pumped by
// Bridge::Tick() from PatchClient's LoadingHookDetour.
//
// full = connect/REFRESH: also lists the audio devices and re-sends every key.
// The device list is a fresh MMDevice enumeration (COM enumerator + a property
// store open per endpoint, twice) - a few ms, more with many/virtual/Bluetooth
// devices - so it must NOT run on the 2s cadence: doing that on the game
// thread was a hitch every 2 seconds for as long as the launcher was open.
static void SendSnapshotImpl(bool full)
{
    if (!gConnected.load()) return;
    if (full) { gLastSent.clear(); VoiceControls::SendSnapshot(); }

    const string self = WireSafe(VoiceBridge::PlayerName());
    if (!self.empty()) SendIfChanged("self", "SELF|" + self, full);

    if (full)
    {
        const string curMic = VoiceDevices::GetPreferredMicDevice();
        const string curSpk = VoiceDevices::GetPreferredSpeakerDevice();
        for (const string& n : VoiceDevices::ListMicNames())
            Bridge::Send("AUDIODEV|mic|" + WireSafe(n) + "|" + (n == curMic ? "1" : "0"));
        for (const string& n : VoiceDevices::ListSpeakerNames())
            Bridge::Send("AUDIODEV|spk|" + WireSafe(n) + "|" + (n == curSpk ? "1" : "0"));
        Bridge::Send("AUDIODEV_END");
    }

    const bool micOn   = VoiceLive::IsMicEnabled();
    const bool openMic = VoiceLive::IsOpenMicIntroEnabled();
    const char* method = !micOn ? "listen" : VoiceLive::IsOpenMic() ? "openmic" : (openMic ? "ptt_openmic" : "ptt");
    SendIfChanged("method", string("VOICECFG|method|") + method, full);
    {
        char lv[32];
        snprintf(lv, sizeof(lv), "%.4f", VoiceLive::GetOpenMicLevel());
        SendIfChanged("openmiclevel", string("VOICECFG|openmiclevel|") + lv, full);
    }
    SendIfChanged("micvolume", "VOICECFG|micvolume|" +
                  std::to_string((int)(VoiceLive::GetMicVolume() * 100.0f + 0.5f)), full);
    SendIfChanged("spkvolume", "VOICECFG|spkvolume|" +
                  std::to_string((int)(VoiceLive::GetSpeakerVolume() * 100.0f + 0.5f)), full);

    // At the menu the player is on no server: say "" so the launcher's Join buttons for the last one are not left off.
    SendIfChanged("srv", "SRV|" + (RVIsAtMenu() ? string() : WireSafe(VoiceBridge::GameServer())), full);
    SendIfChanged("insession", string("STATE|insession|") + (VoiceBridge::InSession() ? "1" : "0"), full);

    int gm = 0, tm = 0;
    string worldName;
    if (!VoiceLive::AtMainMenu())
    {
        // World's own GameState pointer + a name cached per world - no
        // FindObjects<> walk / GetFullName() on this 2s cadence.
        CG::UWorld* World = CG::UWorld::GWorld ? CG::UWorld::GWorld[0] : nullptr;
        static CG::UWorld* s_NamedWorld = nullptr;
        static string s_WorldName;
        if (World && World != s_NamedWorld)
        {
            s_NamedWorld = World;
            s_WorldName = World->GetName();
        }
        worldName = World ? s_WorldName : string();
        static CG::UClass* s_GsClass = CG::ASheikGameStateCommon::StaticClass();
        CG::AGameStateBase* GS = World ? World->GameState : nullptr;
        if (GS && s_GsClass && GS->IsA(s_GsClass))
        {
            gm = (int)static_cast<CG::ASheikGameStateCommon*>(GS)->CurrentGameModeType;
            tm = (int)static_cast<CG::ASheikGameStateCommon*>(GS)->CurrentTeamMode;
        }
    }
    SendIfChanged("gamemode", "STATE|gamemode|" + std::to_string(gm) + "|" + std::to_string(tm) +
                  "|" + WireSafe(VoiceBridge::GameServer()) + "|" + WireSafe(worldName), full);
}

void Bridge::SendSnapshot() { SendSnapshotImpl(true); }

// Called every game-thread tick. A full snapshot on connect/REFRESH; otherwise
// a cheap every-2s check that only sends state that changed.
void Bridge::Tick()
{
    if (!gConnected.load()) return;
    const ULONGLONG now = GetTickCount64();
    const bool full = gSnapshotRequested.exchange(false);
    if (!full && now - gLastStatePush < 2000)
        return;
    gLastStatePush = now;
    SendSnapshotImpl(full);
}

// Wardrobe/loadout pushes belonged to the deleted launcher Clothing page.
// Kept as no-ops so Voice.cpp/TextChat.cpp callers link without the dead code.
void Bridge::SendWardrobe()     {}
void Bridge::FlushPendingWear() {}

// ---------------------------------------------------------------------------
// Inbound
// ---------------------------------------------------------------------------
static void HandleLine(const string& line)
{
    if (line.empty()) return;
    vector<string> f;
    size_t pos = 0;
    while (true)
    {
        size_t bar = line.find('|', pos);
        if (bar == string::npos) { f.push_back(line.substr(pos)); break; }
        f.push_back(line.substr(pos, bar - pos));
        pos = bar + 1;
    }
    if (f.empty()) return;

    if (f[0] == "SEND" && f.size() >= 3)
    {
        // SEND|<channel>|<text> - text may itself contain '|', rejoin the tail.
        string text = f[2];
        for (size_t i = 3; i < f.size(); ++i) text += "|" + f[i];
        TextChat::SendFromApp(atoi(f[1].c_str()), text);
    }
    else if (f[0] == "NOTICE" && f.size() >= 2)
    {
        // NOTICE|<id>|<title>|<text> - the launcher heard the player was removed / banned / timed out /
        // name-blocked, or got a message from the team: show it in game (Notice drops a notice id it
        // already showed, and the launcher's copy of a removal the kick message just showed).
        // UTF-8 on the wire, so accents / emoji / quotes in team messages come through as typed.
        auto wide = [](const string& s) {
            const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
            std::wstring w(n > 0 ? n : 0, L' ');
            if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
            return w;
        };
        const bool withId = f.size() >= 4;
        string text = withId ? f[3] : f[1];
        for (size_t i = withId ? 4 : 2; i < f.size(); ++i) text += "|" + f[i];
        Notice::ShowReason(wide(text), withId ? wide(f[2]) : std::wstring(), withId ? f[1] : string());
    }
    else if (f[0] == "MUTE" && f.size() >= 3)
    {
        {
            std::lock_guard<std::mutex> lk(gMuteLock);
            for (auto it = gMuted.begin(); it != gMuted.end(); )
                if (VoiceMuteModel::Key(*it) == VoiceMuteModel::Key(f[1])) it = gMuted.erase(it); else ++it;
            if (f[2] == "1") gMuted.insert(f[1]);
        }
        VoiceControls::SendSnapshot();
    }
    else if (f[0] == "VMUTE" && f.size() == 3 && (f[2] == "0" || f[2] == "1"))
    {
        VoiceControls::SetMuted(VoiceMuteModel::Unhex(f[1]), f[2] == "1");
    }
    else if (f[0] == "SETCFG" && f.size() >= 3)
    {
        const string& key = f[1];
        string val = f[2];
        for (size_t i = 3; i < f.size(); ++i) val += "|" + f[i];

        const bool keyOk = !key.empty() && key.size() < 64 &&
            key.find_first_not_of("abcdefghijklmnopqrstuvwxyz"
                                  "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == string::npos;
        if (!keyOk) { BLog("SETCFG rejected - bad key name"); return; }

        VoiceConfig::WriteLine(key, val);

        if (key == "discord_presence")
            DiscordPresence::SetEnabled(val != "0");
        else if (key == "discord_server_visibility")
            DiscordPresence::SetPublicServer(val == "public");
        else if (key == "voice_mic_device")
            VoiceLive::RequestMicDevice(val);
        else if (key == "voice_speaker_device")
            VoiceLive::RequestSpeakerDevice(val);
        else if (key == "voice_player_name")
        {
            VoiceLive::SetPlayerName(val);
            Bridge::Send("SELF|" + WireSafe(val));
        }
        else if (key == "voice_method")
        {
            // "openmic" (2026-11-26): talk without holding a key (noise gate) - Client.dll from 1.7.87.
            const bool listen  = (val == "listen");
            const bool openMic = (val == "ptt_openmic");
            VoiceLive::SetMicEnabled(!listen);
            VoiceLive::SetOpenMicIntroEnabled(openMic);
            VoiceLive::SetOpenMic(val == "openmic");
        }
        else if (key == "voice_open_mic_level")
            VoiceLive::SetOpenMicLevel((float)atof(val.c_str()));
        else if (key == "voice_enabled")
            VoiceLive::SetVoiceEnabled(val != "0");
        else if (key == "voice_mute_all")
            VoiceLive::SetMuteAll(val != "0");
        else if (key == "voice_mic_volume_pct")
            VoiceLive::SetMicVolume((float)atoi(val.c_str()) / 100.0f);
        // Launcher Voice tab sliders (0.0-2.0): applied live, already saved above.
        else if (key == "voice_mic_volume")
            VoiceLive::SetMicVolume((float)atof(val.c_str()));
        else if (key == "voice_speaker_volume")
            VoiceLive::SetSpeakerVolume((float)atof(val.c_str()));
        else if (key == "voice_speaker_volume_pct")
            VoiceLive::SetSpeakerVolume((float)atoi(val.c_str()) / 100.0f);
        // Launcher Voice tab key pickers: push-to-talk / mute-toggle key, applied live (the
        // PTT thread reads the new key on its next poll). Windows virtual-key code, 0x.. hex.
        // Left/right mouse button and Esc are refused - PTT on the attack button would
        // broadcast every punch, and Esc opens the menu.
        else if (key == "voice_ptt_key" || key == "voice_mute_key")
        {
            const int vk = (int)strtol(val.c_str(), nullptr, 0);
            if (vk <= 0x02 || vk == 0x1B || vk > 0xFE)
            {
                // Saved above already - put the key in use back so the next launch keeps it.
                char cur[8];
                snprintf(cur, sizeof(cur), "0x%02X",
                         key == "voice_ptt_key" ? VoiceLive::GetPTTKey() : VoiceLive::GetMuteKey());
                VoiceConfig::WriteLine(key, cur);
                BLog("SETCFG " + key + " rejected - key not allowed: " + val);
            }
            else if (key == "voice_ptt_key")
                VoiceLive::SetPTTKey(vk);
            else
                VoiceLive::SetMuteKey(vk);
        }
    }
    else if (f[0] == "SRVNAME" && f.size() >= 2)
    {
        // The launcher's server-list name for the server the game is on (Discord presence).
        DiscordPresence::SetServerName(f[1], f.size() >= 3 ? f[2] : string());
    }
    else if (f[0] == "PARTYMATCH" && f.size() >= 4)
    {
        // PARTYMATCH|<backend party id>|<size>|<leader 0/1> - matchmaking placed our party; the next
        // matchmaking travel joins with these party fields (PatchClient.cpp BuildPartyTravelOptionsLeaf).
        RVSetBackendParty(f[1], atoi(f[2].c_str()), f[3] == "1");
    }
    else if (f[0] == "CUSTOMMATCH" && f.size() >= 4)
    {
        // CUSTOMMATCH|<create|join>|<config>|<CODE>[|<joinTimerSeconds>|<openToPublic 0/1>]
        // The launcher's Custom Match page: the player picks the mode, types their own invite
        // code and (when creating) how long it stays open. Parked for the game thread, which
        // calls the native StartMatchmaking - see TickCustomMatchRequest in PatchClient.cpp.
        const bool create = f[1] == "create";
        // The launcher sends SECONDS; the native StartMatchmaking takes the Create screen's
        // MINUTES (1-10) and converts them itself. Passed on as seconds, 900 became 15 hours
        // and every launcher-made match got the server's 600 s maximum.
        const int joinTimerSec = f.size() >= 5 ? atoi(f[4].c_str()) : 0;
        const int joinTimer = joinTimerSec > 0 ? (std::min)(10, (std::max)(1, (joinTimerSec + 59) / 60)) : 0;
        const bool openToPublic = f.size() >= 6 && f[5] == "1";
        RVQueueCustomMatch(f[2], f[3], joinTimer, openToPublic, create);
    }
    else if (f[0] == "AUTOQUEUE" && f.size() >= 2)
    {
        // AUTOQUEUE|<config>|<region> - the launcher's auto-queue: a lobby takes this player now, so start
        // matchmaking in the QUEUED mode (not the menu's pick) once the menu or Playground is up.
        RVQueueAutoMatch(f[1], f.size() >= 3 ? f[2] : std::string("auto"));
    }
    else if (f[0] == "HOSTTOOLS" && f.size() >= 2)
    {
        // HOSTTOOLS|<host key> or HOSTTOOLS|- : console access given or taken away on the admin page (self-host launcher).
        RVSetHostKey(f[1] == "-" ? std::string() : f[1]);
    }
    else if (f[0] == "AUTOQUEUECANCEL")
    {
        RVCancelAutoMatch();
    }
    else if (f[0] == "CUSTOMSETTINGS" && f.size() >= 4)
    {
        // CUSTOMSETTINGS|<bots>|<max players>|<1/0 launch when full> - the account's custom-match
        // choices as the backend keeps them (launcher Create tab, or our own settings rows coming back).
        // The settings rows redraw from ClientConfig on the game thread.
        ClientConfig::CustomMatchSettings s;
        s.Bots = atoi(f[1].c_str());
        s.MaxPlayers = atoi(f[2].c_str());
        s.LaunchWhenFull = f[3] == "1";
        ClientConfig::SetCustomMatch(s, true);
    }
    else if (f[0] == "MMREGIONS" && f.size() >= 3)
    {
        // MMREGIONS|<picked key>|<locked 0/1>|<key>~<label>|... - the launcher's matchmaking Region list (Auto,
        // Preferred regions, regions, community and private servers) for the Playground queue bar.
        std::vector<ClientConfig::CustomRegion> Regions;
        for (size_t I = 3; I < f.size(); ++I)
        {
            const size_t Tilde = f[I].find('~');
            if (Tilde == std::string::npos || Tilde == 0) continue;
            const std::string Label = f[I].substr(Tilde + 1);
            std::wstring W(Label.size(), L'\0');
            const int N = MultiByteToWideChar(CP_UTF8, 0, Label.c_str(), (int)Label.size(), &W[0], (int)W.size());
            W.resize(N > 0 ? N : 0);
            Regions.push_back({ f[I].substr(0, Tilde), W });
        }
        ClientConfig::SetMatchRegions(Regions, f[1], f[2] == "1");
    }
    else if (f[0] == "CUSTOMREGIONS" && f.size() >= 2)
    {
        // CUSTOMREGIONS|<picked key>|<key>~<label>|... - the regions with a custom-match server (labels
        // carry the free count) for the Create screen's Region row. Auto is always first.
        std::vector<ClientConfig::CustomRegion> Regions;
        Regions.push_back({ "auto", L"Auto" });
        for (size_t I = 2; I < f.size(); ++I)
        {
            const size_t Tilde = f[I].find('~');
            if (Tilde == std::string::npos || Tilde == 0) continue;
            const std::string Label = f[I].substr(Tilde + 1);
            std::wstring W(Label.size(), L'\0');
            const int N = MultiByteToWideChar(CP_UTF8, 0, Label.c_str(), (int)Label.size(), &W[0], (int)W.size());
            W.resize(N > 0 ? N : 0);
            Regions.push_back({ f[I].substr(0, Tilde), W });
        }
        ClientConfig::SetCustomRegions(Regions, f[1]);
    }
    else if (f[0] == "CUSTOMBUSY" && f.size() >= 3)
    {
        // CUSTOMBUSY|<1 every custom server busy / 0>|<my place in line, 0 = none> - the Create
        // Restricted Match screen reads "Reserve Slot" while busy (StatsOverlay).
        ClientConfig::SetCustomBusy(f[1] == "1", atoi(f[2].c_str()));
    }
    else if (f[0] == "GATEPROBE")
    {
        // Dev helper: log every input the Settings > Social Restricted Matches buttons
        // decide on, so one click says which gate refused rather than leaving us to
        // infer it from the popup text. Read-only - see TickGateProbe in PatchClient.cpp.
        RVRequestGateProbe();
    }
    else if (f[0] == "UNLOCKRESTRICTED")
    {
        // Dev/launcher helper: grant "RestrictedMatchCreation" so the Settings >
        // Social Restricted Matches buttons stop refusing with GN-00-1.
        RVRequestRestrictedUnlock();
    }
    else if (f[0] == "JOIN" && f.size() >= 2)
    {
        // Parked for the game thread - see DiscordPresence::TakePendingJoin.
        DiscordPresence::QueueJoin(f[1]);
    }
    else if (f[0] == "PRIVFOLLOW")
    {
        // PRIVFOLLOW|<host:port> - the launcher follows this player into the next match on that private
        // server (PrivateFollow in the launcher), so Play Again there waits for it instead of queueing for
        // official matchmaking. PRIVFOLLOW| (empty) = not following any more.
        RVSetPrivateFollow(f.size() >= 2 ? f[1] : std::string());
    }
    else if (f[0] == "REPLAYSTOP")
    {
        // The launcher's "Back to the lobby" while a replay is playing. The way out that does not go
        // near the game's own input at all: the player alt-tabs to the launcher they started the
        // replay from and presses the button there. Parked for the game thread like everything else
        // that touches the world.
        RVLog::Line("BRIDGE", "REPLAYSTOP: the launcher asked to stop watching");
        PatchStopReplay();
    }
    else if (f[0] == "REPLAYCMD" && f.size() >= 2)
    {
        // The launcher's replay controls: watch somebody, pause, seek, speed, free camera. Parked
        // for the game thread - every one of them touches the world or the engine's console.
        std::string rest = f[1];
        for (size_t i = 2; i < f.size(); i++) rest += "|" + f[i];
        PatchReplayCommand(rest);
    }
    else if (f[0] == "REPLAY" && f.size() >= 2)
    {
        // REPLAY|<one-time pass> - My Matches or the panel's Review Replay while the game is ALREADY
        // running. Parked for the game thread exactly like JOIN above: the fetch and the console
        // command both touch UObjects, and this is the pipe thread.
        //
        // This build compiles PatchBridge.cpp, NOT Bridge.cpp - the verb existed only in the other
        // one, so clicking Watch with the game open did nothing at all, silently, while the same
        // click with the game closed worked (that path hands the pass over in the environment).
        RVLog::Line("BRIDGE", "REPLAY: the launcher handed a recorded match over - fetching it");
        PatchQueueReplay(f[1]);
    }
    else if (f[0] == "MICTEST" && f.size() >= 2)
    {
        // The in-game loopback preview lives in VoiceDeviceTest.cpp, which is
        // not part of this build. Answer 'failed' so the launcher's button
        // resets instead of hanging in a started state forever.
        Bridge::Send("MICTEST|failed");
    }
    else if (f[0] == "COMMUNITY_STATUS" && f.size() >= 2)
    {
        string msg = f.size() >= 3 ? f[2] : "";
        gCommunityStatus = f[1] + "|" + msg;
    }
    else if (f[0] == "REFRESH")
    {
        gSnapshotRequested = true;
    }
    else if (f[0] == "RETRYAUTH")
    {
        // The launcher (re)connected and linked this PC - retry the game's
        // backend login now instead of on the slow retry cadence.
        g_RvAuthRetryNow.store(true);
        BLog("launcher asked for a login retry");
    }
}

// ---------------------------------------------------------------------------
// Pipe server thread
// ---------------------------------------------------------------------------
// Overlapped pipe: one outstanding read plus queued writes, driven from this
// thread only. Waits on {read complete, send queued} with a short timeout so
// shutdown is noticed promptly.
static void PipeThread()
{
    HANDLE readEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE writeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE connectEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    while (gRunning.load() && !ShutdownGuard::IsShuttingDown())
    {
        ResolvePipeName();
        HANDLE pipe = CreateNamedPipeW(
            gPipeName.c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
            1, 8192, 8192, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE)
        {
            Sleep(1000);
            continue;
        }

        // Overlapped connect - poll so Stop()/shutdown can end the wait.
        OVERLAPPED cov{};
        cov.hEvent = connectEvent;
        ResetEvent(connectEvent);
        bool connected = ConnectNamedPipe(pipe, &cov) != 0;
        if (!connected)
        {
            const DWORD err = GetLastError();
            if (err == ERROR_PIPE_CONNECTED) connected = true;
            else if (err == ERROR_IO_PENDING)
            {
                while (gRunning.load() && !ShutdownGuard::IsShuttingDown())
                    if (WaitForSingleObject(connectEvent, 250) == WAIT_OBJECT_0)
                    {
                        DWORD ignored = 0;
                        connected = GetOverlappedResult(pipe, &cov, &ignored, FALSE) != 0;
                        break;
                    }
                if (!connected) CancelIoEx(pipe, &cov);
            }
        }
        if (!connected)
        {
            CloseHandle(pipe);
            Sleep(500);
            continue;
        }

        {
            std::lock_guard<std::mutex> lk(gWriteLock);
            gPipe = pipe;
            gOutQueue.clear();
        }
        gConnected = true;
        gSnapshotRequested = true;   // full snapshot (incl. audio devices) on the next game tick
        std::string pipeNarrow;
        for (wchar_t wc : gPipeName) pipeNarrow += (wc < 128) ? (char)wc : '?';
        BLog("launcher connected on " + pipeNarrow);

        std::string pending;          // inbound partial line
        char buf[2048];
        OVERLAPPED rov{};
        rov.hEvent = readEvent;
        bool readPending = false;
        bool alive = true;
        while (alive && gRunning.load() && !ShutdownGuard::IsShuttingDown())
        {
            // Keep exactly one read outstanding.
            // (On an overlapped handle the event is signalled on completion
            // even when ReadFile finishes inline, so one path handles both.)
            if (!readPending)
            {
                ResetEvent(readEvent);
                if (!ReadFile(pipe, buf, sizeof(buf), nullptr, &rov))
                {
                    const DWORD err = GetLastError();
                    if (err != ERROR_IO_PENDING && err != ERROR_MORE_DATA) { alive = false; break; }
                }
                readPending = true;
            }

            HANDLE waits[2] = { readEvent, gSendEvent };
            const DWORD w = WaitForMultipleObjects(2, waits, FALSE, 250);

            if (w == WAIT_OBJECT_0)
            {
                DWORD n = 0;
                const BOOL ok = GetOverlappedResult(pipe, &rov, &n, FALSE);
                readPending = false;
                if (!ok && GetLastError() != ERROR_MORE_DATA) { alive = false; break; } // broken pipe = launcher closed
                pending.append(buf, n);
                size_t nl;
                while ((nl = pending.find('\n')) != string::npos)
                {
                    string line = pending.substr(0, nl);
                    pending.erase(0, nl + 1);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    HandleLine(line);
                }
            }

            // Drain queued outbound lines (also on timeout, in case an event
            // was coalesced).
            std::string out;
            {
                std::lock_guard<std::mutex> lk(gWriteLock);
                out.swap(gOutQueue);
            }
            if (!out.empty())
            {
                OVERLAPPED wov{};
                wov.hEvent = writeEvent;
                ResetEvent(writeEvent);
                DWORD written = 0;
                if (!WriteFile(pipe, out.data(), (DWORD)out.size(), &written, &wov))
                {
                    if (GetLastError() != ERROR_IO_PENDING) { alive = false; break; }
                    // Bounded wait - a launcher that stops reading can't
                    // stall this thread forever either.
                    if (WaitForSingleObject(writeEvent, 2000) != WAIT_OBJECT_0)
                    {
                        CancelIoEx(pipe, &wov);
                        alive = false;
                        break;
                    }
                    if (!GetOverlappedResult(pipe, &wov, &written, FALSE)) { alive = false; break; }
                }
            }
        }

        gConnected = false;
        CancelIoEx(pipe, nullptr);
        {
            std::lock_guard<std::mutex> lk(gWriteLock);
            gPipe = INVALID_HANDLE_VALUE;
            gOutQueue.clear();
        }
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
        BLog("launcher disconnected");
    }
    CloseHandle(readEvent);
    CloseHandle(writeEvent);
    CloseHandle(connectEvent);
}

// ---------------------------------------------------------------------------
// Linux (Proton / Wine): loopback TCP instead of the pipe
// ---------------------------------------------------------------------------
// Under Wine the named pipe exists only inside Wine, so the native Linux launcher can't open it.
// Wine's sockets are real Linux sockets, so the same line protocol is served on 127.0.0.1:47817
// (BridgeClient.WineBridgePort in the launcher). Only under Wine - on Windows nothing changes.
#pragma comment(lib, "ws2_32.lib")
static const unsigned short kWineBridgePort = 47817;
static std::atomic<SOCKET> gListenSock{ INVALID_SOCKET };
static std::atomic<SOCKET> gClientSock{ INVALID_SOCKET };

static bool RunningUnderWine()
{
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    return ntdll && GetProcAddress(ntdll, "wine_get_version") != nullptr;
}

static void WineTcpThread()
{
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { BLog("wine bridge: WSAStartup failed"); return; }
    while (gRunning.load() && !ShutdownGuard::IsShuttingDown())
    {
        SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (ls == INVALID_SOCKET) { Sleep(1000); continue; }
        BOOL reuse = TRUE;
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(gWinePort);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);   // this PC only
        if (bind(ls, (sockaddr*)&addr, sizeof(addr)) != 0 || listen(ls, 1) != 0)
        {
            static int s_Logged = 0;
            if (s_Logged++ < 3) BLog("wine bridge: port " + std::to_string(gWinePort) + " busy - retrying");
            closesocket(ls);
            Sleep(2000);
            continue;
        }
        gListenSock = ls;

        // Wait for the launcher; a short select timeout so shutdown is noticed.
        SOCKET cs = INVALID_SOCKET;
        while (gRunning.load() && !ShutdownGuard::IsShuttingDown())
        {
            fd_set rs; FD_ZERO(&rs); FD_SET(ls, &rs);
            timeval tv{ 0, 250000 };
            if (select(0, &rs, nullptr, nullptr, &tv) > 0) { cs = accept(ls, nullptr, nullptr); break; }
        }
        if (gListenSock.exchange(INVALID_SOCKET) == ls) closesocket(ls);   // Stop() may have closed it
        if (cs == INVALID_SOCKET) continue;

        DWORD sendTimeout = 2000;   // a launcher that stops reading can't stall this thread
        setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, (const char*)&sendTimeout, sizeof(sendTimeout));
        BOOL noDelay = TRUE;
        setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, (const char*)&noDelay, sizeof(noDelay));
        {
            std::lock_guard<std::mutex> lk(gWriteLock);
            gOutQueue.clear();
        }
        gClientSock = cs;
        gConnected = true;
        gSnapshotRequested = true;
        BLog("launcher connected on 127.0.0.1:" + std::to_string(gWinePort) + " (Wine)");

        std::string pending;
        char buf[2048];
        bool alive = true;
        while (alive && gRunning.load() && !ShutdownGuard::IsShuttingDown())
        {
            fd_set rs; FD_ZERO(&rs); FD_SET(cs, &rs);
            timeval tv{ 0, 50000 };
            const int r = select(0, &rs, nullptr, nullptr, &tv);
            if (r == SOCKET_ERROR) break;
            if (r > 0)
            {
                const int n = recv(cs, buf, sizeof(buf), 0);
                if (n <= 0) break;   // launcher closed
                pending.append(buf, n);
                size_t nl;
                while ((nl = pending.find('\n')) != string::npos)
                {
                    string line = pending.substr(0, nl);
                    pending.erase(0, nl + 1);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    HandleLine(line);
                }
            }
            std::string out;
            {
                std::lock_guard<std::mutex> lk(gWriteLock);
                out.swap(gOutQueue);
            }
            for (size_t at = 0; at < out.size() && alive; )
            {
                const int sent = send(cs, out.data() + at, (int)(out.size() - at), 0);
                if (sent <= 0) alive = false;
                else at += (size_t)sent;
            }
        }

        gConnected = false;
        {
            std::lock_guard<std::mutex> lk(gWriteLock);
            gOutQueue.clear();
        }
        if (gClientSock.exchange(INVALID_SOCKET) == cs) closesocket(cs);   // Stop() may have closed it
        BLog("launcher disconnected (Wine)");
    }
    WSACleanup();
}

// ---------------------------------------------------------------------------
// Audio devices plugged in / out while the game runs (owner 2026-11-26: a new mic only showed in the launcher after a
// restart). Windows tells us (IMMNotificationClient - no polling, nothing on the game thread); one background thread
// waits for the burst of events to settle (~700 ms), lists the devices and sends the launcher the whole list as ONE
// queued write (so it can't interleave). Under Wine the registration may fail - then nothing changes.
// ---------------------------------------------------------------------------
static HANDLE gDevEvent = nullptr;
class DeviceWatch final : public IMMNotificationClient
{
    LONG mRef = 1;
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&mRef); }
    ULONG STDMETHODCALLTYPE Release() override { const LONG r = InterlockedDecrement(&mRef); if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) { *out = this; AddRef(); return S_OK; }
        *out = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { if (gDevEvent) SetEvent(gDevEvent); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { if (gDevEvent) SetEvent(gDevEvent); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { if (gDevEvent) SetEvent(gDevEvent); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow, ERole, LPCWSTR) override { if (gDevEvent) SetEvent(gDevEvent); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }   // fires constantly - ignored
};
static void DeviceWatchThread()
{
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return;
    IMMDeviceEnumerator* en = nullptr;
    DeviceWatch* watch = new DeviceWatch();
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en)) || !en ||
        FAILED(en->RegisterEndpointNotificationCallback(watch)))
    {
        BLog("audio device watch not available - device list refreshes when the launcher reconnects");
        if (en) en->Release();
        watch->Release();
        CoUninitialize();
        return;
    }
    BLog("audio device watch on - plugged-in mics/speakers reach the launcher without a restart");
    while (gRunning.load() && !ShutdownGuard::IsShuttingDown())
    {
        if (WaitForSingleObject(gDevEvent, 1000) != WAIT_OBJECT_0) continue;
        while (WaitForSingleObject(gDevEvent, 700) == WAIT_OBJECT_0) {}   // let the burst settle
        if (!gConnected.load()) continue;
        const std::string curMic = VoiceDevices::GetPreferredMicDevice();
        const std::string curSpk = VoiceDevices::GetPreferredSpeakerDevice();
        std::string block;
        for (const std::string& n : VoiceDevices::ListMicNames())
            block += "AUDIODEV|mic|" + WireSafe(n) + "|" + (n == curMic ? "1" : "0") + "\n";
        for (const std::string& n : VoiceDevices::ListSpeakerNames())
            block += "AUDIODEV|spk|" + WireSafe(n) + "|" + (n == curSpk ? "1" : "0") + "\n";
        block += "AUDIODEV_END";
        Bridge::Send(block);
        BLog("audio devices changed - sent the launcher the new list");
    }
    en->UnregisterEndpointNotificationCallback(watch);
    en->Release();
    watch->Release();
    CoUninitialize();
}

void Bridge::Start()
{
    if (gRunning.exchange(true)) return;
    if (!gDevEvent) gDevEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::thread(DeviceWatchThread).detach();
    if (!gSendEvent) gSendEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const bool wine = RunningUnderWine();
    if (wine) ResolveWinePort();
    if (wine) BLog("running under Wine - bridge on 127.0.0.1:" + std::to_string(gWinePort));
    gThread = wine ? std::thread(WineTcpThread) : std::thread(PipeThread);
    gThread.detach();
}

void Bridge::Stop()
{
    gRunning = false;
    // Unblock ConnectNamedPipe/ReadFile so the thread exits promptly.
    HANDLE p = gPipe;
    if (p != INVALID_HANDLE_VALUE) CancelIoEx(p, nullptr);
    // Wine: closing the sockets ends a pending select/recv.
    SOCKET s = gClientSock.exchange(INVALID_SOCKET);
    if (s != INVALID_SOCKET) closesocket(s);
    s = gListenSock.exchange(INVALID_SOCKET);
    if (s != INVALID_SOCKET) closesocket(s);
}
