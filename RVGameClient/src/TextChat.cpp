// TextChat.cpp - see TextChat.h.
//
// Transport: ODIN datagrams on the live voice room (VoiceBridge), 4-byte magic
// prefix so Voice.cpp's OnDatagram can demux. One room; GLOBAL shows all, NEARBY
// distance-filters on receive.
//
// UI: a WS_EX_LAYERED | WS_EX_TOPMOST popup drawn with UpdateLayeredWindow, same
// approach as the who's-talking overlay (incl. the periodic HWND_TOPMOST
// re-assert so other game overlays can't sink it). GDI text with a halo so it
// reads over scenery. The input box is a real child EDIT control that only
// exists while typing.

#include "pch.h"
#include "TextChat.h"
#include "GameFocus.h"
#include "Bridge.h"
#include "VoiceControls.h"   // the in-game Voice Controls mute hides text too
#include "Voice.h"        // VoiceBridge, VoiceConfig
#include "Logger.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#undef min
#undef max
#include <string>
#include <deque>
#include <vector>
#include <unordered_map>
#include <mutex>
#include <atomic>
#include <thread>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <ctime>
#include <algorithm>

using std::string;

// ============================ compile-in constants ==========================
// NOT in the config file - users can't change these.
namespace {
    constexpr int      kNameMaxLen      = 20;    // display-name cap (game max is 16; +margin, then truncate spoofed)
    constexpr int      kTextMaxLen      = 200;   // matches the "0/200" counter in the UI
    constexpr int      kHistoryMax      = 200;   // messages kept in the ring
    constexpr int      kVisibleRows     = 8;     // message rows drawn at once (before scroll)
    constexpr uint64_t kRateWindowMs    = 5000;  // per-sender flood window
    constexpr int      kRateMaxInWindow = 3;     // ... max messages allowed in it
    constexpr int      kPanelW          = 380;
    constexpr int      kPanelH          = 430;
    constexpr int      kTitleH          = 34;
    constexpr int      kTabH            = 34;
    constexpr int      kInputH          = 46;
    constexpr int      kRowH            = 32;
    constexpr int      kPadX            = 14;

    // 8-colour name palette (RGB). Stable per name via a hash.
    const COLORREF kNameColors[8] = {
        RGB(180,130,255), RGB(240,90,120), RGB(90,170,255), RGB(120,220,140),
        RGB(255,180,80),  RGB(255,120,200), RGB(120,220,220), RGB(210,200,120),
    };
}

// ================================= channels ================================
enum Channel : uint8_t { CH_NEARBY = 0, CH_GLOBAL = 1, CH_PARTY = 2 };

// ================================ state ====================================
namespace {
    std::atomic<bool>     g_Enabled{false};
    std::atomic<int>      g_OpenKey{VK_OEM_2};          // default '/' - Enter is eaten by the game, T is the emote wheel
    std::atomic<bool>     g_Running{false};

    // UI window state
    HWND                  g_Wnd      = nullptr;
    HWND                  g_Edit     = nullptr;   // child EDIT, only alive while typing
    std::atomic<bool>     g_InputActive{false};
    std::atomic<uint64_t> g_InputClosedAt{0};     // eat the closing keystroke for a moment
    std::atomic<bool>     g_Minimized{false};
    std::atomic<bool>     g_Hidden{false};        // closed via the X; pill / key reopens
    std::atomic<int>      g_ActiveTab{CH_GLOBAL};

    // saved panel position (config: text_chat_x / text_chat_y). -1 = "not set,
    // use the default top-right corner".
    std::atomic<int>      g_PosX{-1};
    std::atomic<int>      g_PosY{-1};

    // title-bar drag
    bool                  g_Dragging = false;
    POINT                 g_DragGrab{};        // cursor pos at grab, screen coords
    POINT                 g_DragWinOrigin{};   // window pos at grab

    struct Msg {
        Channel  channel;
        uint32_t peerId;
        uint64_t tsUnix;
        string   name;    // sanitized, <= kNameMaxLen
        string   text;    // sanitized, <= kTextMaxLen
        bool     self;
        uint64_t receivedAt = 0; // local monotonic clock, never trust sender timestamps for HUD lifetime
    };
    std::mutex          g_MsgMx;
    std::deque<Msg>     g_Msgs;

    // per-sender flood tracking (peerId -> recent send times)
    std::mutex                            g_RateMx;
    std::vector<std::pair<uint32_t,std::vector<uint64_t>>> g_Rate;
}

// ============================== helpers ====================================
static uint64_t NowMs()   { return GetTickCount64(); }
static uint64_t NowUnix() { return (uint64_t)::time(nullptr); }

static void TCLog(const string& s) { RVLog::Line("TEXTCHAT", s); }

