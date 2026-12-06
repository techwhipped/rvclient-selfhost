// RVTextChat - standalone Material Design 3 text chat for rVclient.
//
// Runs as its own app alongside the game instead of as an in-game overlay (the
// overlay path is what broke). Talks to the injected Client.dll over a named
// pipe: the DLL owns the ODIN room and player positions, this app owns the UI.
//
// Channels mirror the DLL:
//   GLOBAL - one worldwide room, everyone on every server
//   NEARBY - proximity-filtered, scoped to your game server (IP:port)
//   PARTY  - party members only
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <windowsx.h>
#include <objidl.h>
#include <gdiplus.h>
#include <string>
#include <vector>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <atomic>
#include <chrono>
#include <fstream>
#include <algorithm>
#include "Material.h"

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "shell32.lib")

using namespace Gdiplus;
using md::S;
namespace shape = md::shape;
namespace type  = md::type;

// ---------------------------------------------------------------------------
// Model
// ---------------------------------------------------------------------------
enum Channel { CH_GLOBAL = 0, CH_NEARBY = 1, CH_PARTY = 2, CH_COUNT = 3 };

struct Msg
{
    Channel      ch = CH_GLOBAL;
    std::wstring name;
    std::wstring text;
    std::wstring time;
    DWORD        color = 0xFFB794FF;
    bool         self = false;
    bool         system = false;
};

struct NearbyPlayer
{
    std::wstring name;
    bool     present = true;      // currently in range
    bool     muted   = false;
    ULONGLONG lastSeen = 0;       // tick when last in range
};

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
static HWND       g_hwnd = nullptr;
static ULONG_PTR  g_gdip = 0;
static int        g_tab = CH_GLOBAL;
static bool       g_settingsOpen = false;
static std::wstring g_input;
static float      g_anim = 0.f;
static int        g_hover = 0;
static int        g_pressed = 0;
static md::Ripple g_ripple;
static bool       g_connected = false;
static std::wstring g_serverKey;   // "ip:port" of the game server, or empty

static std::mutex g_lock;
static std::deque<Msg> g_msgs;

// Nearby roster. Keyed by lowercase name so a player who leaves and re-enters
// the same area updates their existing row instead of adding a duplicate.
static std::map<std::wstring, NearbyPlayer> g_nearby;

// Mutes persist across client AND server restarts - written to disk on change.
static std::map<std::wstring, bool> g_mutes;
static wchar_t g_cfgPath[MAX_PATH] = { 0 };

// Settings toggles (mirrors the mockup)
static bool g_optGlobal = true, g_optNearby = true, g_optParty = true;
static bool g_optTimestamps = true, g_optSound = false, g_optAutoScroll = true;
static bool g_optProfanity = true, g_optSpam = true;

static std::wstring LowerOf(const std::wstring& s)
{
    std::wstring o = s;
    std::transform(o.begin(), o.end(), o.begin(), ::towlower);
    return o;
}

static ULONGLONG NowMs() { return GetTickCount64(); }

static std::wstring NowClock()
{
    SYSTEMTIME st; GetLocalTime(&st);
    int h = st.wHour % 12; if (!h) h = 12;
    wchar_t b[32];
    swprintf_s(b, L"%d:%02d %s", h, st.wMinute, st.wHour < 12 ? L"AM" : L"PM");
    return b;
}

// ---------------------------------------------------------------------------
// Persistence - mutes survive client restarts AND server reboots, because they
// live in a file next to the exe rather than in any session state.
// ---------------------------------------------------------------------------
static void ConfigPath()
{
    GetModuleFileNameW(nullptr, g_cfgPath, MAX_PATH);
    std::wstring p(g_cfgPath);
    size_t s = p.find_last_of(L"\\/");
    p = (s == std::wstring::npos ? std::wstring() : p.substr(0, s + 1)) + L"RVTextChat.cfg";
    wcsncpy_s(g_cfgPath, MAX_PATH, p.c_str(), _TRUNCATE);
}

static void SaveConfig()
{
    std::wofstream f(g_cfgPath, std::ios::trunc);
    if (!f.is_open()) return;
    f << L"# rVclient Text Chat settings. Mutes persist across restarts.\n";
    f << L"timestamps=" << (g_optTimestamps ? 1 : 0) << L"\n";
    f << L"sound="      << (g_optSound ? 1 : 0) << L"\n";
    f << L"autoscroll=" << (g_optAutoScroll ? 1 : 0) << L"\n";
    f << L"profanity="  << (g_optProfanity ? 1 : 0) << L"\n";
    f << L"spam="       << (g_optSpam ? 1 : 0) << L"\n";
    std::lock_guard<std::mutex> lk(g_lock);
    for (auto& kv : g_mutes)
        if (kv.second) f << L"mute=" << kv.first << L"\n";
}

static void LoadConfig()
{
    std::wifstream f(g_cfgPath);
    if (!f.is_open()) return;
    std::wstring line;
    while (std::getline(f, line))
    {
        if (line.empty() || line[0] == L'#') continue;
        size_t eq = line.find(L'=');
        if (eq == std::wstring::npos) continue;
        std::wstring k = line.substr(0, eq), v = line.substr(eq + 1);
        while (!v.empty() && (v.back() == L'\r' || v.back() == L'\n')) v.pop_back();
        const bool on = (v == L"1");
        if      (k == L"timestamps") g_optTimestamps = on;
        else if (k == L"sound")      g_optSound = on;
        else if (k == L"autoscroll") g_optAutoScroll = on;
        else if (k == L"profanity")  g_optProfanity = on;
        else if (k == L"spam")       g_optSpam = on;
        else if (k == L"mute" && !v.empty()) g_mutes[v] = true;
    }
}

