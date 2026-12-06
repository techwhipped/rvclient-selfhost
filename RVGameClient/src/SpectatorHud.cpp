// SpectatorHud.cpp - see SpectatorHud.h.
//
// UI: like Notice.cpp - a WS_EX_LAYERED | WS_EX_TRANSPARENT (click-through) | WS_EX_NOACTIVATE popup over
// the game window, drawn into a 32-bit DIB and pushed with UpdateLayeredWindow. Everything drawn sits on
// opaque panels (GDI text has no alpha), the rest of the window is fully transparent.
#include "pch.h"
#include "SpectatorHud.h"
#include "Logger.h"
#include "GameFocus.h"
#include <windows.h>
#include <atomic>
#include <mutex>
#include <thread>
#include <chrono>
#include <vector>
#include <deque>
#include <algorithm>
#include <cmath>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#undef min
#undef max

namespace
{
    struct HudData
    {
        std::wstring name, hand;
        float hp = 0, hpm = 0, st = 0, stm = 0, fame = 0, famem = 0;
        bool star = false, dbno = false, dead = false, ring = true;
        int perkLvl = 0, alive = 0;
        std::wstring slot[4];
        int dur[4] = {};
        std::vector<std::wstring> perks;
        int arms = 0, core = 0, legs = 0;
        std::wstring special[2];
        int specialTier[2] = {};
        bool hasMap = false;
        float x = 0, y = 0, yaw = 0, rx = 0, ry = 0, rr = 0, nx = 0, ny = 0, nr = 0, left = 0;
        int phase = 0;
        bool fin = false;
    };
    struct FeedLine { std::wstring text; ULONGLONG at; };
    struct Mate { std::wstring name; float hp = 0, hpm = 0; int st = 0; };

    std::mutex g_Lock;                 // guards g_Data / g_HaveAt / g_Feed / g_Dirty
    HudData g_Data;
    ULONGLONG g_HaveAt = 0;            // last H line
    std::deque<FeedLine> g_Feed;
    std::vector<Mate> g_Mates;          // the watched player's teammates (RVSPEC|T)
    int g_TeamsLeft = 0;
    bool g_Dirty = false;
    std::atomic<bool> g_Started{ false };
    std::atomic<bool> g_RealHud{ false };
    // A replay's own banner (SetReplay). g_ReplayAt keeps the overlay up while they keep coming, the
    // same way g_HaveAt does for a live spectate.
    std::wstring g_ReplayLine, g_ReplayKeys;
    ULONGLONG g_ReplayAt = 0;
    SpectatorHud::ReplayPanel g_Panel;              // the replay's own panel (guarded by g_Lock like the rest)
    // Where the timeline bar ended up last time it was drawn, so a click can be turned into a time.
    int g_TlX = 0, g_TlY = 0, g_TlW = 0, g_TlH = 0;
    int g_SpecCardBottom = 0;   // the spectate card's lower edge this frame (what goes under it starts there)

    HWND g_Wnd = nullptr;
    HDC g_MemDC = nullptr;
    HBITMAP g_Dib = nullptr;
    void* g_Bits = nullptr;
    int g_W = 0, g_H = 0;              // DIB size = game window size
    int g_FontPx = 0;
    HFONT g_FBig = nullptr, g_FMid = nullptr, g_FSmall = nullptr;
    HFONT g_FTime = nullptr, g_FTiny = nullptr;   // the replay panel: the clock, and small caps labels

    constexpr ULONGLONG kStaleMs = 3000;     // no data this long = not spectating: hide
    constexpr ULONGLONG kFeedMs = 9000;