// Strip control chars, turn newlines into spaces, collapse runs of whitespace,
// trim ends. `cap` bytes max; if the (pre-cap) string was longer, append U+2026.
static string Sanitize(const string& in, int cap, bool ellipsisOnTrunc)
{
    string out;
    out.reserve(in.size());
    bool lastWasSpace = true;   // trims leading space
    for (unsigned char c : in)
    {
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        if (c < 0x20) continue;                 // other control chars: drop
        if (c == ' ')
        {
            if (lastWasSpace) continue;
            lastWasSpace = true;
            out.push_back(' ');
        }
        else
        {
            lastWasSpace = false;
            out.push_back((char)c);
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();

    if ((int)out.size() > cap)
    {
        out.resize(cap);
        // don't slice a UTF-8 multibyte char in half
        while (!out.empty() && ((unsigned char)out.back() & 0xC0) == 0x80) out.pop_back();
        if (ellipsisOnTrunc) out += "...";
    }
    return out;
}

static COLORREF NameColor(const string& fullName)
{
    uint32_t h = 2166136261u;
    for (unsigned char c : fullName) { h ^= c; h *= 16777619u; }
    return kNameColors[h & 7];
}

// receive-side flood gate. true = allowed, false = drop.
static bool RateOk(uint32_t peerId)
{
    const uint64_t now = NowMs();
    std::lock_guard<std::mutex> lk(g_RateMx);
    std::vector<uint64_t>* slot = nullptr;
    for (auto& p : g_Rate) if (p.first == peerId) { slot = &p.second; break; }
    if (!slot) { g_Rate.push_back({peerId, {}}); slot = &g_Rate.back().second; }
    // drop stamps outside the window
    slot->erase(std::remove_if(slot->begin(), slot->end(),
        [&](uint64_t t){ return now - t > kRateWindowMs; }), slot->end());
    if ((int)slot->size() >= kRateMaxInWindow) return false;
    slot->push_back(now);
    return true;
}

static void PushMsg(const Msg& m)
{
    std::lock_guard<std::mutex> lk(g_MsgMx);
    g_Msgs.push_back(m);
    g_Msgs.back().receivedAt = NowMs();
    while ((int)g_Msgs.size() > kHistoryMax) g_Msgs.pop_front();
}

// ============================== wire format ================================
// [F3 54 43 01] magic | u8 channel | u32 tsUnix(LE) | u8 nameLen | name.. |
// u16 textLen(LE) | text..
static void BuildDatagram(std::vector<uint8_t>& out, Channel ch, uint64_t tsUnix,
                          const string& name, const string& text)
{
    out.clear();
    out.insert(out.end(), TextChat::kMagic, TextChat::kMagic + 4);
    out.push_back((uint8_t)ch);
    uint32_t ts = (uint32_t)tsUnix;
    out.push_back((uint8_t)(ts & 0xFF));       out.push_back((uint8_t)((ts >> 8) & 0xFF));
    out.push_back((uint8_t)((ts >> 16) & 0xFF)); out.push_back((uint8_t)((ts >> 24) & 0xFF));
    uint8_t nl = (uint8_t)(std::min<size_t>)(name.size(), 255);
    out.push_back(nl);
    out.insert(out.end(), name.begin(), name.begin() + nl);
    uint16_t tl = (uint16_t)(std::min<size_t>)(text.size(), 0xFFFF);
    out.push_back((uint8_t)(tl & 0xFF)); out.push_back((uint8_t)((tl >> 8) & 0xFF));
    out.insert(out.end(), text.begin(), text.begin() + tl);
}

static bool ParseDatagram(const uint8_t* b, uint32_t len, Channel& ch, uint64_t& tsUnix,
                          string& name, string& text)
{
    if (len < 4 + 1 + 4 + 1) return false;
    uint32_t p = 4;
    ch = (Channel)b[p++];
    uint32_t ts = (uint32_t)b[p] | ((uint32_t)b[p+1] << 8) | ((uint32_t)b[p+2] << 16) | ((uint32_t)b[p+3] << 24);
    p += 4;
    tsUnix = ts;
    uint8_t nl = b[p++];
    if (p + nl + 2 > len) return false;
    name.assign((const char*)b + p, nl);
    p += nl;
    uint16_t tl = (uint16_t)b[p] | ((uint16_t)b[p+1] << 8);
    p += 2;
    if (p + tl > len) return false;
    text.assign((const char*)b + p, tl);
    return true;
}

// ============================== sending ===================================
static void SendOnChannel(const string& raw, Channel ch)
{
    string text = Sanitize(raw, kTextMaxLen, /*ellipsis*/false);
    if (text.empty()) return;
    if (ch == CH_PARTY) return;   // party not wired

    // Don't BROADCAST a nearby message into the worldwide fallback room - it would
    // reach players on other servers, the exact leak the server-scoped room ids
    // exist to prevent (and the receive side already refuses to display such a
    // message, so it would be write-only anyway). Mirrors the CH_NEARBY guard in
    // HandleIncomingDatagram. Global is unaffected: that room is meant to be shared.
    if (ch == CH_NEARBY && VoiceBridge::InGlobalFallbackRoom())
    {
        TCLog("nearby send suppressed - no server address yet (would go to the global room)");
        return;
    }

    string name = Sanitize(VoiceBridge::PlayerName(), kNameMaxLen, /*ellipsis*/true);
    uint64_t ts = NowUnix();

    std::vector<uint8_t> dg;
    BuildDatagram(dg, ch, ts, name, text);

    // Send on the peer MESSAGE channel (RPC). The datagram channel only relays
    // encoder-produced voice packets - a hand-built buffer returns SUCCESS locally
    // and is then dropped by the server, which is why text chat never reached the
    // other player while voice worked fine. See VoiceBridge::SendRoomMessage.
    //
    // The old datagram send is kept as a fallback for now: it costs one call, it
    // is harmless if the server drops it, and if the message channel turns out to
    // need a different envelope on this gateway we still have the previous
    // behaviour in place while we read the RPC log. Receivers accept BOTH paths
    // (OnRPC decodes messages, OnDatagram still demuxes the magic prefix), and a
    // duplicate cannot double-post: the same payload arriving twice is dropped by
    // the peer-id rate limiter / identical-text handling downstream.
    // GLOBAL goes to the worldwide room; everything else to the server's room.
    //
    // This is what makes Global actually global. The main room is deliberately
    // pinned to the game server (voice and Nearby need that - ODIN positions carry
    // no server identity, so a shared room would put strangers "next to" you), and
    // sending Global there meant it only ever reached your own server, which is
    // why it looked broken while Nearby looked fine.
    //
    // The datagram fallback is skipped for Global on purpose: it is a voice-path
    // transport tied to the main room, and duplicating a worldwide message onto a
    // server-scoped one would deliver it twice to local players.
    bool sent;
    if (ch == CH_GLOBAL)
    {
        sent = VoiceBridge::SendGlobalRoomMessage(dg.data(), (unsigned)dg.size());
    }
    else
    {
        sent = VoiceBridge::SendRoomMessage(dg.data(), (unsigned)dg.size());
        if (!VoiceBridge::SendRoomDatagram(dg.data(), (unsigned)dg.size()))
            TCLog("tx: datagram fallback failed (expected if no room) - RPC path is primary");
    }

    // Show it locally right away (our own echo off the server is dropped).
    Msg m;
    m.channel = ch; m.peerId = VoiceBridge::OwnPeerId(); m.tsUnix = ts;
    m.name = name; m.text = text; m.self = true;
    PushMsg(m);

    TCLog((sent ? "sent " : "send-failed ") +
          string(ch == CH_GLOBAL ? "[global] " : "[nearby] ") + name + ": " + text);
}

// ============================ incoming ====================================
bool TextChat::HandleIncomingDatagram(uint32_t peerId, const uint8_t* bytes, uint32_t len,
                                      bool fromGlobalRoom)
{
    // (magic already matched by the caller)
    //
    // RX DIAGNOSTICS: every drop below used to be silent, so "I typed and they
    // never saw it" was indistinguishable from "the datagram never arrived".
    // Each return now says why. Cheap - only runs on actual chat datagrams
    // (a few per conversation), never on voice packets.
    TCLog("rx: datagram from peer " + std::to_string(peerId) +
          " len=" + std::to_string(len));

    if (!g_Enabled.load()) { TCLog("rx: DROP - text chat disabled in config"); return true; }

    // our own echo
    uint32_t own = VoiceBridge::OwnPeerId();
    if (own != 0 && peerId == own) { TCLog("rx: DROP - own echo"); return true; }

    Channel ch; uint64_t ts; string name, text;
    if (!ParseDatagram(bytes, len, ch, ts, name, text)) { TCLog("rx: DROP - parse failed"); return true; }
    TCLog("rx: parsed ch=" + std::to_string((int)ch) + " name=\"" + name + "\" text=\"" + text + "\"");

    // The ROOM decides. Anything arriving on the worldwide room is Global, whatever
    // the sender's channel byte says - that byte is attacker-controlled, and taking
    // it at face value would let someone on another server post into your Nearby
    // feed, which is exactly what scoping the main room to your server prevents.
    if (fromGlobalRoom && ch != CH_GLOBAL)
    {
        TCLog("rx: forcing ch=GLOBAL - arrived on the worldwide room");
        ch = CH_GLOBAL;
    }
    // And the converse: a message claiming to be Global that came in on the
    // SERVER room is a client that has not been updated yet. Keep showing it -
    // dropping it would silently break chat between old and new builds - but it
    // only ever reaches this server, which is the pre-existing behaviour.

    if (ch == CH_PARTY) { TCLog("rx: DROP - party channel not wired"); return true; }

    // NEARBY: only show if the sender is actually within voice range. If we have
    // no position for them yet, fail open (show) - same rule voice uses.
    //
    // NEARBY must also be SERVER-SCOPED, never worldwide. The ODIN room id is
    // normally "rumbleverse-<hash of host:port>" so this is automatic - everyone in
    // the room is on your server. But when the server address was never captured we
    // fall back to the shared "rumbleverse-global" room, and in THAT room a nearby
    // message can come from someone on a completely different server who merely
    // happens to stand near the same world coordinates. Proximity alone cannot tell
    // them apart: ODIN positions are raw world coordinates with no server identity.
    //
    // So while we are in the global fallback room, drop incoming NEARBY entirely.
    // Global chat still works (that room is meant to be worldwide); nearby simply
    // stays quiet until the address is known, which VoicePositionThread now recovers
    // from the console history within a tick or two of connecting. Showing nothing is
    // correct here - showing a stranger from another server as "nearby" is not.
    if (ch == CH_NEARBY)
    {
        if (VoiceBridge::InGlobalFallbackRoom())
        {
            // Either we don't know our server yet, we have no room, we're in the
            // worldwide fallback room, or the room we're in belongs to a DIFFERENT
            // server than the one we're playing on (the rejoin hasn't landed yet, or
            // keeps failing). In every one of those cases "nearby" is unprovable -
            // proximity carries no server identity - so refuse rather than show a
            // stranger from another server as standing next to you. Global is
            // unaffected: that channel is meant to be worldwide.
            TCLog("rx: DROP - nearby msg but room is not provably this server's room");
            return true;
        }

        bool havePos = false;
        bool inRange = VoiceBridge::PeerWithinVoiceRange(peerId, &havePos);
        TCLog("rx: nearby range check havePos=" + std::to_string((int)havePos) +
              " inRange=" + std::to_string((int)inRange));
        if (havePos && !inRange)
        {
            TCLog("rx: DROP - sender known-far (outside voice range)");
            return true;
        }
    }

    // De-dupe across transports. We currently send each message BOTH as an RPC
    // message and as a datagram (see SendOnChannel), and a receiver accepts both,
    // so the same text can legitimately arrive twice. Key on sender + timestamp +
    // text: a real double-send by the user a second later has a different ts, and
    // an identical repeat within the same second is indistinguishable from the
    // duplicate anyway. Small ring, no allocation churn.
    {
        const string key = std::to_string(peerId) + "|" + std::to_string(ts) + "|" + text;
        static std::mutex s_DedupMx;
        static std::deque<string> s_Recent;
        std::lock_guard<std::mutex> lk(s_DedupMx);
        for (const string& k : s_Recent)
        {
            if (k == key)
            {
                TCLog("rx: DROP - duplicate (already delivered via the other transport)");
                return true;
            }
        }
        s_Recent.push_back(key);
        while (s_Recent.size() > 32) s_Recent.pop_front();
    }

    if (!RateOk(peerId)) { TCLog("rx: DROP - rate limited"); return true; }

    Msg m;
    m.channel = ch; m.peerId = peerId; m.tsUnix = ts;
    m.name = Sanitize(name, kNameMaxLen, /*ellipsis*/true);
    m.text = Sanitize(text, kTextMaxLen, /*ellipsis*/false);
    m.self = false;
    if (m.text.empty()) { TCLog("rx: DROP - empty text after sanitize"); return true; }

    // One mute covers voice and text: a player muted in the app or in the in-game Voice Controls panel never
    // reaches the UI at all (owner, 2026-11-02: a muted player's text still showed - the panel mute was voice only).
    // VoiceControls::IsMuted includes the app's list.
    if (VoiceControls::IsMuted(m.name)) { TCLog("rx: DROP - sender is muted: " + m.name); return true; }

    PushMsg(m);

    // Forward to the external app - it owns the chat UI now. Translate our
    // channel numbering (NEARBY=0, GLOBAL=1) into the app's (GLOBAL=0,
    // NEARBY=1); see SendFromApp for the same mapping in reverse.
    const int appCh = (ch == CH_NEARBY) ? 1 : (ch == CH_PARTY ? 2 : 0);
    Bridge::Send("MSG|" + std::to_string(appCh) + "|" + m.name + "|" + m.text);
    TCLog("rx: ACCEPTED - forwarded to app on channel " + std::to_string(appCh) +
          " (0=global 1=nearby 2=party)");

    // NOTE: the NEAR| roster push used to live here, keyed off chat datagrams.
    // That was the reason the launcher's Nearby list looked broken - it only ever
    // learned about a player who actually TYPED something, so walking up to a
    // silent player showed nothing. The roster is now published from the voice
    // overlay thread in Voice.cpp (see "Publish the nearby roster to the
    // launcher"), which already tracks ODIN room presence + the proximity filter
    // continuously and independent of chat. Nothing to send from here any more.
    return true;
}

std::vector<std::string> TextChat::RecentOverlayLines()
{
    std::vector<std::string> lines;
    if (!g_Enabled.load()) return lines;
    const auto now = NowMs();
    std::lock_guard<std::mutex> lock(g_MsgMx);
    for (auto it = g_Msgs.rbegin(); it != g_Msgs.rend() && lines.size() < 5; ++it)
    {
        if (!it->self && VoiceControls::IsMuted(it->name)) continue;   // muted since: their earlier lines go too
        if (now - it->receivedAt < 20000)
            lines.push_back(std::string(it->channel == CH_GLOBAL ? "[Global] " : it->channel == CH_PARTY ? "[Party] " : "[Nearby] ") + it->name + ": " + it->text);
    }
    std::reverse(lines.begin(), lines.end());
    return lines;
}

bool TextChat::IsInputActive()
{
    if (g_InputActive.load()) return true;
    // eat the keystroke that closed the box for ~120ms so it doesn't leak to the game
    uint64_t c = g_InputClosedAt.load();
    return c != 0 && (NowMs() - c) < 120;
}

// ============================== drawing ===================================
// A DIB we render into, pushed with UpdateLayeredWindow.
namespace {
    HDC     g_MemDC = nullptr;
    HBITMAP g_Dib   = nullptr, g_OldBmp = nullptr;
    void*   g_Bits  = nullptr;
    HFONT   g_Font = nullptr, g_FontB = nullptr, g_FontMono = nullptr;
    int     g_ScrollOffset = 0;   // rows scrolled up from the bottom
}

static void MakeFonts()
{
    if (g_Font) return;
    // Same recipe as the who's-talking voice overlay (Voice.cpp): Segoe UI, BOLD,
    // ANTIALIASED_QUALITY (never CLEARTYPE - subpixel LCD text fringes through a
    // layered window). The voice overlay uses 21px bold for names; we use 18px
    // bold for the denser message list and 21px bold for the title, so the two
    // panels read as the same family.
    g_Font  = CreateFontW(18, 0,0,0, FW_BOLD, 0,0,0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                          CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    g_FontB = CreateFontW(21, 0,0,0, FW_BOLD, 0,0,0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                          CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    g_FontMono = CreateFontW(14, 0,0,0, FW_BOLD, 0,0,0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                          CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
}

static std::wstring W(const string& s)
{
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

// The panel is fully opaque, so text just needs to sit on the fill - no halo, no
// multi-offset outline (that stacking is what made it look blurry/doubled). One
// single 1px shadow for a touch of depth, then the body colour once.
static void DrawHaloText(HDC dc, HFONT f, const std::wstring& s, int x, int y, int w, COLORREF rgb)
{
    if (s.empty()) return;
    SelectObject(dc, f);
    SetBkMode(dc, TRANSPARENT);
    RECT r;
    const UINT fmt = DT_LEFT|DT_TOP|DT_SINGLELINE|DT_NOPREFIX|DT_END_ELLIPSIS;
    SetTextColor(dc, RGB(6,4,12));
    r = { x+1, y+1, x+w+1, y+30 };
    DrawTextW(dc, s.c_str(), -1, &r, fmt);
    SetTextColor(dc, rgb);
    r = { x, y, x+w, y+29 };
    DrawTextW(dc, s.c_str(), -1, &r, fmt);
}

// Flat OPAQUE fill straight into the DIB (alpha 255). `a` is ignored other than
// as a hint - the panel is fully opaque so GDI text lands on alpha-255 pixels and
// there is no ULW_ALPHA blend to fringe the anti-aliased edges. The `a` param is
// kept so call sites read naturally; a<255 just darkens the fill toward black to
// fake a translucent look while staying physically opaque.
static void FillRoundish(HDC dc, int x0, int y0, int x1, int y1, COLORREF c, BYTE a)
{
    const int rr = (GetRValue(c) * a) / 255;
    const int gg = (GetGValue(c) * a) / 255;
    const int bb = (GetBValue(c) * a) / 255;
    for (int y = y0; y < y1; y++) {
        if (y < 0 || y >= kPanelH) continue;
        uint8_t* px = (uint8_t*)g_Bits + (size_t)y * kPanelW * 4 + (size_t)(std::max)(0,x0) * 4;
        for (int x = (std::max)(0,x0); x < (std::min)(kPanelW,x1); x++, px += 4) {
            px[0] = (uint8_t)bb; px[1] = (uint8_t)gg; px[2] = (uint8_t)rr; px[3] = 255;
        }
    }
}

// Final pass: any pixel a fill didn't cover (alpha 0) is outside the panel
// silhouette - leave it clear. Everything the panel covers is already alpha 255
// from FillRoundish, and GDI text on top kept that 255, so text is crisp with no
// premultiply mismatch. This just guards stray untouched pixels inside usedH.
static void PremultOpaque(int usedH)
{
    if (usedH > kPanelH) usedH = kPanelH;
    for (int y = 0; y < usedH; y++) {
        uint8_t* px = (uint8_t*)g_Bits + (size_t)y * kPanelW * 4;
        for (int x = 0; x < kPanelW; x++, px += 4) {
            if (px[3] != 0 && px[3] != 255) px[3] = 255;   // shouldn't happen, but be safe
        }
    }
}

static std::wstring FmtClock(uint64_t tsUnix)
{
    time_t t = (time_t)tsUnix;
    tm lt{};
    localtime_s(&lt, &t);
    int h = lt.tm_hour % 12; if (h == 0) h = 12;
    wchar_t b[16];
    swprintf(b, 16, L"%d:%02d %ls", h, lt.tm_min, lt.tm_hour < 12 ? L"AM" : L"PM");
    return b;
}

static void RenderFrame()
{
    MakeFonts();
    const int H = g_Minimized.load() ? kTitleH : kPanelH;
    memset(g_Bits, 0, (size_t)kPanelW * kPanelH * 4);

    // panel background
    FillRoundish(g_MemDC, 0, 0, kPanelW, H, RGB(22,17,32), 235);
    FillRoundish(g_MemDC, 0, 0, kPanelW, kTitleH, RGB(30,22,44), 245);

    // title bar  (plain ASCII only - emoji glyphs render as tofu in this GDI path)
    DrawHaloText(g_MemDC, g_FontB, L"TEXT CHAT", kPadX, 9, kPanelW-70, RGB(235,233,245));
    DrawHaloText(g_MemDC, g_FontB, g_Minimized.load() ? L"[+]" : L"[-]",
                 kPanelW-40, 7, 30, RGB(205,200,220)); // collapse / expand

    if (!g_Minimized.load())
    {
        // tab strip
        const int tabY = kTitleH + 4;
        const wchar_t* labels[3] = { L"GLOBAL", L"NEARBY", L"PARTY" };
        const int tabW = (kPanelW - kPadX*2) / 3;
        for (int i = 0; i < 3; i++) {
            int tx = kPadX + i*tabW;
            bool active = (g_ActiveTab.load() == (i == 0 ? CH_GLOBAL : i == 1 ? CH_NEARBY : CH_PARTY));
            bool disabled = (i == 2);
            if (active) FillRoundish(g_MemDC, tx, tabY, tx+tabW-6, tabY+kTabH-8, RGB(90,50,150), 235);
            COLORREF col = disabled ? RGB(110,100,125) : active ? RGB(245,243,252) : RGB(185,180,202);
            DrawHaloText(g_MemDC, g_Font, labels[i], tx+12, tabY+8, tabW-16, col);
        }

        // message list
        int listTop = kTitleH + 4 + kTabH + 6;
        int listBot = kPanelH - kInputH - 6;
        std::vector<Msg> show;
        {
            std::lock_guard<std::mutex> lk(g_MsgMx);
            Channel cur = (Channel)g_ActiveTab.load();
            for (auto& m : g_Msgs)
                if (m.channel == cur) show.push_back(m);
        }
        int total = (int)show.size();
        int rows  = (listBot - listTop) / kRowH;
        int scroll = (std::min)(g_ScrollOffset, (std::max)(0, total - rows));
        int start = (std::max)(0, total - rows - scroll);
        int y = listTop;
        for (int i = start; i < total && y + kRowH <= listBot; i++, y += kRowH)
        {
            const Msg& m = show[i];
            std::wstring wn = W(m.name) + L":";
            std::wstring wt = W(m.text);
            std::wstring wc = FmtClock(m.tsUnix);

            SelectObject(g_MemDC, g_Font);
            SIZE nsz{}; GetTextExtentPoint32W(g_MemDC, wn.c_str(), (int)wn.size(), &nsz);
            int nameW = (std::min)((int)nsz.cx, kPanelW/2);
            DrawHaloText(g_MemDC, g_Font, wn, kPadX, y+4, nameW, NameColor(m.name));

            // clock on the right
            SelectObject(g_MemDC, g_FontMono);
            SIZE csz{}; GetTextExtentPoint32W(g_MemDC, wc.c_str(), (int)wc.size(), &csz);
            DrawHaloText(g_MemDC, g_FontMono, wc, kPanelW - kPadX - csz.cx, y+7, csz.cx+2, RGB(140,130,160));

            // body between the name and the clock
            int bodyX = kPadX + nameW + 6;
            int bodyW = (kPanelW - kPadX - csz.cx - 8) - bodyX;
            if (bodyW < 40) bodyW = 40;
            DrawHaloText(g_MemDC, g_Font, wt, bodyX, y+4, bodyW,
                         m.self ? RGB(200,235,205) : RGB(225,222,236));
        }

        // input row. The child EDIT is invisible (it's a child of a WS_EX_LAYERED
        // window, which never composites child controls) so it's used purely as
        // the text buffer - we draw its contents into the DIB ourselves here,
        // with a blinking caret while it's focused.
        int inY = kPanelH - kInputH;
        FillRoundish(g_MemDC, 0, inY, kPanelW, kPanelH, RGB(18,13,26), 245);
        FillRoundish(g_MemDC, kPadX, inY+8, kPanelW-90, kPanelH-8,
                     g_InputActive.load() ? RGB(44,34,62) : RGB(34,26,48), 245);
        if (!g_InputActive.load())
        {
            DrawHaloText(g_MemDC, g_Font, L"Press / and type...  Enter sends", kPadX+10, inY+13, kPanelW-100, RGB(150,142,168));
        }
        else
        {
            const int fieldX = kPadX + 10;
            const int fieldW = (kPanelW - 90) - (kPadX + 10) - 4;
            wchar_t ibuf[512]{};
            int ilen = 0;
            if (g_Edit) { GetWindowTextW(g_Edit, ibuf, 511); ilen = (int)wcslen(ibuf); }

            // scroll the view so the caret (end of text) stays visible
            SelectObject(g_MemDC, g_Font);
            int firstVis = 0;
            {
                SIZE ext{};
                GetTextExtentPoint32W(g_MemDC, ibuf, ilen, &ext);
                while (ext.cx > fieldW && firstVis < ilen)
                {
                    firstVis++;
                    GetTextExtentPoint32W(g_MemDC, ibuf + firstVis, ilen - firstVis, &ext);
                }
            }
            const wchar_t* vis = ibuf + firstVis;
            DrawHaloText(g_MemDC, g_Font, vis, fieldX, inY+13, fieldW, RGB(240,238,250));

            // blinking caret right after the last visible glyph
            if (((NowMs() / 500) & 1) == 0)
            {
                SIZE cext{};
                GetTextExtentPoint32W(g_MemDC, vis, (int)wcslen(vis), &cext);
                int cx = fieldX + (std::min)((int)cext.cx, fieldW);
                FillRoundish(g_MemDC, cx, inY+12, cx+2, inY+kInputH-12, RGB(240,238,250), 255);
            }
        }
        // ENTER button
        FillRoundish(g_MemDC, kPanelW-78, inY+8, kPanelW-kPadX, kPanelH-8, RGB(96,54,160), 250);
        DrawHaloText(g_MemDC, g_FontB, L"ENTER", kPanelW-66, inY+14, 56, RGB(240,238,250));
        // char counter
        wchar_t cc[16];
        int used = 0;
        if (g_Edit) used = GetWindowTextLengthW(g_Edit);
        swprintf(cc, 16, L"%d/%d", used, kTextMaxLen);
        DrawHaloText(g_MemDC, g_FontMono, cc, kPanelW-70, kPanelH-2-14, 60, RGB(130,122,150));
    }

    // force the drawn region fully opaque so anti-aliased text isn't blended by
    // ULW_ALPHA (that blend is what made it look blurry)
    PremultOpaque(H);

    // push to screen
    RECT wr; GetWindowRect(g_Wnd, &wr);
    POINT ptDst = { wr.left, wr.top };
    SIZE  sz    = { kPanelW, kPanelH };
    POINT ptSrc = { 0, 0 };
    BLENDFUNCTION bf{}; bf.BlendOp = AC_SRC_OVER; bf.SourceConstantAlpha = 255; bf.AlphaFormat = AC_SRC_ALPHA;
    UpdateLayeredWindow(g_Wnd, nullptr, &ptDst, &sz, g_MemDC, &ptSrc, 0, &bf, ULW_ALPHA);
}

// ============================== input box =================================
static WNDPROC g_EditPrevProc = nullptr;
static HHOOK   g_KbHook = nullptr;   // WH_KEYBOARD_LL, armed ONLY while typing

// While the input box is open this eats EVERY keystroke at the OS level (so the
// game's GetAsyncKeyState / raw-input polling can't see WASD etc.) and re-injects
// the ones we want straight into our EDIT control:
//   - printable chars  -> WM_CHAR to the EDIT
//   - Backspace        -> WM_CHAR 0x08
//   - Enter            -> PostMessage(panel, WM_APP+2) after sending (via EditProc path)
//   - Esc              -> close without send
// Everything else (movement, ability keys, F-keys) is simply dropped for the
// duration. The hook is removed the instant the box closes, so normal play is
// never affected.
static LRESULT CALLBACK KbLLProc(int code, WPARAM wp, LPARAM lp)
{
    if (code != HC_ACTION || !g_InputActive.load() || !g_Edit)
        return CallNextHookEx(g_KbHook, code, wp, lp);

    const KBDLLHOOKSTRUCT* k = (const KBDLLHOOKSTRUCT*)lp;
    const bool keyDown = (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN);
    const bool keyUp   = (wp == WM_KEYUP   || wp == WM_SYSKEYUP);
    if (!keyDown && !keyUp)
        return 1;   // swallow

    const DWORD vk = k->vkCode;

    if (keyDown)
    {
        if (vk == VK_ESCAPE)  { PostMessageW(g_Wnd, WM_APP + 2, 0, 0); return 1; }
        // '/' while typing = close the input box (no send, not typed as a char).
        // Outside typing '/' toggles the whole panel, but that path is the key
        // thread, not this hook (the hook is only armed while the box is open).
        if (vk == (DWORD)g_OpenKey.load())
        {
            PostMessageW(g_Wnd, WM_APP + 2, 0, 0);
            return 1;
        }
        if (vk == VK_RETURN)
        {
            wchar_t buf[512]{}; GetWindowTextW(g_Edit, buf, 511);
            char utf8[1024]{}; WideCharToMultiByte(CP_UTF8, 0, buf, -1, utf8, sizeof(utf8), nullptr, nullptr);
            SendOnChannel(utf8, (Channel)g_ActiveTab.load());
            PostMessageW(g_Wnd, WM_APP + 2, 0, 0);
            return 1;
        }
        if (vk == VK_BACK)
        {
            SendMessageW(g_Edit, WM_CHAR, 0x08, 1);
            return 1;
        }
        if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_HOME || vk == VK_END || vk == VK_DELETE)
        {
            SendMessageW(g_Edit, WM_KEYDOWN, vk, 1);
            return 1;
        }
        // printable char via ToUnicode (respects Shift / layout)
        BYTE ks[256]; GetKeyboardState(ks);
        // reflect current modifier physical state so Shift-letters work
        ks[VK_SHIFT]   = (GetAsyncKeyState(VK_SHIFT)   & 0x8000) ? 0x80 : 0;
        ks[VK_CONTROL] = (GetAsyncKeyState(VK_CONTROL) & 0x8000) ? 0x80 : 0;
        ks[VK_MENU]    = (GetAsyncKeyState(VK_MENU)    & 0x8000) ? 0x80 : 0;
        wchar_t ch[4] = {};
        int r = ToUnicode(vk, k->scanCode, ks, ch, 3, 0);
        if (r == 1 && ch[0] >= 0x20)
        {
            if (GetWindowTextLengthW(g_Edit) < kTextMaxLen)
                SendMessageW(g_Edit, WM_CHAR, ch[0], 1);
        }
        return 1;   // eat it either way
    }

    return 1;   // swallow key-up too
}

static void ArmKbHook()
{
    if (!g_KbHook)
        g_KbHook = SetWindowsHookExW(WH_KEYBOARD_LL, KbLLProc, GetModuleHandleW(nullptr), 0);
}
static void DisarmKbHook()
{
    if (g_KbHook) { UnhookWindowsHookEx(g_KbHook); g_KbHook = nullptr; }
}

static LRESULT CALLBACK EditProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_KEYDOWN)
    {
        if (w == VK_RETURN)
        {
            wchar_t buf[512]{};
            GetWindowTextW(h, buf, 511);
            char utf8[1024]{};
            WideCharToMultiByte(CP_UTF8, 0, buf, -1, utf8, sizeof(utf8), nullptr, nullptr);
            SendOnChannel(utf8, (Channel)g_ActiveTab.load());
            PostMessageW(GetParent(h), WM_APP + 2, 0, 0);   // close input
            return 0;
        }
        if (w == VK_ESCAPE)
        {
            PostMessageW(GetParent(h), WM_APP + 2, 0, 0);
            return 0;
        }
    }
    if (m == WM_CHAR)
    {
        // enforce the 200 cap
        if (w >= 0x20 && GetWindowTextLengthW(h) >= kTextMaxLen)
            return 0;
    }
    return CallWindowProcW(g_EditPrevProc, h, m, w, l);
}

static void OpenInput()
{
    if (g_InputActive.load() || g_Hidden.load()) return;
    if (!VoiceBridge::InSession()) return;   // panel isn't even shown outside a match
    if (g_Minimized.load()) g_Minimized = false;

    // The EDIT is ONLY a text buffer - it's a child of a WS_EX_LAYERED window so
    // it never paints, and we deliberately never give it (or our panel) the
    // foreground. That focus-stealing dance was the unstable part: it fought the
    // game's fullscreen swapchain for foreground and raced our own safety check.
    //
    // Instead the WH_KEYBOARD_LL hook is the SOLE keyboard path while typing - it
    // sees every keystroke system-wide regardless of focus, swallows them so the
    // game can't act on them, and re-injects the ones we want into this EDIT.
    // The game keeps foreground the whole time; nothing is stolen or restored.
    int inY = kPanelH - kInputH;
    g_Edit = CreateWindowExW(0, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_LEFT,
        0, inY, 10, kInputH,
        g_Wnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g_Edit) return;
    SendMessageW(g_Edit, WM_SETFONT, (WPARAM)g_Font, TRUE);
    g_EditPrevProc = (WNDPROC)SetWindowLongPtrW(g_Edit, GWLP_WNDPROC, (LONG_PTR)EditProc);
    SetWindowTextW(g_Edit, L"");

    // Put real keyboard focus on the EDIT (so the caret blinks, IME works, and
    // holding a key auto-repeats). We do this WITHOUT taking foreground away from
    // the game: briefly drop WS_EX_NOACTIVATE on the panel and AttachThreadInput
    // to the foreground (game) thread so a cross-thread SetFocus is allowed, set
    // focus on the child, then detach and restore. If the game is exclusive-
    // fullscreen and this silently fails, the WH_KEYBOARD_LL hook below is still
    // the guaranteed input path - typing works either way.
    {
        LONG_PTR ex = GetWindowLongPtrW(g_Wnd, GWL_EXSTYLE);
        SetWindowLongPtrW(g_Wnd, GWL_EXSTYLE, ex & ~WS_EX_NOACTIVATE);

        HWND  fg    = GetForegroundWindow();
        DWORD fgTid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
        DWORD myTid = GetCurrentThreadId();
        if (fgTid && fgTid != myTid) AttachThreadInput(myTid, fgTid, TRUE);

        SetActiveWindow(g_Wnd);
        SetFocus(g_Edit);
        SendMessageW(g_Edit, EM_SETSEL, 0, -1);

        if (fgTid && fgTid != myTid) AttachThreadInput(myTid, fgTid, FALSE);

        SetWindowLongPtrW(g_Wnd, GWL_EXSTYLE, ex | WS_EX_NOACTIVATE);
    }

    g_InputActive = true;
    ArmKbHook();   // guaranteed keyboard path regardless of focus outcome
    TCLog("input opened + focus attempt");
}

static void CloseInput()
{
    DisarmKbHook();

    // We never took focus or foreground, so there's nothing to restore or hand
    // back - the game had it the whole time. Just drop the buffer.
    if (g_Edit) { DestroyWindow(g_Edit); g_Edit = nullptr; }
    g_EditPrevProc = nullptr;
    if (g_InputActive.exchange(false))
        g_InputClosedAt = NowMs();
    TCLog("input closed");
}

// ============================== window ====================================
static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m)
    {
    case WM_APP + 1:   // open input (posted from a click on the input row)
        OpenInput();
        return 0;
    case WM_APP + 2:   // close input (Esc / Enter / focus lost)
        CloseInput();
        return 0;
    case WM_APP + 3:   // the '/' key: toggle the whole panel show/hide.
        // If the user is mid-typing, '/' just closes the input box (leaves the
        // panel up). Otherwise it hides / unhides the panel.
        if (g_InputActive.load()) { CloseInput(); }
        else                      { g_Hidden = !g_Hidden.load(); }
        return 0;
    case WM_LBUTTONDOWN:
    {
        int x = GET_X_LPARAM(l), y = GET_Y_LPARAM(l);
        // title-bar: collapse button on the right, drag anywhere else. (No full-
        // close button - the panel can only be collapsed to the title bar, or
        // hidden entirely with the '/' key.)
        if (y < kTitleH) {
            if (x >= kPanelW-40) { g_Minimized = !g_Minimized.load(); return 0; }   // collapse
            // start a drag
            g_Dragging = true;
            SetCapture(h);
            GetCursorPos(&g_DragGrab);
            RECT wr; GetWindowRect(h, &wr);
            g_DragWinOrigin = { wr.left, wr.top };
            return 0;
        }
        if (g_Minimized.load()) return 0;
        // tabs
        int tabY = kTitleH + 4;
        if (y >= tabY && y < tabY + kTabH) {
            int tabW = (kPanelW - kPadX*2) / 3;
            int idx = (x - kPadX) / tabW;
            if (idx == 0) g_ActiveTab = CH_GLOBAL;
            else if (idx == 1) g_ActiveTab = CH_NEARBY;
            // idx == 2 (Party) intentionally does nothing - disabled
            g_ScrollOffset = 0;
            return 0;
        }
        // ENTER button / input row
        int inY = kPanelH - kInputH;
        if (y >= inY) {
            if (x >= kPanelW-78 && g_InputActive.load()) {
                wchar_t buf[512]{}; GetWindowTextW(g_Edit, buf, 511);
                char utf8[1024]{}; WideCharToMultiByte(CP_UTF8,0,buf,-1,utf8,sizeof(utf8),0,0);
                SendOnChannel(utf8, (Channel)g_ActiveTab.load()); CloseInput();
            } else if (!g_InputActive.load()) {
                OpenInput();
            }
            return 0;
        }
        return 0;
    }
    case WM_MOUSEMOVE:
    {
        if (g_Dragging) {
            POINT c; GetCursorPos(&c);
            int nx = g_DragWinOrigin.x + (c.x - g_DragGrab.x);
            int ny = g_DragWinOrigin.y + (c.y - g_DragGrab.y);
            // keep at least a sliver on screen
            RECT vs; SystemParametersInfoW(SPI_GETWORKAREA, 0, &vs, 0);
            nx = (std::max)((int)vs.left - kPanelW + 60, (std::min)(nx, (int)vs.right - 60));
            ny = (std::max)((int)vs.top,                (std::min)(ny, (int)vs.bottom - kTitleH));
            SetWindowPos(h, nullptr, nx, ny, 0, 0, SWP_NOSIZE|SWP_NOZORDER|SWP_NOACTIVATE);
            g_PosX = nx; g_PosY = ny;
        }
        return 0;
    }
    case WM_LBUTTONUP:
    {
        if (g_Dragging) {
            g_Dragging = false;
            ReleaseCapture();
            // persist the new position
            char b[16];
            snprintf(b, sizeof(b), "%d", g_PosX.load()); VoiceConfig::WriteLine("text_chat_x", b);
            snprintf(b, sizeof(b), "%d", g_PosY.load()); VoiceConfig::WriteLine("text_chat_y", b);
            TCLog("panel position saved");
        }
        return 0;
    }
    case WM_MOUSEWHEEL:
    {
        int d = GET_WHEEL_DELTA_WPARAM(w) > 0 ? 1 : -1;
        g_ScrollOffset = (std::max)(0, g_ScrollOffset + d);
        return 0;
    }
    case WM_DESTROY:
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// ============================== threads ===================================
static DWORD WINAPI UiThread(LPVOID)
{
    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"RVTextChat";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    RECT desk; GetWindowRect(GetDesktopWindow(), &desk);
    int x = (g_PosX.load() >= 0) ? g_PosX.load() : (desk.right - kPanelW - 24);
    int y = (g_PosY.load() >= 0) ? g_PosY.load() : 90;

    g_Wnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        wc.lpszClassName, L"", WS_POPUP, x, y, kPanelW, kPanelH,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_Wnd) return 0;

    HDC screen = GetDC(nullptr);
    g_MemDC = CreateCompatibleDC(screen);
    BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = kPanelW; bi.bmiHeader.biHeight = -kPanelH;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    g_Dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &g_Bits, nullptr, 0);
    g_OldBmp = (HBITMAP)SelectObject(g_MemDC, g_Dib);
    ReleaseDC(nullptr, screen);

    // Start hidden - only shown once the player is actually in a match (below).
    ShowWindow(g_Wnd, SW_HIDE);

    uint64_t lastTopmost = 0;
    MSG msg;
    while (g_Running.load())
    {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        // Safety: the LL hook eats keystrokes system-wide while the box is open,
        // so if the player alt-tabs to ANOTHER application (not the game) we must
        // close it so we're not swallowing their typing elsewhere. We do NOT
        // close just because the game (rather than our non-activating panel) has
        // the foreground - that's the normal, expected state now. We also close
        // if the match ended under us.
        if (g_InputActive.load())
        {
            HWND fg = GetForegroundWindow();
            DWORD fgPid = 0; if (fg) GetWindowThreadProcessId(fg, &fgPid);
            const bool ourProcess = (fg && fgPid == GetCurrentProcessId());
            if (!ourProcess || !VoiceBridge::InSession())
                CloseInput();
        }

        // Only show the panel in a real match/session - same gInSessionRecently
        // signal the voice overlay uses for "Voice chat connected". At the menu /
        // lobby / Collectible World this is false and the panel stays hidden. If
        // the input box is open we keep it up regardless so a mid-transition
        // flicker can't eat what the player is typing.
        // ...and only while the game is the window in front (hidden after an alt-tab; the input box is ours,
        // so typing keeps it up).
        const bool show = !g_Hidden.load() &&
                          (VoiceBridge::InSession() || g_InputActive.load()) &&
                          (GameHasFocus() || g_InputActive.load());

        if (!show) {
            if (IsWindowVisible(g_Wnd)) ShowWindow(g_Wnd, SW_HIDE);
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            continue;
        }

        const uint64_t now = NowMs();
        if (now - lastTopmost >= 1000) {
            lastTopmost = now;
            SetWindowPos(g_Wnd, HWND_TOPMOST, 0,0,0,0,
                SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE|SWP_NOOWNERZORDER);
        }

        if (!IsWindowVisible(g_Wnd)) ShowWindow(g_Wnd, SW_SHOWNOACTIVATE);
        RenderFrame();

        std::this_thread::sleep_for(std::chrono::milliseconds(60));
    }

    DisarmKbHook();
    if (g_Edit) DestroyWindow(g_Edit);
    if (g_MemDC) { SelectObject(g_MemDC, g_OldBmp); DeleteObject(g_Dib); DeleteDC(g_MemDC); }
    if (g_Wnd) DestroyWindow(g_Wnd);
    return 0;
}

// Polls the '/' key. It NEVER opens or focuses the input box - it only toggles
// the whole panel's visibility (WM_APP+3). Typing is started by clicking the
// input row. Fires only while the player is in a match and our own process has
// the foreground.
static DWORD WINAPI KeyThread(LPVOID)
{
    bool wasDown = false;
    while (g_Running.load())
    {
        int vk = g_OpenKey.load();
        bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
        if (down && !wasDown && VoiceBridge::InSession())
        {
            HWND fg = GetForegroundWindow();
            DWORD fgPid = 0; if (fg) GetWindowThreadProcessId(fg, &fgPid);
            if (fg == g_Wnd || (fg && fgPid == GetCurrentProcessId()))
                PostMessageW(g_Wnd, WM_APP + 3, 0, 0);   // toggle panel
        }
        wasDown = down;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return 0;
}

// ============================== start =====================================
void TextChat::Start()
{
    string en = VoiceConfig::ReadLine("text_chat_enabled", "");
    if (en.empty())
    {
        // first run: append the two user-editable keys with comments
        const string path = VoiceConfig::GetPath();
        FILE* f = nullptr; fopen_s(&f, path.c_str(), "ab");
        if (f) {
            fputs("\n"
                  "# ----- TEXT CHAT --------------------------------------------------\n"
                  "# 1 = show the in-game text chat window (Global / Nearby tabs) while\n"
                  "#     you're in a match.  0 = text chat off.\n"
                  "text_chat_enabled=1\n"
                  "\n"
                  "# The key you press to open the chat input box. It NEVER opens on its\n"
                  "# own. Same 0x.. hex format as voice_ptt_key. 0xBF = the / key.\n"
                  "# (Don't use Enter or T - the game already uses both.)\n"
                  "text_chat_open_key=0xBF\n", f);
            fclose(f);
        }
        en = "1";
        VoiceConfig::WriteLine("text_chat_enabled", "1");
    }
    g_Enabled = (atoi(en.c_str()) != 0);
    // Self-host: the chat travels over ODIN, which needs the community's ODIN access key (voice_access_key, from the
    // 4Players ODIN console). Without one nothing could be sent or received, so the chat box isn't shown at all.
    if (g_Enabled && VoiceConfig::ReadLine("voice_access_key", "").empty())
    {
        g_Enabled = false;
        TCLog("no ODIN access key (voice_access_key in RVVoiceConfig.txt) - text chat is off");
    }

    string k = VoiceConfig::ReadLine("text_chat_open_key", "0xBF");
    int vk = (int)strtol(k.c_str(), nullptr, 0);
    // migrate known-bad keys seeded by earlier dev builds: 0x0D (Enter - the
    // game swallows it) and 0x54 (T - that's the emote wheel). Move them to '/'.
    if (vk == VK_RETURN || vk == 'T')
    {
        vk = VK_OEM_2;
        VoiceConfig::WriteLine("text_chat_open_key", "0xBF");
        TCLog("migrated stale open key -> 0xBF ( / )");
    }
    g_OpenKey = (vk > 0 && vk < 256) ? vk : VK_OEM_2;

    // saved panel position (from a previous drag). Absent -> default corner.
    { string s = VoiceConfig::ReadLine("text_chat_x", ""); if (!s.empty()) g_PosX = atoi(s.c_str()); }
    { string s = VoiceConfig::ReadLine("text_chat_y", ""); if (!s.empty()) g_PosY = atoi(s.c_str()); }

    if (!g_Enabled.load()) { TCLog("disabled in config"); return; }

    // The in-game overlay (UiThread) and its input box (KeyThread) are NOT
    // started any more: that window never rendered reliably, which is why chat
    // looked dead in game. The chat UI now lives in the external rVclient app
    // and talks to us over Bridge.cpp. Everything below this point in the file
    // (the transport - BuildDatagram / HandleIncomingDatagram / SendFromApp) is
    // still live; only the drawing and key handling are gone.
    //
    // The in-game VOICE overlay (who is talking) is a separate thread in
    // Voice.cpp and is deliberately left running.
    g_Running = true;
    TCLog("transport started (overlay disabled - UI is in the rVclient app)");
}

// Send a message on behalf of the external rVclient app. The in-game input box
// was removed, so this is the only send path now.
//
// NOTE the channel numbering differs between the two sides:
//   app  : 0 = Global, 1 = Nearby, 2 = Party
//   here : 0 = Nearby, 1 = Global, 2 = Party   (Channel enum above)
// Translate rather than renumber either side.
void TextChat::SendFromApp(int appChannel, const std::string& text)
{
    Channel ch;
    switch (appChannel)
    {
        case 1:  ch = CH_NEARBY; break;
        case 2:  ch = CH_PARTY;  break;
        default: ch = CH_GLOBAL; break;
    }
    SendOnChannel(text, ch);
}