static bool IsMuted(const std::wstring& name)
{
    auto it = g_mutes.find(LowerOf(name));
    return it != g_mutes.end() && it->second;
}

static void ToggleMute(const std::wstring& name)
{
    const std::wstring key = LowerOf(name);
    { std::lock_guard<std::mutex> lk(g_lock);
      g_mutes[key] = !(g_mutes.count(key) && g_mutes[key]);
      auto it = g_nearby.find(key);
      if (it != g_nearby.end()) it->second.muted = g_mutes[key]; }
    SaveConfig();
}

// ---------------------------------------------------------------------------
// Nearby roster
//
// Keyed by lowercase name, so a player who walks out of range and comes back
// updates the SAME row (present=true, lastSeen refreshed) instead of creating a
// second entry. Rows persist after someone leaves - that is the "recent nearby
// players" list - and are only dropped once they have been gone a long while.
// ---------------------------------------------------------------------------
static const ULONGLONG kRecentKeepMs = 15 * 60 * 1000;   // remember for 15 min

static void NearbySeen(const std::wstring& name, bool inRange)
{
    if (name.empty()) return;
    const std::wstring key = LowerOf(name);
    std::lock_guard<std::mutex> lk(g_lock);
    auto it = g_nearby.find(key);
    if (it == g_nearby.end())
    {
        NearbyPlayer p;
        p.name = name;
        p.present = inRange;
        p.muted = IsMuted(name);
        p.lastSeen = NowMs();
        g_nearby.emplace(key, p);
        return;
    }
    // Existing row: refresh in place. This is what prevents the duplicate when
    // the same player re-enters the area.
    it->second.name = name;
    it->second.present = inRange;
    if (inRange) it->second.lastSeen = NowMs();
}

static void PruneNearby()
{
    const ULONGLONG now = NowMs();
    std::lock_guard<std::mutex> lk(g_lock);
    for (auto it = g_nearby.begin(); it != g_nearby.end(); )
    {
        const bool stale = !it->second.present && (now - it->second.lastSeen) > kRecentKeepMs;
        // Never prune a muted player - their mute must outlive the session.
        if (stale && !it->second.muted) it = g_nearby.erase(it);
        else ++it;
    }
}

static void PushMsg(const Msg& m)
{
    if (!m.self && !m.system && IsMuted(m.name)) return;   // muted -> never shown
    std::lock_guard<std::mutex> lk(g_lock);
    g_msgs.push_back(m);
    while (g_msgs.size() > 400) g_msgs.pop_front();
}

static void SysMsg(const std::wstring& text)
{
    Msg m; m.system = true; m.ch = (Channel)g_tab;
    m.text = text; m.time = NowClock();
    PushMsg(m);
}

// ---------------------------------------------------------------------------
// Bridge to the injected Client.dll.
//
// The DLL owns the ODIN room and the player positions; this app owns the UI.
// Line protocol over a named pipe, one message per line:
//   IN   MSG|<channel>|<name>|<text>
//        NEAR|<name>|<0|1 in-range>
//        SRV|<ip:port>            (empty payload = disconnected)
//   OUT  SEND|<channel>|<text>
//        MUTE|<name>|<0|1>
// If the pipe is not there the app still runs - it just shows Disconnected,
// so the UI can be worked on with the game closed.
// ---------------------------------------------------------------------------
static const wchar_t* kPipeName = L"\\\\.\\pipe\\rvclient-bridge";
static HANDLE g_pipe = INVALID_HANDLE_VALUE;
static std::atomic<bool> g_running{ true };

static std::vector<std::wstring> SplitPipe(const std::wstring& s)
{
    std::vector<std::wstring> out;
    size_t start = 0;
    for (;;)
    {
        size_t p = s.find(L'|', start);
        if (p == std::wstring::npos) { out.push_back(s.substr(start)); break; }
        out.push_back(s.substr(start, p - start));
        start = p + 1;
    }
    return out;
}

static void HandleLine(const std::wstring& line)
{
    auto f = SplitPipe(line);
    if (f.empty()) return;

    if (f[0] == L"MSG" && f.size() >= 4)
    {
        Msg m;
        int c = _wtoi(f[1].c_str());
        m.ch = (Channel)((c >= 0 && c < CH_COUNT) ? c : CH_GLOBAL);
        m.name = f[2];
        m.text = f[3];
        for (size_t i = 4; i < f.size(); ++i) m.text += L"|" + f[i];   // text may contain |
        m.time = NowClock();
        // Stable per-name color so the same player is always the same hue.
        static const DWORD palette[] = { 0xFF82B1FF, 0xFFF48FB1, 0xFFFFD54F,
                                         0xFF80CBC4, 0xFFB794FF, 0xFFFF8A65 };
        unsigned h = 0; for (wchar_t ch : m.name) h = h * 31u + (unsigned)ch;
        m.color = palette[h % (sizeof(palette) / sizeof(palette[0]))];
        PushMsg(m);
        if (m.ch == CH_NEARBY) NearbySeen(m.name, true);
    }
    else if (f[0] == L"NEAR" && f.size() >= 3)
    {
        NearbySeen(f[1], f[2] == L"1");
    }
    else if (f[0] == L"SRV")
    {
        g_serverKey = (f.size() >= 2) ? f[1] : std::wstring();
    }
}