    std::wstring Widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }

    // "BP_Pickup_Bat_C" -> "Bat", "DA_Perk_IronWill" -> "Iron Will".
    std::wstring Pretty(const std::wstring& raw)
    {
        std::wstring s = raw;
        if (s.empty() || s == L"None") return L"";
        for (const wchar_t* pre : { L"Default__", L"BP_", L"BPA_", L"DA_", L"B_", L"AM_", L"Montage_", L"Pickup_", L"Item_", L"Perk_", L"Perks_", L"Ability_", L"SpecialMove_", L"Special_", L"Move_", L"Weapon_", L"Consumable_" })
        {
            const size_t n = wcslen(pre);
            while (s.size() > n && s.compare(0, n, pre) == 0) s = s.substr(n);
        }
        if (s.size() > 2 && s.compare(s.size() - 2, 2, L"_C") == 0) s.resize(s.size() - 2);
        for (const wchar_t* suf : { L"_Montage", L"_T1", L"_T2", L"_T3", L"_Tier1", L"_Tier2", L"_Tier3" })
        {
            const size_t n = wcslen(suf);
            if (s.size() > n && s.compare(s.size() - n, n, suf) == 0) s.resize(s.size() - n);
        }
        std::wstring out;
        for (size_t i = 0; i < s.size(); i++)
        {
            wchar_t c = s[i];
            if (c == L'_') { if (!out.empty() && out.back() != L' ') out += L' '; continue; }
            if (i > 0 && iswupper(c) && iswlower(s[i - 1]) && !out.empty() && out.back() != L' ') out += L' ';
            out += c;
        }
        return out;
    }

    // ---- drawing -----------------------------------------------------------------------------------
    struct Panel { int x0, y0, x1, y1; uint8_t a = 255; };
    std::vector<Panel> g_Panels;      // opaque areas this frame (alpha fixed after the text)

    void Fill(int x0, int y0, int x1, int y1, COLORREF c)
    {
        x0 = (std::max)(0, x0); y0 = (std::max)(0, y0); x1 = (std::min)(g_W, x1); y1 = (std::min)(g_H, y1);
        for (int y = y0; y < y1; y++)
        {
            uint8_t* px = (uint8_t*)g_Bits + ((size_t)y * g_W + x0) * 4;
            for (int x = x0; x < x1; x++, px += 4) { px[0] = GetBValue(c); px[1] = GetGValue(c); px[2] = GetRValue(c); px[3] = 255; }
        }
    }
    void RoundFill(int x0, int y0, int x1, int y1, int r, COLORREF c);   // the replay panel's pieces, below
    // The spectate HUD's boxes: launcher cards (Theme.xaml card + border), rounded like the replay panel.
    void PanelRect(int x0, int y0, int x1, int y1, COLORREF bg = RGB(0x16, 0x12, 0x1F), COLORREF edge = RGB(0x27, 0x21, 0x35))
    {
        const int r = (std::max)(4, g_FontPx / 3);
        RoundFill(x0, y0, x1, y1, r, edge);
        RoundFill(x0 + 1, y0 + 1, x1 - 1, y1 - 1, r - 1, bg);
        g_Panels.push_back({ x0, y0, x1, y1, 235 });
    }
    // A card: no border, just a dark translucent slab. What the replay panels are built from - the
    // game underneath stays readable, which is the point of watching a replay.
    void Card(int x0, int y0, int x1, int y1, uint8_t alpha = 205, COLORREF bg = RGB(14, 10, 22))
    {
        Fill(x0, y0, x1, y1, bg);
        g_Panels.push_back({ x0, y0, x1, y1, alpha });
    }
    // One accent stripe, for the row the camera is on.
    void Accent(int x0, int y0, int x1, int y1, COLORREF c = RGB(214, 64, 160))
    {
        Fill(x0, y0, x1, y1, c);
        g_Panels.push_back({ x0, y0, x1, y1, 255 });
    }
    void Text(const std::wstring& t, int x0, int y0, int x1, int y1, HFONT f, COLORREF c, UINT fmt = DT_LEFT)
    {
        SelectObject(g_MemDC, f);
        SetTextColor(g_MemDC, c);
        RECT r = { x0, y0, x1, y1 };
        DrawTextW(g_MemDC, t.c_str(), -1, &r, fmt | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    }
    int TextWidth(const std::wstring& t, HFONT f)
    {
        SelectObject(g_MemDC, f);
        SIZE s{};
        GetTextExtentPoint32W(g_MemDC, t.c_str(), (int)t.size(), &s);
        return s.cx;
    }

    // ---- the replay panel's pieces: the launcher's look (rounded cards, pills, keycaps) -------------
    // Colours are the launcher's Theme.xaml brand palette, so a replay looks like part of the launcher.
    namespace Brand
    {
        constexpr COLORREF Card = RGB(0x16, 0x12, 0x1F), CardInner = RGB(0x11, 0x0E, 0x19), Stroke = RGB(0x27, 0x21, 0x35);
        constexpr COLORREF Accent = RGB(0x6A, 0x4F, 0xD6), AccentLight = RGB(0x9C, 0x8B, 0xE0), AccentDark = RGB(0x4C, 0x38, 0xA6);
        constexpr COLORREF RowSel = RGB(0x26, 0x1F, 0x3D), Cyan = RGB(0x22, 0xC7, 0xEE), Warn = RGB(0xF5, 0x9E, 0x0B);
        constexpr COLORREF Danger = RGB(0xEF, 0x44, 0x44), Text = RGB(0xEC, 0xEA, 0xF2), Muted = RGB(0xA9, 0xA4, 0xBE), Dim = RGB(0x73, 0x6E, 0x8A);
    }
    // A rounded rectangle, filled. The corners outside it stay untouched (transparent on the overlay).
    void RoundFill(int x0, int y0, int x1, int y1, int r, COLORREF c)
    {
        r = (std::min)(r, (std::min)((x1 - x0) / 2, (y1 - y0) / 2));
        for (int y = y0; y < y1; y++)
        {
            const int d = y - y0 < r ? r - (y - y0) : y1 - 1 - y < r ? r - (y1 - 1 - y) : 0;
            const int in = d > 0 ? r - (int)std::lround(std::sqrt((double)r * r - (double)(d - 0.5) * (d - 0.5))) : 0;
            Fill(x0 + in, y, x1 - in, y + 1, c);
        }
    }
    // A launcher card: rounded, a 1 px border, a little see-through so the match stays visible.
    void RoundCard(int x0, int y0, int x1, int y1, int r, uint8_t alpha = 228, COLORREF bg = Brand::Card, COLORREF edge = Brand::Stroke)
    {
        RoundFill(x0, y0, x1, y1, r, edge);
        RoundFill(x0 + 1, y0 + 1, x1 - 1, y1 - 1, (std::max)(0, r - 1), bg);
        g_Panels.push_back({ x0, y0, x1, y1, alpha });
    }
    // Left-to-right colour blend (the launcher's accent gradient).
    void GradFill(int x0, int y0, int x1, int y1, COLORREF a, COLORREF b)
    {
        const int w = (std::max)(1, x1 - x0);
        for (int x = x0; x < x1; x++)
        {
            const double t = (double)(x - x0) / w;
            const COLORREF c = RGB((int)(GetRValue(a) + (GetRValue(b) - GetRValue(a)) * t),
                (int)(GetGValue(a) + (GetGValue(b) - GetGValue(a)) * t), (int)(GetBValue(a) + (GetBValue(b) - GetBValue(a)) * t));
            Fill(x, y0, x + 1, y1, c);
        }
    }
    // A small rounded label ("REPLAY", "PAUSED", "BOT"). Returns its width; right = true grows leftwards from x.
    int Pill(const std::wstring& t, int x, int y, int h, HFONT f, COLORREF bg, COLORREF fg, bool right = false)
    {
        const int w = TextWidth(t, f) + h;
        const int x0 = right ? x - w : x;
        RoundFill(x0, y, x0 + w, y + h, h / 2, bg);
        g_Panels.push_back({ x0, y, x0 + w, y + h, 255 });
        Text(t, x0, y, x0 + w, y + h, f, fg, DT_CENTER);
        return w;
    }
    // A keyboard key, the way the launcher's Settings show them.
    void KeyCap(const std::wstring& t, int x1, int y, int h, HFONT f)
    {
        const int w = (std::max)(h, TextWidth(t, f) + h * 2 / 3), x0 = x1 - w;
        RoundFill(x0, y, x1, y + h, h / 4, Brand::Stroke);
        RoundFill(x0 + 1, y + 1, x1 - 1, y + h - 2, h / 4, Brand::CardInner);
        g_Panels.push_back({ x0, y, x1, y + h, 255 });
        Text(t, x0, y, x1, y + h - 1, f, Brand::Text, DT_CENTER);
    }
    // A segmented bar like the game's (filled part + dim rest).
    void Bar(int x0, int y0, int x1, int y1, float v, float m, COLORREF on, COLORREF off)
    {
        Fill(x0, y0, x1, y1, RGB(18, 14, 28));
        const float f = m > 0 ? (std::min)(1.f, (std::max)(0.f, v / m)) : 0.f;
        const int segs = 10, gap = 3, inner = (x1 - x0 - 4);
        for (int i = 0; i < segs; i++)
        {
            const int a = x0 + 2 + inner * i / segs, b = x0 + 2 + inner * (i + 1) / segs - gap;
            const float segStart = (float)i / segs, segEnd = (float)(i + 1) / segs;
            Fill(a, y0 + 3, b, y1 - 3, off);
            if (f > segStart)
            {
                const int fillTo = f >= segEnd ? b : a + (int)((b - a) * (f - segStart) * segs);
                Fill(a, y0 + 3, fillTo, y1 - 3, on);
            }
        }
    }

    void MakeFonts(int h)
    {
        const int px = (std::max)(12, h / 46);
        if (px == g_FontPx) return;
        g_FontPx = px;
        for (HFONT* f : { &g_FBig, &g_FMid, &g_FSmall, &g_FTime, &g_FTiny }) if (*f) DeleteObject(*f);
        auto mk = [](int size, int weight) { return CreateFontW(size, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI"); };
        g_FBig = mk(px * 13 / 10, FW_BOLD);
        g_FMid = mk(px, FW_BOLD);
        g_FSmall = mk(px * 8 / 10, FW_SEMIBOLD);
        g_FTime = mk(px * 17 / 10, FW_BOLD);
        g_FTiny = mk(px * 7 / 10, FW_BOLD);
    }

    void FixAlpha();
    void Render(const HudData& d, const std::vector<FeedLine>& feed, bool bannerOnly)
    {
        memset(g_Bits, 0, (size_t)g_W * g_H * 4);
        g_Panels.clear();
        SetBkMode(g_MemDC, TRANSPARENT);
        const int W = g_W, H = g_H, u = g_FontPx;   // u: one text line

        // Top centre: who is watched + the keys to change player. In a replay it says so, and lists the
        // replay's own keys - nothing else on screen tells the player that Space paused anything.
        {
            std::wstring rline, rkeys;
            { std::lock_guard<std::mutex> lk(g_Lock); rline = g_ReplayLine; rkeys = g_ReplayKeys; }
            bool panelUp = false;
            { std::lock_guard<std::mutex> lk(g_Lock); panelUp = g_Panel.on && !g_Panel.hidden; }
            // The panel already says which match, who is on camera and what the keys are - the old
            // centre banner on top of it was the same thing twice.
            const bool replay = !rline.empty() && !panelUp;
            if (!panelUp)
            {
                // Top left, as a launcher card - the top centre is the who's-talking list's (voice overlay),
                // and a banner there used to sit right on top of it.
                const int pad = u * 3 / 4, pillH = u, w = u * (replay ? 30 : 22), x = u, y = u;
                const int h = pad + u * 3 / 2 + u * 3 / 2 + pad / 2;
                RoundCard(x, y, x + w, y + h, u / 2);
                const int bw = Pill(replay ? L"REPLAY" : L"SPECTATING", x + pad, y + pad + (u * 3 / 2 - pillH) / 2, pillH, g_FTiny,
                                    RGB(0x6A, 0x4F, 0xD6), RGB(255, 255, 255));
                Text(replay ? rline : d.name, x + pad + bw + u / 2, y + pad, x + w - pad, y + pad + u * 3 / 2, g_FMid, RGB(0xEC, 0xEA, 0xF2));
                const int ky = y + pad + u * 3 / 2;
                if (replay)
                    Text(rkeys, x + pad, ky, x + w - pad, ky + u * 3 / 2, g_FSmall, RGB(0xA9, 0xA4, 0xBE));
                else
                {
                    // [<-] [->]  previous / next player
                    const int kh = u * 6 / 5, k0 = ky + (u * 3 / 2 - kh) / 2;
                    KeyCap(L"\x2190", x + pad + kh, k0, kh, g_FTiny);
                    KeyCap(L"\x2192", x + pad + kh * 2 + u / 4, k0, kh, g_FTiny);
                    Text(L"previous / next player", x + pad + kh * 2 + u * 3 / 4, ky, x + w - pad, ky + u * 3 / 2, g_FSmall,
                         RGB(0xA9, 0xA4, 0xBE));
                }
                g_SpecCardBottom = y + h;
            }
            else g_SpecCardBottom = 0;
        }
        // ---- the replay's own panel ------------------------------------------------------------
        // The launcher's look (Theme.xaml colours, rounded cards, pills, keycaps), and only what is worth
        // saying: the game underneath is the thing being watched. Drawn even while the game's own HUD is
        // up, because that HUD belongs to the player being watched and says nothing about the recording.
        {
            SpectatorHud::ReplayPanel rp;
            { std::lock_guard<std::mutex> lk(g_Lock); rp = g_Panel; }
            if (rp.on && !rp.hidden)
            {
                auto mmss = [](int sec) {
                    wchar_t b[16];
                    _snwprintf_s(b, 16, _TRUNCATE, L"%d:%02d", sec / 60, sec % 60);
                    return std::wstring(b);
                };
                const int pad = u * 3 / 4, radius = u / 2, pillH = u;

                // ---- match card: what this is, where it was played, which match, where playback is ----
                const int hx = u, hy = u, hw = u * 22;
                const int rowA = u * 3 / 2, rowB = u * 5 / 4, rowC = u * 5 / 4, rowD = u * 2;
                const bool where = !rp.region.empty() || !rp.server.empty();
                const int hh = pad + rowA + (where ? rowB : 0) + rowC + u / 2 + rowD + pad / 2;
                RoundCard(hx, hy, hx + hw, hy + hh, radius);
                int y = hy + pad;
                {
                    // REPLAY badge + mode on the left, the state pills on the right.
                    const int py = y + (rowA - pillH) / 2;
                    const int bw = Pill(L"REPLAY", hx + pad, py, pillH, g_FTiny, Brand::Accent, RGB(255, 255, 255));
                    int rx = hx + hw - pad;
                    if (rp.paused) rx -= Pill(L"PAUSED", rx, py, pillH, g_FTiny, RGB(0x4A, 0x33, 0x0B), Brand::Warn, true) + u / 4;
                    if (rp.speed > 1.01 || rp.speed < 0.99)
                    {
                        wchar_t sb[16];
                        _snwprintf_s(sb, 16, _TRUNCATE, L"%gx", std::round(rp.speed * 100) / 100);
                        rx -= Pill(sb, rx, py, pillH, g_FTiny, Brand::AccentDark, RGB(255, 255, 255), true) + u / 4;
                    }
                    if (rp.freeCam) rx -= Pill(L"FREE CAMERA", rx, py, pillH, g_FTiny, RGB(0x0B, 0x3A, 0x46), Brand::Cyan, true) + u / 4;
                    Text(rp.mode.empty() ? L"Match" : rp.mode, hx + pad + bw + u / 2, y, rx - u / 4, y + rowA, g_FMid, Brand::Text);
                    y += rowA;
                }
                if (where)
                {
                    // "Home  ·  Solos 1" - the region the players were on, then the server.
                    const std::wstring region = rp.region.empty() ? L"" : rp.region;
                    const int rw = region.empty() ? 0 : TextWidth(region, g_FSmall);
                    RoundFill(hx + pad, y + rowB / 2 - u / 8, hx + pad + u / 4, y + rowB / 2 + u / 8, u / 8, Brand::AccentLight);
                    g_Panels.push_back({ hx + pad, y + rowB / 2 - u / 8, hx + pad + u / 4, y + rowB / 2 + u / 8, 255 });
                    const int tx = hx + pad + u / 2;
                    if (rw) Text(region, tx, y, tx + rw + 2, y + rowB, g_FSmall, Brand::Text);
                    if (!rp.server.empty())
                        Text((rw ? L"  \x00b7  " : L"") + rp.server, tx + rw, y, hx + hw - pad, y + rowB, g_FSmall, Brand::Muted);
                    y += rowB;
                }
                {
                    // MATCH  3f2a9c1b8e42                        Oct 30, 7:38 AM
                    const int lw = TextWidth(L"MATCH", g_FTiny);
                    Text(L"MATCH", hx + pad, y, hx + pad + lw + 2, y + rowC, g_FTiny, Brand::Dim);
                    const int dw = rp.playedAt.empty() ? 0 : TextWidth(rp.playedAt, g_FSmall);
                    Text(rp.matchId.empty() ? L"not known" : rp.matchId, hx + pad + lw + u / 2, y, hx + hw - pad - dw - u / 2, y + rowC,
                         g_FSmall, Brand::Muted);
                    if (dw) Text(rp.playedAt, hx + hw - pad - dw, y, hx + hw - pad, y + rowC, g_FSmall, Brand::Dim, DT_RIGHT);
                    y += rowC;
                }
                Fill(hx + pad, y + u / 4, hx + hw - pad, y + u / 4 + 1, Brand::Stroke);
                y += u / 2;
                {
                    // The clock, large: where playback is, then how long the match is (when known).
                    const std::wstring pos = mmss(rp.posSec);
                    const int pw = TextWidth(pos, g_FTime);
                    Text(pos, hx + pad, y, hx + pad + pw + 2, y + rowD, g_FTime, Brand::Text);
                    Text(rp.lenSec > 0 ? L" / " + mmss(rp.lenSec) : L"  length not known yet", hx + pad + pw, y + u / 6, hx + hw - pad, y + rowD,
                         g_FSmall, Brand::Dim);
                }

                // ---- players: a window around whoever is on camera, not all of them --------------
                if (!rp.players.empty())
                {
                    const int n = (int)rp.players.size();
                    int cur = 0;
                    for (int i = 0; i < n; i++) if (rp.players[i].watched) { cur = i; break; }
                    const int maxRows = 9;
                    int first = 0, rows = n;
                    if (n > maxRows)
                    {
                        rows = maxRows;
                        first = cur - maxRows / 2;
                        if (first < 0) first = 0;
                        if (first + rows > n) first = n - rows;
                    }
                    const int row = u * 3 / 2, head = u * 3 / 2;
                    const int lx = u, ly = hy + hh + u / 2, lw = u * 22;
                    const int lh = pad / 2 + head + row * rows + (n > rows ? row : 0) + pad / 2;
                    RoundCard(lx, ly, lx + lw, ly + lh, radius);
                    {
                        const int hy0 = ly + pad / 2;
                        const int tw = TextWidth(L"PLAYERS", g_FTiny);
                        Text(L"PLAYERS", lx + pad, hy0, lx + pad + tw + 2, hy0 + head, g_FTiny, Brand::Dim);
                        Pill(std::to_wstring(n), lx + pad + tw + u / 2, hy0 + (head - pillH) / 2, pillH, g_FTiny, Brand::Stroke, Brand::Muted);
                    }
                    for (int i = 0; i < rows; i++)
                    {
                        const SpectatorHud::ReplayPlayer& pl = rp.players[first + i];
                        const int y0 = ly + pad / 2 + head + row * i;
                        if (pl.watched)
                        {
                            RoundFill(lx + u / 3, y0 + 1, lx + lw - u / 3, y0 + row - 1, u / 3, Brand::RowSel);
                            Fill(lx + u / 3, y0 + row / 4, lx + u / 3 + 3, y0 + row * 3 / 4, Brand::Accent);
                            g_Panels.push_back({ lx + u / 3, y0 + 1, lx + lw - u / 3, y0 + row - 1, 240 });
                        }
                        // Place (or list position) in a small rounded badge.
                        const int bs = u * 6 / 5, bx0 = lx + pad, by0 = y0 + (row - bs) / 2;
                        RoundFill(bx0, by0, bx0 + bs + u / 3, by0 + bs, u / 4, pl.watched ? Brand::Accent : Brand::CardInner);
                        g_Panels.push_back({ bx0, by0, bx0 + bs + u / 3, by0 + bs, 255 });
                        Text(std::to_wstring(pl.place > 0 ? pl.place : first + i + 1), bx0, by0, bx0 + bs + u / 3, by0 + bs, g_FTiny,
                             pl.watched ? RGB(255, 255, 255) : Brand::Muted, DT_CENTER);
                        // Tags on the right: BOT, OUT.
                        int rx = lx + lw - pad;
                        const int ty = y0 + (row - pillH * 4 / 5) / 2, th = pillH * 4 / 5;
                        if (pl.out) rx -= Pill(L"OUT", rx, ty, th, g_FTiny, RGB(0x3A, 0x16, 0x1C), RGB(0xF8, 0x8A, 0x8A), true) + u / 4;
                        if (pl.bot) rx -= Pill(L"BOT", rx, ty, th, g_FTiny, Brand::Stroke, Brand::Dim, true) + u / 4;
                        const int nx = bx0 + bs + u / 3 + u / 2;
                        Text(pl.name, nx, y0, rx - u / 4, y0 + row, pl.watched ? g_FMid : g_FSmall,
                             pl.watched ? Brand::Text : pl.out ? Brand::Dim : RGB(0xD4, 0xD0, 0xE2));
                    }
                    if (n > rows)
                    {
                        wchar_t more[48];
                        _snwprintf_s(more, 48, _TRUNCATE, L"%d more  \x00b7  E / Q to switch", n - rows);
                        Text(more, lx + pad, ly + pad / 2 + head + row * rows, lx + lw - pad, ly + pad / 2 + head + row * (rows + 1),
                             g_FSmall, Brand::Dim, DT_CENTER);
                    }
                }

                // ---- timeline --------------------------------------------------------------------
                {
                    const int bw = (W * 2) / 5, bx = (W - bw) / 2, ch = u * 2, cy = H - u - ch;
                    const int th = (std::max)(4, u / 4), ty = cy + (ch - th) / 2;
                    const int lab = u * 3;   // room for a clock either side of the bar
                    RoundCard(bx - lab - pad, cy, bx + bw + lab + pad, cy + ch, ch / 2, 215);
                    { std::lock_guard<std::mutex> lk(g_Lock); g_TlX = bx; g_TlY = ty - u / 2; g_TlW = bw; g_TlH = th + u; }
                    RoundFill(bx, ty, bx + bw, ty + th, th / 2, Brand::Stroke);
                    g_Panels.push_back({ bx, ty, bx + bw, ty + th, 255 });
                    Text(mmss(rp.posSec), bx - lab - pad / 2, cy, bx - u / 2, cy + ch, g_FSmall, Brand::Text, DT_RIGHT);
                    Text(rp.lenSec > 0 ? mmss(rp.lenSec) : L"--:--", bx + bw + u / 2, cy, bx + bw + lab + pad / 2, cy + ch, g_FSmall, Brand::Dim);
                    if (rp.lenSec > 0)
                    {
                        const int done = (int)((double)bw * rp.posSec / rp.lenSec);
                        const int fill = done < 0 ? 0 : done > bw ? bw : done;
                        if (fill > 0)
                        {
                            GradFill(bx, ty, bx + fill, ty + th, Brand::AccentLight, Brand::Accent);
                            g_Panels.push_back({ bx, ty, bx + fill, ty + th, 255 });
                        }
                        // The knob: a white dot with an accent ring.
                        const int kr = u * 2 / 5, kx = bx + fill, ky = ty + th / 2;
                        RoundFill(kx - kr - 2, ky - kr - 2, kx + kr + 2, ky + kr + 2, kr + 2, Brand::Accent);
                        RoundFill(kx - kr, ky - kr, kx + kr, ky + kr, kr, RGB(255, 255, 255));
                        g_Panels.push_back({ kx - kr - 2, ky - kr - 2, kx + kr + 2, ky + kr + 2, 255 });
                    }
                }

                // ---- controls: keycaps, and only until they have been read -----------------------
                if (rp.showKeys)
                {
                    // Esc is not listed: it is the game's own menu key and behaves exactly as it does
                    // in a live match - including its "Leave match", which is how a replay is left.
                    const wchar_t* rows[] = { L"Switch player", L"Free camera", L"Report", L"Pause", L"Seek", L"Hide HUD" };
                    const wchar_t* keys[] = { L"E / Q", L"C", L"R", L"Space", L"[  ]", L"H" };
                    const int n = 6, row = u * 3 / 2, head = u * 3 / 2;
                    const int cw = u * 14, cx = W - cw - u, ch = pad / 2 + head + row * n + pad / 2;
                    const int cy = H - u - u * 2 - u / 2 - ch;
                    RoundCard(cx, cy, cx + cw, cy + ch, radius);
                    Text(L"CONTROLS", cx + pad, cy + pad / 2, cx + cw - pad, cy + pad / 2 + head, g_FTiny, Brand::Dim);
                    for (int i = 0; i < n; i++)
                    {
                        const int y0 = cy + pad / 2 + head + row * i;
                        Text(rows[i], cx + pad, y0, cx + cw - u * 5, y0 + row, g_FSmall, RGB(0xD4, 0xD0, 0xE2));
                        KeyCap(keys[i], cx + cw - pad, y0 + (row - u * 6 / 5) / 2, u * 6 / 5, g_FTiny);
                    }
                }
            }
        }

        // Teammates of the watched player (team modes): name, health, down / KO'd, and teams left. Only in the
        // full overlay (fallback) - with the game's own HUD up, its teammate cards show them.
        if (!bannerOnly)
        {
            std::vector<Mate> mates; int teamsLeft;
            { std::lock_guard<std::mutex> lk(g_Lock); mates = g_Mates; teamsLeft = g_TeamsLeft; }
            if (!mates.empty())
            {
                // Under the spectate card, left column - the top centre stays clear for the voice overlay.
                const int w = u * 22, x = u, line = u * 3 / 2;
                int y = (g_SpecCardBottom ? g_SpecCardBottom : u / 2) + u / 2;
                PanelRect(x, y, x + w, y + line * (int)(mates.size() + 1) + 6);
                g_SpecCardBottom = y + line * (int)(mates.size() + 1) + 6;
                Text(L"TEAMMATES" + (teamsLeft > 0 ? L"   -   " + std::to_wstring(teamsLeft) + L" teams left" : std::wstring()),
                    x + 8, y + 2, x + w - 8, y + 2 + line, g_FSmall, RGB(170, 160, 196));
                y += line + 2;
                for (const Mate& m : mates)
                {
                    const bool out = m.st == 2 || m.st < 0, down = m.st == 1;
                    Text(m.name, x + 8, y, x + w / 2, y + line, g_FSmall, out ? RGB(110, 100, 136) : RGB(238, 234, 248));
                    if (out) Text(m.st < 0 ? L"left" : L"KO'D", x + w / 2, y, x + w - 8, y + line, g_FSmall, RGB(239, 68, 68), DT_RIGHT);
                    else
                    {
                        Bar(x + w / 2, y + 3, x + w - u * 4, y + line - 3, m.hp, m.hpm, down ? RGB(245, 158, 11) : RGB(132, 204, 22), RGB(40, 64, 30));
                        Text(down ? L"DOWN" : std::to_wstring((int)m.hp), x + w - u * 4 + 4, y, x + w - 8, y + line, g_FSmall,
                            down ? RGB(245, 158, 11) : RGB(190, 242, 100), DT_RIGHT);
                    }
                    y += line;
                }
            }
        }
        if (bannerOnly) { FixAlpha(); return; }   // the game's own HUD shows the rest
        // Top right: minimap (north up, centred on the player) with the storm, then the storm timer +
        // players left under it - like the game's.
        {
            const int R = u * 6, cx = W - R - u, cy = u / 2 + R;
            const float view = (std::max)(15000.f, (std::min)(60000.f, d.rr > 0 ? d.rr * 1.15f : 30000.f));   // world units across the radius
            const float s = R / view;
            auto toPx = [&](float wx, float wy, int& px, int& py) { px = cx + (int)((wy - d.y) * s); py = cy - (int)((wx - d.x) * s); };
            int rcx, rcy, ncx, ncy; toPx(d.rx, d.ry, rcx, rcy); toPx(d.nx, d.ny, ncx, ncy);
            const float rpx = d.rr * s, npx = d.nr * s;
            for (int yy = cy - R; yy <= cy + R; yy++)
                for (int xx = cx - R; xx <= cx + R; xx++)
                {
                    const int dx = xx - cx, dy = yy - cy;
                    const int d2 = dx * dx + dy * dy;
                    if (d2 > R * R) continue;
                    COLORREF c = RGB(28, 92, 112);                                     // island / sea (no map art)
                    if (d2 > (R - 3) * (R - 3)) c = RGB(0x6A, 0x4F, 0xD6);             // rim (launcher violet)
                    else if (d.hasMap && d.rr > 0)
                    {
                        const float ex = (float)(xx - rcx), ey = (float)(yy - rcy);
                        if (ex * ex + ey * ey > rpx * rpx) c = RGB(120, 40, 150);   // storm
                        const float qx = (float)(xx - ncx), qy = (float)(yy - ncy), q = sqrtf(qx * qx + qy * qy);
                        if (d.nr > 0 && d.phase != 3 && fabsf(q - npx) < 1.2f) c = RGB(255, 255, 255);   // next safe area
                    }
                    Fill(xx, yy, xx + 1, yy + 1, c);
                }
            // the player: a small arrow pointing where they face (yaw 0 = north = up)
            const float a = d.yaw * 3.14159265f / 180.f, fx = sinf(a), fy = -cosf(a);
            for (int i = -3; i <= 9; i++)
            {
                const int w = i < 0 ? 4 : (9 - i) / 2;
                for (int j = -w; j <= w; j++)
                {
                    const int px = cx + (int)(fx * i - fy * j), py = cy + (int)(fy * i + fx * j);
                    Fill(px, py, px + 2, py + 2, RGB(250, 204, 21));
                }
            }
            g_Panels.push_back({ cx - R, cy - R, cx + R + 1, cy + R + 1 });
            // corner cut-outs of that square stay transparent: the alpha pass below only turns drawn pixels opaque
            std::wstring storm;
            auto clock = [](float sec) { int s2 = (int)(sec + 0.5f); wchar_t b[16]; swprintf_s(b, L"%d:%02d", s2 / 60, s2 % 60); return std::wstring(b); };
            if (d.phase == 1) storm = L"Storm closes in " + clock(d.left);
            else if (d.phase == 2) storm = L"Storm closing " + clock(d.left);
            else if (d.phase == 3) storm = d.fin ? L"Final storm" : L"Storm still";
            const int ty = cy + R + 6, tw = R * 2 + u * 2, tx = W - u - tw + u;
            PanelRect(tx, ty, tx + tw, ty + u * 3 / 2);
            Text((storm.empty() ? L"" : storm + L"    ") + std::to_wstring(d.alive) + L" left", tx + 6, ty, tx + tw - 6, ty + u * 3 / 2, g_FSmall,
                d.phase == 2 ? RGB(232, 121, 249) : RGB(238, 234, 248), DT_CENTER);
        }
        // Top left, under the spectate card (and teammates): knockout feed (newest first).
        {
            int y = (g_SpecCardBottom ? g_SpecCardBottom : 0) + u / 2;
            for (const FeedLine& f : feed)
            {
                const int w = (std::min)(W / 2, (int)f.text.size() * u * 6 / 10 + u * 2);
                PanelRect(u, y, u + w, y + u * 3 / 2, RGB(0x11, 0x0E, 0x19), RGB(0x27, 0x21, 0x35));
                Text(f.text, u + u / 2, y, u + w - u / 3, y + u * 3 / 2, g_FSmall, RGB(238, 234, 248));
                y += u * 3 / 2 + 4;
            }
        }
        // Bottom left: superstar + stamina + health, item slots above.
        const int bx = u * 3, bw = (std::min)(W / 2 - bx, u * 22), barH = u * 3 / 2;
        int y = H - u * 2 - barH;
        {
            const int panelTop = y - barH * 2 - u * 2 - 8;
            PanelRect(bx - u / 2, panelTop, bx + bw + u / 2, H - u);
            // status line
            std::wstring status = d.dead ? L"KO'D" : d.dbno ? L"KNOCKED DOWN" : d.star ? L"SUPERSTAR" : (L"Perk level " + std::to_wstring(d.perkLvl));
            COLORREF sc = d.dead ? RGB(239, 68, 68) : d.dbno ? RGB(245, 158, 11) : d.star ? RGB(244, 114, 182) : RGB(170, 160, 196);
            if (!d.ring && !d.dead) { status += L"  -  OUTSIDE THE SAFE AREA"; sc = d.dbno ? sc : RGB(192, 132, 252); }
            Text(status, bx, panelTop + 4, bx + bw - u * 11, panelTop + 4 + u * 3 / 2, g_FMid, sc);
            Text(L"Arms " + std::to_wstring(d.arms) + L"   Core " + std::to_wstring(d.core) + L"   Legs " + std::to_wstring(d.legs),
                bx + bw - u * 11, panelTop + 4, bx + bw, panelTop + 4 + u * 3 / 2, g_FSmall, RGB(125, 211, 252), DT_RIGHT);
            // fame (superstar meter)
            const int fy = panelTop + 4 + u * 3 / 2 + 2;
            Bar(bx, fy, bx + bw, fy + u * 2 / 3 + 4, d.fame, d.famem, d.star ? RGB(244, 114, 182) : RGB(103, 180, 255), RGB(44, 40, 66));
            // stamina
            int ry = fy + u * 2 / 3 + 10;
            Bar(bx, ry, bx + bw - u * 6, ry + barH, d.st, d.stm, RGB(251, 191, 36), RGB(70, 56, 34));
            Text(std::to_wstring((int)d.st) + L"/" + std::to_wstring((int)d.stm), bx + bw - u * 6 + 6, ry, bx + bw, ry + barH, g_FMid, RGB(253, 224, 140));
            // health
            ry += barH + 6;
            Bar(bx, ry, bx + bw - u * 6, ry + barH, d.hp, d.hpm, RGB(132, 204, 22), RGB(40, 64, 30));
            Text(std::to_wstring((int)d.hp) + L"/" + std::to_wstring((int)d.hpm), bx + bw - u * 6 + 6, ry, bx + bw, ry + barH, g_FMid, RGB(190, 242, 100));

            // item slots (4) above the panel; the one in hand highlighted
            const int sw = (bw - 3 * 8) / 4, sh = u * 3, sy = panelTop - sh - 10;
            const std::wstring hand = Pretty(d.hand);
            bool handShown = false;
            for (int i = 0; i < 4; i++)
            {
                const int sx = bx + i * (sw + 8);
                const std::wstring item = Pretty(d.slot[i]);
                const bool inHand = !item.empty() && item == hand;
                handShown |= inHand;
                PanelRect(sx, sy, sx + sw, sy + sh, inHand ? RGB(0x26, 0x1F, 0x3D) : RGB(0x16, 0x12, 0x1F), inHand ? RGB(0x9C, 0x8B, 0xE0) : RGB(0x27, 0x21, 0x35));
                Text(item.empty() ? L"empty" : item, sx + 6, sy + 2, sx + sw - 6, sy + sh * 6 / 10, g_FSmall, item.empty() ? RGB(110, 100, 136) : RGB(238, 234, 248), DT_CENTER);
                if (!item.empty() && d.dur[i] > 0)
                    Text(std::to_wstring(d.dur[i]), sx + 6, sy + sh * 5 / 10, sx + sw - 6, sy + sh - 2, g_FSmall, RGB(170, 160, 196), DT_CENTER);
            }
            // in hand (an item picked up but not in a slot - a thrown object, a prop)
            if (!hand.empty() && !handShown)
            {
                const int hy = sy - u * 3 / 2 - 8;
                PanelRect(bx, hy, bx + bw, hy + u * 3 / 2, RGB(0x26, 0x1F, 0x3D), RGB(0x9C, 0x8B, 0xE0));
                Text(L"In hand: " + hand, bx + 8, hy, bx + bw - 8, hy + u * 3 / 2, g_FSmall, RGB(253, 230, 138));
            }
        }
        // Bottom right: special moves / perks card.
        {
            const int line = u * 3 / 2, cw = u * 14, np = (std::max)(1, (int)d.perks.size());
            const int ch = line * (2 + 2) + line * np + 8, cx = W - cw - u * 2, cy = H - u - ch;
            PanelRect(cx, cy, cx + cw, cy + ch);
            int ly = cy + 2;
            Text(L"Special moves (magazines)", cx + 8, ly, cx + cw - 8, ly + line, g_FSmall, RGB(170, 160, 196)); ly += line;
            static const COLORREF tierColor[4] = { RGB(110, 100, 136), RGB(134, 239, 172), RGB(96, 165, 250), RGB(232, 121, 249) };
            for (int i = 0; i < 2; i++)
            {
                const std::wstring m = Pretty(d.special[i]);
                const int t = (std::min)(3, (std::max)(0, d.specialTier[i]));
                Text(m.empty() ? L"empty" : (m + L"   Tier " + std::to_wstring(t)), cx + 8, ly, cx + cw - 8, ly + line, g_FMid, m.empty() ? tierColor[0] : tierColor[t]);
                ly += line;
            }
            Text(L"Perks", cx + 8, ly, cx + cw - 8, ly + line, g_FSmall, RGB(170, 160, 196)); ly += line;
            if (d.perks.empty())
                Text(L"none yet", cx + 8, ly, cx + cw - 8, ly + line, g_FMid, RGB(110, 100, 136));
            for (int i = 0; i < (int)d.perks.size(); i++)
                Text(Pretty(d.perks[i]), cx + 8, ly + i * line, cx + cw - 8, ly + (i + 1) * line, g_FMid, RGB(253, 224, 140));
        }

        FixAlpha();
    }
    // GDI text leaves alpha 0: every panel pixel opaque (a pixel nothing was drawn on stays clear).
    void FixAlpha()
    {
        for (const Panel& p : g_Panels)
            for (int yy = (std::max)(0, p.y0); yy < (std::min)(g_H, p.y1); yy++)
            {
                uint8_t* px = (uint8_t*)g_Bits + ((size_t)yy * g_W + (std::max)(0, p.x0)) * 4;
                for (int x = (std::max)(0, p.x0); x < (std::min)(g_W, p.x1); x++, px += 4)
                    if (px[0] | px[1] | px[2] | px[3]) px[3] = p.a;
            }
    }

    HWND GameWindow()
    {
        struct Ctx { HWND best; LONG area; } ctx{ nullptr, 0 };
        EnumWindows([](HWND h, LPARAM l) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(l);
            DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
            if (pid != GetCurrentProcessId() || h == g_Wnd || !IsWindowVisible(h)) return TRUE;
            wchar_t cls[64]; GetClassNameW(h, cls, 64);
            if (wcscmp(cls, L"UnrealWindow") != 0) return TRUE;
            RECT r; if (!GetWindowRect(h, &r)) return TRUE;
            const LONG a = (r.right - r.left) * (r.bottom - r.top);
            if (a > c->area) { c->area = a; c->best = h; }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));
        return ctx.best;
    }

    bool EnsureDib(int w, int h)
    {
        if (w == g_W && h == g_H && g_Dib) return true;
        if (g_Dib) { DeleteObject(g_Dib); g_Dib = nullptr; }
        HDC screen = GetDC(nullptr);
        BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        g_Dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &g_Bits, nullptr, 0);
        ReleaseDC(nullptr, screen);
        if (!g_Dib) { g_W = g_H = 0; return false; }
        SelectObject(g_MemDC, g_Dib);
        g_W = w; g_H = h;
        MakeFonts(h);
        return true;
    }

    void UiThread()
    {
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"RVSpectatorHud";
        RegisterClassW(&wc);
        g_Wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            wc.lpszClassName, L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, wc.hInstance, nullptr);
        if (!g_Wnd) { RVLog::Line("SPECHUD", "window could not be created"); return; }
        HDC screen = GetDC(nullptr);
        g_MemDC = CreateCompatibleDC(screen);
        ReleaseDC(nullptr, screen);
        RVLog::Line("SPECHUD", "spectator HUD started");
        bool shown = false;
        MSG msg;
        for (;;)
        {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
            HudData d;
            std::vector<FeedLine> feed;
            bool fresh, dirty;
            {
                std::lock_guard<std::mutex> lk(g_Lock);
                const ULONGLONG now = GetTickCount64();
                // A replay keeps the overlay up by itself: no server is sending HUD lines.
                fresh = (g_HaveAt && now - g_HaveAt < kStaleMs) || (g_ReplayAt && now - g_ReplayAt < kStaleMs);
                if (g_ReplayAt && now - g_ReplayAt >= kStaleMs && !g_ReplayLine.empty())
                { g_ReplayLine.clear(); g_ReplayKeys.clear(); g_ReplayAt = 0; g_Dirty = true; }
                while (!g_Feed.empty() && now - g_Feed.front().at > kFeedMs) { g_Feed.pop_front(); g_Dirty = true; }
                dirty = g_Dirty; g_Dirty = false;
                d = g_Data;
                for (auto it = g_Feed.rbegin(); it != g_Feed.rend() && feed.size() < 6; ++it) feed.push_back(*it);
            }
            bool replayUp;
            { std::lock_guard<std::mutex> lk(g_Lock); replayUp = !g_ReplayLine.empty(); }
            // A replay has the game's own HUD up for whoever is on camera, so only the banner is drawn.
            const bool bannerOnly = g_RealHud.load() || replayUp;
            static bool s_WasBanner = false;
            if (bannerOnly != s_WasBanner) { s_WasBanner = bannerOnly; dirty = true; }
            HWND game = fresh ? GameWindow() : nullptr;
            RECT cr{};
            POINT org{ 0, 0 };
            // Up while we spectate and the game is the window in front - hidden while the player is in another
            // window (alt-tab) or the game is minimised; "on top" is re-asserted with every redraw (twice a
            // second) so a fullscreen game can't push it behind. Follows the game window: windowed, resized, fullscreen.
            const bool want = game && GameHasFocus() && !IsIconic(game) && GetClientRect(game, &cr)
                && ClientToScreen(game, &org) && cr.right > 200 && cr.bottom > 200;
            if (!want)
            {
                if (shown) { ShowWindow(g_Wnd, SW_HIDE); shown = false; }
            }
            else
            {
                static ULONGLONG s_LastDraw = 0;
                const ULONGLONG now = GetTickCount64();
                static POINT s_Org{ -99999, -99999 };
                const bool resized = cr.right != g_W || cr.bottom != g_H;
                const bool moved = org.x != s_Org.x || org.y != s_Org.y;
                s_Org = org;
                if (EnsureDib(cr.right, cr.bottom) && (dirty || resized || moved || !shown || now - s_LastDraw > 500))
                {
                    s_LastDraw = now;
                    Render(d, feed, bannerOnly);
                    SIZE sz = { g_W, g_H };
                    POINT src = { 0, 0 };
                    BLENDFUNCTION bf{}; bf.BlendOp = AC_SRC_OVER; bf.SourceConstantAlpha = 255; bf.AlphaFormat = AC_SRC_ALPHA;
                    SetWindowPos(g_Wnd, HWND_TOPMOST, org.x, org.y, g_W, g_H, SWP_NOACTIVATE | SWP_NOOWNERZORDER);
                    UpdateLayeredWindow(g_Wnd, nullptr, &org, &sz, g_MemDC, &src, 0, &bf, ULW_ALPHA);
                    if (!shown) { ShowWindow(g_Wnd, SW_SHOWNOACTIVATE); shown = true; }
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(shown ? 50 : 250));
        }
    }

    std::vector<std::string> Split(const std::string& s, char sep)
    {
        std::vector<std::string> out;
        size_t a = 0;
        for (;;)
        {
            const size_t b = s.find(sep, a);
            out.push_back(s.substr(a, b == std::string::npos ? std::string::npos : b - a));
            if (b == std::string::npos) break;
            a = b + 1;
        }
        return out;
    }
}