static void SendLine(const std::wstring& line)
{
    if (g_pipe == INVALID_HANDLE_VALUE) return;
    std::string utf8;
    int n = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return;
    utf8.resize(n - 1);
    WideCharToMultiByte(CP_UTF8, 0, line.c_str(), -1, utf8.data(), n, nullptr, nullptr);
    utf8 += "\n";
    DWORD written = 0;
    WriteFile(g_pipe, utf8.data(), (DWORD)utf8.size(), &written, nullptr);
}

static void PipeThread()
{
    std::string acc;
    while (g_running.load())
    {
        if (g_pipe == INVALID_HANDLE_VALUE)
        {
            g_pipe = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                 OPEN_EXISTING, 0, nullptr);
            if (g_pipe == INVALID_HANDLE_VALUE)
            {
                if (g_connected) { g_connected = false; SysMsg(L"Disconnected from rVclient."); }
                std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                continue;
            }
            DWORD mode = PIPE_READMODE_BYTE;
            SetNamedPipeHandleState(g_pipe, &mode, nullptr, nullptr);
            g_connected = true;
            SysMsg(L"Connected to rVclient.");
        }

        char buf[2048];
        DWORD read = 0;
        if (!ReadFile(g_pipe, buf, sizeof(buf), &read, nullptr) || read == 0)
        {
            CloseHandle(g_pipe);
            g_pipe = INVALID_HANDLE_VALUE;
            continue;
        }
        acc.append(buf, read);
        for (;;)
        {
            size_t nl = acc.find('\n');
            if (nl == std::string::npos) break;
            std::string one = acc.substr(0, nl);
            acc.erase(0, nl + 1);
            if (!one.empty() && one.back() == '\r') one.pop_back();
            int wn = MultiByteToWideChar(CP_UTF8, 0, one.c_str(), -1, nullptr, 0);
            if (wn > 0)
            {
                std::wstring w(wn - 1, 0);
                MultiByteToWideChar(CP_UTF8, 0, one.c_str(), -1, w.data(), wn);
                HandleLine(w);
            }
        }
        if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
    }
}

static void SendCurrentInput()
{
    if (g_input.empty()) return;
    Msg m;
    m.ch = (Channel)g_tab;
    m.name = L"You";
    m.text = g_input;
    m.time = NowClock();
    m.self = true;
    m.color = 0xFF82B1FF;
    PushMsg(m);
    SendLine(L"SEND|" + std::to_wstring((int)g_tab) + L"|" + g_input);
    g_input.clear();
}

// ---------------------------------------------------------------------------
// Hit testing
// ---------------------------------------------------------------------------
enum {
    ID_NONE = 0,
    ID_MIN = 1, ID_CLOSE, ID_SETTINGS, ID_SEND, ID_INPUT,
    ID_TAB_FIRST = 10,        // +3
    ID_OPT_FIRST = 20,        // +8 settings toggles
    ID_MUTE_FIRST = 40,       // +N nearby rows
};

struct HitBox { RectF r; int id; };
static std::vector<HitBox> g_hits;
static void Hit(const RectF& r, int id) { if (id) g_hits.push_back({ r, id }); }
static bool Hovered(int id) { return g_hover == id; }
static md::StateLayer StateOf(int id)
{
    if (g_pressed == id) return md::StateLayer::Pressed;
    if (g_hover == id)   return md::StateLayer::Hover;
    return md::StateLayer::None;
}

// ---------------------------------------------------------------------------
// Icons - simple stroked glyphs on a 24dp grid
// ---------------------------------------------------------------------------
static void IcoGlobe(Graphics& g, PointF c, float s, const Color& col)
{
    Pen p(col, 1.8f);
    g.DrawEllipse(&p, c.X - s, c.Y - s, s * 2, s * 2);
    g.DrawLine(&p, c.X - s, c.Y, c.X + s, c.Y);
    GraphicsPath a; a.AddArc(c.X - s * 0.5f, c.Y - s, s, s * 2, 90, 180); g.DrawPath(&p, &a);
    GraphicsPath b; b.AddArc(c.X - s * 0.5f, c.Y - s, s, s * 2, 270, 180); g.DrawPath(&p, &b);
}
static void IcoPin(Graphics& g, PointF c, float s, const Color& col)
{
    Pen p(col, 1.8f); p.SetLineJoin(LineJoinRound);
    GraphicsPath t;
    t.AddArc(c.X - s * 0.8f, c.Y - s, s * 1.6f, s * 1.6f, 160, 220);
    t.AddLine(c.X, c.Y + s, c.X, c.Y + s);
    t.CloseFigure();
    g.DrawPath(&p, &t);
    SolidBrush b(col);
    g.FillEllipse(&b, c.X - s * 0.25f, c.Y - s * 0.35f, s * 0.5f, s * 0.5f);
}
static void IcoPeople(Graphics& g, PointF c, float s, const Color& col)
{
    Pen p(col, 1.8f);
    g.DrawEllipse(&p, c.X - s * 0.85f, c.Y - s * 0.7f, s * 0.7f, s * 0.7f);
    g.DrawEllipse(&p, c.X + s * 0.15f, c.Y - s * 0.7f, s * 0.7f, s * 0.7f);
    GraphicsPath a; a.AddArc(c.X - s * 1.1f, c.Y + s * 0.05f, s * 1.2f, s * 0.9f, 180, 180); g.DrawPath(&p, &a);
    GraphicsPath b; b.AddArc(c.X - s * 0.1f, c.Y + s * 0.05f, s * 1.2f, s * 0.9f, 180, 180); g.DrawPath(&p, &b);
}
static void IcoGear(Graphics& g, PointF c, float s, const Color& col)
{
    Pen p(col, 1.8f);
    g.DrawEllipse(&p, c.X - s * 0.35f, c.Y - s * 0.35f, s * 0.7f, s * 0.7f);
    for (int i = 0; i < 8; ++i) {
        float a = i * 45.f * 3.14159f / 180.f;
        g.DrawLine(&p, c.X + cosf(a) * s * 0.5f, c.Y + sinf(a) * s * 0.5f,
                        c.X + cosf(a) * s * 0.95f, c.Y + sinf(a) * s * 0.95f);
    }
}
static void IcoChat(Graphics& g, PointF c, float s, const Color& col)
{
    Pen p(col, 1.8f); p.SetLineJoin(LineJoinRound);
    auto r = md::RoundRect(RectF(c.X - s, c.Y - s * 0.75f, s * 2, s * 1.4f), s * 0.45f);
    g.DrawPath(&p, r.get());
    SolidBrush b(col);
    for (int i = -1; i <= 1; ++i)
        g.FillEllipse(&b, c.X + i * s * 0.42f - s * 0.11f, c.Y - s * 0.16f, s * 0.22f, s * 0.22f);
}
static void IcoSend(Graphics& g, PointF c, float s, const Color& col)
{
    SolidBrush b(col);
    GraphicsPath t;
    t.AddLine(c.X - s, c.Y - s * 0.8f, c.X + s, c.Y);
    t.AddLine(c.X + s, c.Y, c.X - s, c.Y + s * 0.8f);
    t.AddLine(c.X - s, c.Y + s * 0.8f, c.X - s * 0.55f, c.Y);
    t.CloseFigure();
    g.FillPath(&b, &t);
}

// ---------------------------------------------------------------------------
// M3 components
// ---------------------------------------------------------------------------

// M3 Switch: 52x32 track, 24dp thumb when on, 16dp when off.
static void MdSwitch(Graphics& g, const RectF& area, bool on, int id)
{
    const float tw = 52, th = 32;
    RectF track(area.GetRight() - tw, area.Y + (area.Height - th) / 2, tw, th);
    const Color trackCol = on ? S().primary : S().surfaceVariant;
    md::FillRound(g, track, shape::full, trackCol);
    if (!on) md::StrokeRound(g, track, shape::full, S().outline, 2.f);

    const float td = on ? 24.f : 16.f;
    const float tx = on ? track.GetRight() - td - 4.f : track.X + 8.f;
    RectF thumb(tx, track.Y + (th - td) / 2, td, td);

    // State layer sits under the thumb as a 40dp circle.
    md::StateLayer st = StateOf(id);
    if (st != md::StateLayer::None)
    {
        const float sd = 40.f;
        RectF halo(thumb.X + td / 2 - sd / 2, thumb.Y + td / 2 - sd / 2, sd, sd);
        SolidBrush b(md::WithAlpha(on ? S().primary : S().onSurface, md::StateAlpha(st)));
        g.FillEllipse(&b, halo);
    }
    SolidBrush tb(on ? S().onPrimary : S().outline);
    g.FillEllipse(&tb, thumb);
    Hit(track, id);
}

// M3 segmented button (the Global / Nearby / Party row).
static void MdSegment(Graphics& g, const RectF& r, const wchar_t* label,
                      int iconKind, bool selected, int id)
{
    const Color bg = selected ? S().secondaryContainer : md::SurfaceAt(0);
    md::FillRound(g, r, shape::full, bg);
    md::ApplyStateLayer(g, r, shape::full, selected ? S().onSecondaryContainer : S().onSurface, StateOf(id));
    const Color fg = selected ? S().onSecondaryContainer : S().onSurfaceVariant;
    PointF ic(r.X + 22, r.Y + r.Height / 2);
    if (iconKind == 0) IcoGlobe(g, ic, 8.f, fg);
    else if (iconKind == 1) IcoPin(g, ic, 8.f, fg);
    else IcoPeople(g, ic, 8.f, fg);
    md::Text(g, label, RectF(r.X + 38, r.Y, r.Width - 46, r.Height), type::labelL, fg);
    Hit(r, id);
}

// M3 icon button: 40dp target, circular state layer.
static void MdIconButton(Graphics& g, const RectF& r, int kind, int id, const Color& tint)
{
    md::StateLayer st = StateOf(id);
    if (st != md::StateLayer::None)
    {
        SolidBrush b(md::WithAlpha(tint, md::StateAlpha(st)));
        g.FillEllipse(&b, r);
    }
    PointF c(r.X + r.Width / 2, r.Y + r.Height / 2);
    if (kind == 0) IcoGear(g, c, 9.f, tint);
    else if (kind == 1)
    {
        Pen p(tint, 1.8f);
        g.DrawLine(&p, c.X - 6, c.Y, c.X + 6, c.Y);          // minimize
    }
    else
    {
        Pen p(tint, 1.8f);
        g.DrawLine(&p, c.X - 6, c.Y - 6, c.X + 6, c.Y + 6);  // close
        g.DrawLine(&p, c.X + 6, c.Y - 6, c.X - 6, c.Y + 6);
    }
    Hit(r, id);
}