void SpectatorHud::SetRealHud(bool on) { g_RealHud = on; }

bool SpectatorHud::ReplayTimelineHit(int x, int y, double* frac)
{
    std::lock_guard<std::mutex> lk(g_Lock);
    if (!g_Panel.on || g_Panel.hidden || g_TlW <= 0) return false;
    // A little taller than it is drawn, because aiming at a three-pixel bar with a mouse is unkind.
    if (x < g_TlX || x > g_TlX + g_TlW || y < g_TlY - 6 || y > g_TlY + g_TlH + 6) return false;
    if (frac)
    {
        double f = (double)(x - g_TlX) / (double)g_TlW;
        if (f < 0) f = 0;
        if (f > 1) f = 1;
        *frac = f;
    }
    return true;
}

void SpectatorHud::SetReplayPanel(const SpectatorHud::ReplayPanel& p)
{
    {
        std::lock_guard<std::mutex> lk(g_Lock);
        g_Panel = p;
        g_Dirty = true;
    }
    // The panel alone keeps the overlay alive, so a replay that never gets a banner still draws.
    if (p.on) g_ReplayAt = GetTickCount64();
    if (!g_Started.exchange(true)) std::thread(UiThread).detach();
}

void SpectatorHud::SetReplay(const std::wstring& line, const std::wstring& keys)
{
    std::lock_guard<std::mutex> lk(g_Lock);
    if (line.empty())
    {
        if (!g_ReplayLine.empty()) { g_ReplayLine.clear(); g_ReplayKeys.clear(); g_ReplayAt = 0; g_Dirty = true; }
        return;
    }
    if (line != g_ReplayLine || keys != g_ReplayKeys) { g_ReplayLine = line; g_ReplayKeys = keys; g_Dirty = true; }
    g_ReplayAt = GetTickCount64();
}