// ---------------------------------------------------------------------------
// Screens
// ---------------------------------------------------------------------------
static void DrawSettingsSheet(Graphics& g, const RectF& rc);
static void DrawNearbyPanel(Graphics& g, const RectF& rc);

static void DrawChat(Graphics& g, const RectF& rc)
{
    // ---- Top app bar (M3 small, 64dp) ------------------------------------
    RectF bar(rc.X, rc.Y, rc.Width, 64);
    md::FillRound(g, bar, 0, md::SurfaceAt(2));
    PointF li(bar.X + 28, bar.Y + 32);
    IcoChat(g, li, 10.f, S().primary);
    md::Text(g, L"Text Chat", RectF(bar.X + 48, bar.Y, 240, 64), type::titleL, S().onSurface);

    RectF closeR(bar.GetRight() - 52, bar.Y + 12, 40, 40);
    MdIconButton(g, closeR, 2, ID_CLOSE, S().onSurfaceVariant);
    RectF minR(closeR.X - 44, bar.Y + 12, 40, 40);
    MdIconButton(g, minR, 1, ID_MIN, S().onSurfaceVariant);
    RectF setR(minR.X - 44, bar.Y + 12, 40, 40);
    MdIconButton(g, setR, 0, ID_SETTINGS, g_settingsOpen ? S().primary : S().onSurfaceVariant);

    // connection status dot
    SolidBrush sd(g_connected ? S().success : S().error);
    g.FillEllipse(&sd, setR.X - 26, bar.Y + 29, 8.f, 8.f);

    // ---- Segmented tabs ---------------------------------------------------
    const float segY = bar.GetBottom() + 12;
    const float segW = 128, segH = 40, gap = 8;
    const wchar_t* names[3] = { L"Global", L"Nearby", L"Party" };
    for (int i = 0; i < 3; ++i)
    {
        RectF s(rc.X + 16 + i * (segW + gap), segY, segW, segH);
        MdSegment(g, s, names[i], i, g_tab == i, ID_TAB_FIRST + i);
    }

    // ---- Message list -----------------------------------------------------
    const float listTop = segY + segH + 12;
    const float inputH = 76;   // 12 gap + 48 field + 16 bottom margin
    RectF list(rc.X + 12, listTop, rc.Width - 24, rc.GetBottom() - listTop - inputH);
    md::FillRound(g, list, shape::md, md::SurfaceAt(1));

    std::vector<Msg> shown;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        for (auto& m : g_msgs)
            if (m.system || m.ch == (Channel)g_tab) shown.push_back(m);
    }

    if (shown.empty())
    {
        PointF c(list.X + list.Width / 2, list.Y + list.Height / 2 - 18);
        IcoChat(g, c, 22.f, md::WithAlpha(S().onSurfaceVariant, 90));
        md::Text(g, L"No messages yet.", RectF(list.X, c.Y + 26, list.Width, 24),
                 type::bodyM, S().onSurfaceVariant, md::Align::Center);
        md::Text(g, L"Be the first to say hi!", RectF(list.X, c.Y + 48, list.Width, 24),
                 type::bodyS, md::WithAlpha(S().onSurfaceVariant, 160), md::Align::Center);
    }
    else
    {
        const float rowH = 30;
        int maxRows = (int)((list.Height - 16) / rowH);
        int first = (int)shown.size() > maxRows ? (int)shown.size() - maxRows : 0;
        float y = list.Y + 10;
        for (int i = first; i < (int)shown.size(); ++i)
        {
            const Msg& m = shown[i];
            RectF row(list.X + 14, y, list.Width - 28, rowH);
            if (m.system)
            {
                md::Text(g, m.text.c_str(), row, type::bodyS,
                         md::WithAlpha(S().onSurfaceVariant, 170), md::Align::Center);
            }
            else
            {
                std::wstring nm = m.name + L":";
                const float nw = md::TextWidth(g, nm.c_str(), type::labelL);
                md::Text(g, nm.c_str(), row, type::labelL, Color(m.color));
                md::Text(g, m.text.c_str(),
                         RectF(row.X + nw + 8, row.Y, row.Width - nw - 80, rowH),
                         type::bodyM, S().onSurface);
                if (g_optTimestamps)
                    md::Text(g, m.time.c_str(), RectF(row.GetRight() - 68, row.Y, 68, rowH),
                             type::bodyS, md::WithAlpha(S().onSurfaceVariant, 150), md::Align::Right);
            }
            y += rowH;
        }
    }

    // ---- Input row (M3 filled text field + FAB-style send) ----------------
    RectF field(rc.X + 12, list.GetBottom() + 12, rc.Width - 24 - 60, 48);
    md::FillRound(g, field, shape::sm, md::SurfaceAt(3));
    md::ApplyStateLayer(g, field, shape::sm, S().onSurface, StateOf(ID_INPUT));
    // active indicator line at the bottom, M3 filled-field style
    md::FillRound(g, RectF(field.X, field.GetBottom() - 2, field.Width, 2), 0, S().primary);

    const bool empty = g_input.empty();
    std::wstring shownText = empty ? L"Type a message..." : g_input;
    // caret
    if (!empty && fmodf(g_anim, 1.0f) < 0.5f) shownText += L"|";
    md::Text(g, shownText.c_str(), RectF(field.X + 16, field.Y, field.Width - 90, field.Height),
             type::bodyL, empty ? md::WithAlpha(S().onSurfaceVariant, 160) : S().onSurface);
    Hit(field, ID_INPUT);

    // char counter, M3 supporting text
    wchar_t cc[32]; swprintf_s(cc, L"%d/200", (int)g_input.size());
    md::Text(g, cc, RectF(field.GetRight() - 76, field.Y, 64, field.Height),
             type::bodyS, md::WithAlpha(S().onSurfaceVariant, 150), md::Align::Right);

    RectF send(field.GetRight() + 12, field.Y + 2, 44, 44);
    md::Shadow(g, send, shape::md, empty ? 0 : 1);
    md::FillRound(g, send, shape::md, empty ? S().surfaceVariant : S().primaryContainer);
    md::ApplyStateLayer(g, send, shape::md, S().onPrimaryContainer, StateOf(ID_SEND));
    IcoSend(g, PointF(send.X + 22, send.Y + 22), 9.f,
            empty ? md::WithAlpha(S().onSurfaceVariant, 120) : S().onPrimaryContainer);
    Hit(send, ID_SEND);
    g_ripple.Draw(g, S().onPrimaryContainer);
}

// M3 list item with a trailing switch.
static void SettingRow(Graphics& g, const RectF& r, const wchar_t* title,
                       const wchar_t* sub, bool on, int id)
{
    md::ApplyStateLayer(g, r, shape::sm, S().onSurface, StateOf(id));
    md::Text(g, title, RectF(r.X + 16, r.Y + 8, r.Width - 90, 22), type::bodyL, S().onSurface);
    if (sub && *sub)
        md::Text(g, sub, RectF(r.X + 16, r.Y + 30, r.Width - 90, 18), type::bodyS, S().onSurfaceVariant);
    MdSwitch(g, RectF(r.X, r.Y, r.Width - 16, r.Height), on, id);
}

static void DrawSettingsSheet(Graphics& g, const RectF& rc)
{
    // Scrim over the chat behind it (M3 modal side sheet).
    SolidBrush scrim(md::Argb(140, 0, 0, 0));
    g.FillRectangle(&scrim, rc);

    const float w = 340;
    RectF sheet(rc.GetRight() - w, rc.Y, w, rc.Height);
    md::Shadow(g, sheet, shape::lg, 3);
    md::FillRound(g, sheet, shape::lg, md::SurfaceAt(2));

    RectF hdr(sheet.X, sheet.Y, sheet.Width, 64);
    IcoGear(g, PointF(hdr.X + 28, hdr.Y + 32), 9.f, S().primary);
    md::Text(g, L"Chat Settings", RectF(hdr.X + 48, hdr.Y, 200, 64), type::titleM, S().onSurface);
    RectF x(hdr.GetRight() - 52, hdr.Y + 12, 40, 40);
    MdIconButton(g, x, 2, ID_SETTINGS, S().onSurfaceVariant);

    float y = hdr.GetBottom() + 8;
    md::Text(g, L"CHAT CHANNELS", RectF(sheet.X + 16, y, 240, 24), type::labelM, S().primary);
    y += 28;
    SettingRow(g, RectF(sheet.X, y, sheet.Width, 56), L"Global Chat",  L"Everyone, any server", g_optGlobal, ID_OPT_FIRST + 0); y += 56;
    SettingRow(g, RectF(sheet.X, y, sheet.Width, 56), L"Nearby Chat",  L"Players near you",     g_optNearby, ID_OPT_FIRST + 1); y += 56;
    SettingRow(g, RectF(sheet.X, y, sheet.Width, 56), L"Party Chat",   L"Party members only",   g_optParty,  ID_OPT_FIRST + 2); y += 64;

    md::Text(g, L"PREFERENCES", RectF(sheet.X + 16, y, 240, 24), type::labelM, S().primary);
    y += 28;
    SettingRow(g, RectF(sheet.X, y, sheet.Width, 56), L"Show Timestamps", nullptr, g_optTimestamps, ID_OPT_FIRST + 3); y += 56;
    SettingRow(g, RectF(sheet.X, y, sheet.Width, 56), L"Message Sound",   nullptr, g_optSound,      ID_OPT_FIRST + 4); y += 56;
    SettingRow(g, RectF(sheet.X, y, sheet.Width, 56), L"Auto Scroll",     nullptr, g_optAutoScroll, ID_OPT_FIRST + 5); y += 64;

    md::Text(g, L"MESSAGE FILTER", RectF(sheet.X + 16, y, 240, 24), type::labelM, S().primary);
    y += 28;
    SettingRow(g, RectF(sheet.X, y, sheet.Width, 56), L"Profanity Filter", nullptr, g_optProfanity, ID_OPT_FIRST + 6); y += 56;
    SettingRow(g, RectF(sheet.X, y, sheet.Width, 56), L"Spam Filter",      nullptr, g_optSpam,      ID_OPT_FIRST + 7);
}