void SpectatorHud::OnLine(const std::string& line)
{
    const std::vector<std::string> f = Split(line, '|');
    if (f.size() < 3 || f[0] != "RVSPEC") return;
    if (f[1] == "T")
    {
        // T|teamsLeft|name,hp,hpm,st;...
        std::vector<Mate> mates;
        if (f.size() >= 4)
            for (const std::string& e : Split(f[3], ';'))
            {
                const auto p = Split(e, ',');
                if (p.size() < 4 || p[0].empty()) continue;
                Mate m; m.name = Widen(p[0]); m.hp = (float)atof(p[1].c_str()); m.hpm = (float)atof(p[2].c_str()); m.st = atoi(p[3].c_str());
                mates.push_back(m);
            }
        std::lock_guard<std::mutex> lk(g_Lock);
        const bool changed = mates.size() != g_Mates.size() || g_TeamsLeft != atoi(f[2].c_str()) ||
            !std::equal(mates.begin(), mates.end(), g_Mates.begin(), [](const Mate& a, const Mate& b) { return a.name == b.name && (int)a.hp == (int)b.hp && a.st == b.st; });
        g_Mates = mates; g_TeamsLeft = atoi(f[2].c_str());
        if (changed) g_Dirty = true;
        return;
    }
    if (f[1] == "F")
    {
        std::lock_guard<std::mutex> lk(g_Lock);
        g_Feed.push_back({ Widen(f[2]), GetTickCount64() });
        while (g_Feed.size() > 12) g_Feed.pop_front();
        g_Dirty = true;
    }
    else if (f[1] == "H" && f.size() >= 25)
    {
        // H|name|hp|hpm|st|stm|fame|famem|star|perkLvl|dbno|dead|ring|hand|s1|d1|s2|d2|s3|d3|s4|d4|perks|alive
        HudData d;
        d.name = Widen(f[2]);
        d.hp = (float)atof(f[3].c_str()); d.hpm = (float)atof(f[4].c_str());
        d.st = (float)atof(f[5].c_str()); d.stm = (float)atof(f[6].c_str());
        d.fame = (float)atof(f[7].c_str()); d.famem = (float)atof(f[8].c_str());
        d.star = f[9] == "1"; d.perkLvl = atoi(f[10].c_str()); d.dbno = f[11] == "1"; d.dead = f[12] == "1"; d.ring = f[13] != "0";
        d.hand = Widen(f[14]);
        for (int i = 0; i < 4; i++) { d.slot[i] = Widen(f[15 + i * 2]); d.dur[i] = atoi(f[16 + i * 2].c_str()); }
        for (const std::string& p : Split(f[23], ';')) if (!p.empty()) d.perks.push_back(Widen(p));
        d.alive = atoi(f[24].c_str());
        if (f.size() >= 32)
        {
            d.arms = atoi(f[25].c_str()); d.core = atoi(f[26].c_str()); d.legs = atoi(f[27].c_str());
            for (int i = 0; i < 2; i++) { d.special[i] = Widen(f[28 + i * 2]); d.specialTier[i] = atoi(f[29 + i * 2].c_str()); }
        }
        if (f.size() >= 44)
        {
            auto F = [&](int i) { return (float)atof(f[i].c_str()); };
            d.hasMap = true;
            d.x = F(32); d.y = F(33); d.yaw = F(34);
            d.rx = F(35); d.ry = F(36); d.rr = F(37); d.nx = F(38); d.ny = F(39); d.nr = F(40);
            d.phase = atoi(f[41].c_str()); d.left = F(42); d.fin = f[43] == "1";
        }
        std::lock_guard<std::mutex> lk(g_Lock);
        g_Data = d;
        g_HaveAt = GetTickCount64();
        g_Dirty = true;
    }
    else return;
    if (!g_Started.exchange(true)) std::thread(UiThread).detach();
}