// Nearby panel: who is in range now, plus who was recently in range. One row per
// player (dedup by name), each with a persistent mute toggle.
static void DrawNearbyPanel(Graphics& g, const RectF& rc)
{
    md::FillRound(g, rc, shape::md, md::SurfaceAt(1));
    md::Text(g, L"NEARBY PLAYERS", RectF(rc.X + 16, rc.Y + 8, rc.Width - 32, 24),
             type::labelM, S().primary);

    std::vector<NearbyPlayer> rows;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        for (auto& kv : g_nearby) rows.push_back(kv.second);
    }
    // Present players first, then most-recently-seen.
    std::sort(rows.begin(), rows.end(), [](const NearbyPlayer& a, const NearbyPlayer& b) {
        if (a.present != b.present) return a.present;
        return a.lastSeen > b.lastSeen;
    });

    if (rows.empty())
    {
        md::Text(g, L"Nobody nearby yet.", RectF(rc.X, rc.Y + 48, rc.Width, 24),
                 type::bodyS, md::WithAlpha(S().onSurfaceVariant, 150), md::Align::Center);
        return;
    }

    float y = rc.Y + 36;
    int idx = 0;
    const ULONGLONG now = NowMs();
    for (auto& p : rows)
    {
        if (y + 52 > rc.GetBottom()) break;
        RectF row(rc.X + 8, y, rc.Width - 16, 48);
        const int id = ID_MUTE_FIRST + idx;
        md::ApplyStateLayer(g, row, shape::sm, S().onSurface, StateOf(id));

        // presence dot: green in range, dim if only recently seen
        SolidBrush dot(p.present ? S().success : md::WithAlpha(S().onSurfaceVariant, 110));
        g.FillEllipse(&dot, row.X + 12, row.Y + 20, 8.f, 8.f);

        const Color nameCol = p.muted ? md::WithAlpha(S().onSurfaceVariant, 130) : S().onSurface;
        md::Text(g, p.name.c_str(), RectF(row.X + 30, row.Y + 6, row.Width - 100, 22),
                 type::bodyL, nameCol);

        std::wstring sub;
        if (p.present) sub = L"In range";
        else
        {
            const ULONGLONG mins = (now - p.lastSeen) / 60000;
            sub = mins < 1 ? L"Just left" : (std::to_wstring(mins) + L"m ago");
        }
        if (p.muted) sub += L"  \u00b7  Muted";
        md::Text(g, sub.c_str(), RectF(row.X + 30, row.Y + 26, row.Width - 100, 18),
                 type::bodyS, md::WithAlpha(S().onSurfaceVariant, 160));

        // Mute chip (M3 filter chip)
        RectF chip(row.GetRight() - 74, row.Y + 10, 64, 28);
        const Color chipBg = p.muted ? S().errorContainer : md::SurfaceAt(3);
        md::FillRound(g, chip, shape::sm, chipBg);
        if (!p.muted) md::StrokeRound(g, chip, shape::sm, S().outlineVariant, 1.f);
        md::ApplyStateLayer(g, chip, shape::sm, S().onSurface, StateOf(id));
        md::Text(g, p.muted ? L"Unmute" : L"Mute", chip, type::labelM,
                 p.muted ? S().error : S().onSurfaceVariant, md::Align::Center);
        Hit(chip, id);

        y += 52;
        idx++;
    }
}

// ---------------------------------------------------------------------------
// Composition
// ---------------------------------------------------------------------------
static void DrawAll(Graphics& g, const RECT& wr)
{
    const float W = (float)wr.right, H = (float)wr.bottom;
    SolidBrush bg(md::SurfaceAt(0));
    g.FillRectangle(&bg, RectF(0, 0, W, H));

    // Chat on the left, nearby roster on the right when the window is wide.
    const bool wide = W >= 860;
    const float nearW = wide ? 300.f : 0.f;
    RectF chat(0, 0, W - nearW, H);
    DrawChat(g, chat);
    if (wide)
    {
        RectF near_(W - nearW + 4, 76, nearW - 16, H - 92);
        DrawNearbyPanel(g, near_);
    }
    if (g_settingsOpen) DrawSettingsSheet(g, RectF(0, 0, W, H));
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------
static int HitAt(int x, int y)
{
    for (auto it = g_hits.rbegin(); it != g_hits.rend(); ++it)
        if ((float)x >= it->r.X && (float)x < it->r.GetRight() &&
            (float)y >= it->r.Y && (float)y < it->r.GetBottom())
            return it->id;
    return 0;
}

static std::vector<std::wstring> NearbyNamesSorted()
{
    std::vector<NearbyPlayer> rows;
    { std::lock_guard<std::mutex> lk(g_lock);
      for (auto& kv : g_nearby) rows.push_back(kv.second); }
    std::sort(rows.begin(), rows.end(), [](const NearbyPlayer& a, const NearbyPlayer& b) {
        if (a.present != b.present) return a.present;
        return a.lastSeen > b.lastSeen;
    });
    std::vector<std::wstring> names;
    for (auto& r : rows) names.push_back(r.name);
    return names;
}

static void OnClick(HWND h, int mx, int my)
{
    const int id = HitAt(mx, my);
    if (id == ID_CLOSE)      { PostMessage(h, WM_CLOSE, 0, 0); return; }
    if (id == ID_MIN)        { ShowWindow(h, SW_MINIMIZE); return; }
    if (id == ID_SETTINGS)   { g_settingsOpen = !g_settingsOpen; }
    else if (id == ID_SEND)  { SendCurrentInput(); }
    else if (id >= ID_TAB_FIRST && id < ID_TAB_FIRST + 3) g_tab = id - ID_TAB_FIRST;
    else if (id >= ID_OPT_FIRST && id < ID_OPT_FIRST + 8)
    {
        bool* opts[8] = { &g_optGlobal, &g_optNearby, &g_optParty, &g_optTimestamps,
                          &g_optSound, &g_optAutoScroll, &g_optProfanity, &g_optSpam };
        bool* p = opts[id - ID_OPT_FIRST];
        *p = !*p;
        SaveConfig();
    }
    else if (id >= ID_MUTE_FIRST)
    {
        auto names = NearbyNamesSorted();
        const size_t i = (size_t)(id - ID_MUTE_FIRST);
        if (i < names.size())
        {
            ToggleMute(names[i]);
            SendLine(L"MUTE|" + names[i] + L"|" + (IsMuted(names[i]) ? L"1" : L"0"));
        }
    }
    // (window dragging is handled on WM_LBUTTONDOWN)
    InvalidateRect(h, nullptr, FALSE);
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m)
    {
    case WM_CREATE:
        g_hwnd = h;
        ConfigPath();
        LoadConfig();
        SetTimer(h, 1, 33, nullptr);
        return 0;

    case WM_ERASEBKGND: return 1;
    case WM_SIZE: InvalidateRect(h, nullptr, FALSE); return 0;

    case WM_MOUSEMOVE:
    {
        const int nh = HitAt(GET_X_LPARAM(l), GET_Y_LPARAM(l));
        if (nh != g_hover) { g_hover = nh; InvalidateRect(h, nullptr, FALSE); }
        SetCursor(LoadCursorW(nullptr, g_hover ? IDC_HAND : IDC_ARROW));
        return 0;
    }
    case WM_MOUSELEAVE: g_hover = 0; InvalidateRect(h, nullptr, FALSE); return 0;

    case WM_LBUTTONDOWN:
    {
        const int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l);
        g_pressed = HitAt(x, y);
        // Empty space on the 64dp top app bar drags the window. Must start on
        // BUTTONDOWN - starting a drag on BUTTONUP never actually moves anything.
        if (!g_pressed && y < 64)
        {
            ReleaseCapture();
            SendMessage(h, WM_NCLBUTTONDOWN, HTCAPTION, 0);
            return 0;
        }
        if (g_pressed)
        {
            for (auto& hb : g_hits)
                if (hb.id == g_pressed) { g_ripple.Start(PointF((float)x, (float)y), hb.r, shape::md); break; }
        }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONUP:
        g_pressed = 0;
        OnClick(h, GET_X_LPARAM(l), GET_Y_LPARAM(l));
        return 0;

    case WM_CHAR:
        if (w == VK_BACK) { if (!g_input.empty()) g_input.pop_back(); }
        else if (w == VK_RETURN) SendCurrentInput();
        else if (w == VK_ESCAPE) { if (g_settingsOpen) g_settingsOpen = false; else g_input.clear(); }
        else if (w >= 32 && g_input.size() < 200) g_input.push_back((wchar_t)w);
        InvalidateRect(h, nullptr, FALSE);
        return 0;

    case WM_KEYDOWN:
        if (w == VK_TAB) { g_tab = (g_tab + 1) % CH_COUNT; InvalidateRect(h, nullptr, FALSE); }
        return 0;

    case WM_TIMER:
    {
        g_anim += 0.033f;
        g_ripple.Tick(0.033f);
        static int prune = 0;
        if (++prune > 150) { prune = 0; PruneNearby(); }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }

    case WM_PAINT:
    {
        PAINTSTRUCT ps; HDC hdc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        Bitmap back(rc.right, rc.bottom, PixelFormat32bppPARGB);
        Graphics g(&back);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
        g.SetPixelOffsetMode(PixelOffsetModeHalf);
        g_hits.clear();
        DrawAll(g, rc);
        Graphics screen(hdc);
        screen.DrawImage(&back, 0, 0, rc.right, rc.bottom);
        EndPaint(h, &ps);
        return 0;
    }

    case WM_GETMINMAXINFO:
    { auto mmi = (MINMAXINFO*)l; mmi->ptMinTrackSize.x = 560; mmi->ptMinTrackSize.y = 480; return 0; }

    case WM_DESTROY:
        g_running = false;
        SaveConfig();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE, PWSTR, int nsw)
{
    GdiplusStartupInput gsi;
    GdiplusStartup(&g_gdip, &gsi, nullptr);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DROPSHADOW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hi;
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(NULL_BRUSH);
    wc.lpszClassName = L"RVTextChatWnd";
    RegisterClassExW(&wc);

    HWND h = CreateWindowExW(0, L"RVTextChatWnd", L"rVclient - Text Chat",
        WS_POPUP | WS_THICKFRAME | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 900, 620, nullptr, nullptr, hi, nullptr);
    ShowWindow(h, nsw);
    UpdateWindow(h);

    std::thread pipe(PipeThread);

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0)) { TranslateMessage(&msg); DispatchMessageW(&msg); }

    g_running = false;
    if (g_pipe != INVALID_HANDLE_VALUE) { CancelIoEx(g_pipe, nullptr); CloseHandle(g_pipe); }
    if (pipe.joinable()) pipe.detach();
    GdiplusShutdown(g_gdip);
    return (int)msg.wParam;
}
