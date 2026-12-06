// Notice.cpp - see Notice.h.
//
// UI: a WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_NOACTIVATE popup drawn into a 32-bit DIB and pushed with
// UpdateLayeredWindow - fully opaque panel, so GDI's anti-aliased text needs no alpha blend (same
// recipe as TextChat.cpp). Its own thread, created on the first notice. A click closes it.
#include "pch.h"
#include "Notice.h"
#include "Logger.h"
#include "GameFocus.h"
#include "Voice.h"           // VoiceConfig: where "Don't show again" is kept
#include <windows.h>
#include <atomic>
#include <mutex>
#include <thread>
#include <chrono>
#include <algorithm>
#include <unordered_set>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#undef min
#undef max

namespace
{
    constexpr int kW = 640;                 // panel width
    constexpr int kMaxH = 360;              // DIB height (the panel uses what it needs)
    constexpr int kPad = 22;
    constexpr ULONGLONG kShowMs = 20000;    // auto-close
    constexpr ULONGLONG kSameTextMs = 10000;   // the kick RPC + the launcher's copy of the same removal

    std::mutex g_Lock;                      // guards the pending notice and the dedupe state below
    std::wstring g_Title, g_Text;
    std::atomic<bool> g_Pending{ false };
    std::wstring g_LastText;
    ULONGLONG g_LastAt = 0;
    std::unordered_set<std::string> g_SeenIds;
    bool g_LastHadId = false;

    std::atomic<bool> g_Started{ false };
    HWND g_Wnd = nullptr;
    HDC g_MemDC = nullptr;
    HBITMAP g_Dib = nullptr;
    void* g_Bits = nullptr;
    HFONT g_FontTitle = nullptr, g_FontBody = nullptr, g_FontHint = nullptr;
    std::atomic<bool> g_Dismissed{ false };
    // A hint (ShowHint) instead of moderation news: the launcher's violet, and two buttons - "Got it" and
    // "Don't show again", which saves g_HintKey so it never comes back. Read on the UI thread only.
    std::string g_HintKey, g_PendingHintKey;
    RECT g_BtnOk{}, g_BtnNever{};
    std::atomic<bool> g_Never{ false };

    void Fill(int x0, int y0, int x1, int y1, COLORREF c)
    {
        for (int y = (std::max)(0, y0); y < (std::min)(kMaxH, y1); y++)
        {
            uint8_t* px = (uint8_t*)g_Bits + (size_t)y * kW * 4 + (size_t)(std::max)(0, x0) * 4;
            for (int x = (std::max)(0, x0); x < (std::min)(kW, x1); x++, px += 4)
            { px[0] = GetBValue(c); px[1] = GetGValue(c); px[2] = GetRValue(c); px[3] = 255; }
        }
    }

    // Draws the panel; returns its height.
    int Render(const std::wstring& title, const std::wstring& text)
    {
        const bool hint = !g_HintKey.empty();
        memset(g_Bits, 0, (size_t)kW * kMaxH * 4);
        SetBkMode(g_MemDC, TRANSPARENT);
        // measure the wrapped body
        SelectObject(g_MemDC, g_FontBody);
        RECT m = { 0, 0, kW - 2 * kPad, 0 };
        DrawTextW(g_MemDC, text.c_str(), -1, &m, DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
        const int bodyH = (std::min)((int)(m.bottom - m.top), kMaxH - 120);
        const int btnH = 36;
        const int h = kPad + 30 + 10 + bodyH + 14 + (hint ? btnH : 18) + kPad;

        // Hints wear the launcher's colours (Theme.xaml); moderation news keeps its red edge.
        const COLORREF edge = hint ? RGB(0x27, 0x21, 0x35) : RGB(60, 44, 84);
        Fill(0, 0, kW, h, hint ? RGB(0x16, 0x12, 0x1F) : RGB(24, 17, 36));    // panel
        Fill(0, 0, kW, 4, hint ? RGB(0x6A, 0x4F, 0xD6) : RGB(214, 64, 96));   // top edge
        Fill(0, h - 1, kW, h, edge);
        Fill(0, 0, 1, h, edge);
        Fill(kW - 1, 0, kW, h, edge);

        RECT r = { kPad, kPad, kW - kPad, kPad + 30 };
        SelectObject(g_MemDC, g_FontTitle);
        SetTextColor(g_MemDC, RGB(255, 214, 222));
        DrawTextW(g_MemDC, (hint ? title : L"\x26A0  " + title).c_str(), -1, &r, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

        r = { kPad, kPad + 40, kW - kPad, kPad + 40 + bodyH };
        SelectObject(g_MemDC, g_FontBody);
        SetTextColor(g_MemDC, RGB(238, 234, 248));
        DrawTextW(g_MemDC, text.c_str(), -1, &r, DT_WORDBREAK | DT_NOPREFIX | DT_END_ELLIPSIS);

        if (hint)
        {
            // [ Got it ]  [ Don't show again ] - right-aligned, the way the launcher's dialogs are.
            const int y0 = h - kPad - btnH;
            g_BtnNever = { kW - kPad - 190, y0, kW - kPad, y0 + btnH };
            g_BtnOk = { g_BtnNever.left - 12 - 120, y0, g_BtnNever.left - 12, y0 + btnH };
            Fill(g_BtnOk.left, g_BtnOk.top, g_BtnOk.right, g_BtnOk.bottom, RGB(0x6A, 0x4F, 0xD6));
            Fill(g_BtnNever.left, g_BtnNever.top, g_BtnNever.right, g_BtnNever.bottom, RGB(0x27, 0x21, 0x35));
            Fill(g_BtnNever.left + 1, g_BtnNever.top + 1, g_BtnNever.right - 1, g_BtnNever.bottom - 1, RGB(0x11, 0x0E, 0x19));
            SelectObject(g_MemDC, g_FontBody);
            SetTextColor(g_MemDC, RGB(255, 255, 255));
            DrawTextW(g_MemDC, L"Got it", -1, &g_BtnOk, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SetTextColor(g_MemDC, RGB(0xEC, 0xEA, 0xF2));
            DrawTextW(g_MemDC, L"Don't show again", -1, &g_BtnNever, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }
        else
        {
            g_BtnOk = g_BtnNever = RECT{};
            r = { kPad, h - kPad - 18, kW - kPad, h - kPad };
            SelectObject(g_MemDC, g_FontHint);
            SetTextColor(g_MemDC, RGB(150, 142, 172));
            DrawTextW(g_MemDC, L"Click to close", -1, &r,
                DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        }
        // GDI text keeps alpha 0 on some drivers: make every drawn pixel opaque
        for (int y = 0; y < h; y++)
        {
            uint8_t* px = (uint8_t*)g_Bits + (size_t)y * kW * 4;
            for (int x = 0; x < kW; x++, px += 4) px[3] = 255;
        }
        return h;
    }

    // The game's main window (largest visible top-level window of this process).
    HWND GameWindow()
    {
        struct Ctx { HWND best; LONG area; } ctx{ nullptr, 0 };
        EnumWindows([](HWND h, LPARAM l) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(l);
            DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
            if (pid != GetCurrentProcessId() || h == g_Wnd || !IsWindowVisible(h)) return TRUE;
            RECT r; if (!GetWindowRect(h, &r)) return TRUE;
            const LONG a = (r.right - r.left) * (r.bottom - r.top);
            if (a > c->area) { c->area = a; c->best = h; }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));
        return ctx.best;
    }

    void Present(int h)
    {
        RECT gr{};
        HWND game = GameWindow();
        if (!game || !GetWindowRect(game, &gr)) GetWindowRect(GetDesktopWindow(), &gr);
        POINT dst = { gr.left + ((gr.right - gr.left) - kW) / 2, gr.top + (std::max)(60L, (gr.bottom - gr.top) / 6) };
        SIZE sz = { kW, h };
        POINT src = { 0, 0 };
        BLENDFUNCTION bf{}; bf.BlendOp = AC_SRC_OVER; bf.SourceConstantAlpha = 255; bf.AlphaFormat = AC_SRC_ALPHA;
        SetWindowPos(g_Wnd, HWND_TOPMOST, dst.x, dst.y, kW, h, SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        UpdateLayeredWindow(g_Wnd, nullptr, &dst, &sz, g_MemDC, &src, 0, &bf, ULW_ALPHA);
    }

    LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
    {
        if (m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN)
        {
            // A hint closes only from its buttons (a stray click on the text should not lose it);
            // everything else closes on any click, as it always did.
            if (g_BtnOk.right > g_BtnOk.left)
            {
                const POINT p{ (short)LOWORD(l), (short)HIWORD(l) };
                if (PtInRect(&g_BtnNever, p)) { g_Never = true; g_Dismissed = true; }
                else if (PtInRect(&g_BtnOk, p)) g_Dismissed = true;
                return 0;
            }
            g_Dismissed = true;
            return 0;
        }
        if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        return DefWindowProcW(h, m, w, l);
    }

    void UiThread()
    {
        WNDCLASSW wc{};
        wc.lpfnWndProc = WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"RVNotice";
        wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        RegisterClassW(&wc);
        g_Wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            wc.lpszClassName, L"", WS_POPUP, 0, 0, kW, 100, nullptr, nullptr, wc.hInstance, nullptr);
        if (!g_Wnd) { RVLog::Line("NOTICE", "window could not be created"); return; }
        HDC screen = GetDC(nullptr);
        g_MemDC = CreateCompatibleDC(screen);
        BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = kW; bi.bmiHeader.biHeight = -kMaxH;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        g_Dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &g_Bits, nullptr, 0);
        SelectObject(g_MemDC, g_Dib);
        ReleaseDC(nullptr, screen);
        g_FontTitle = CreateFontW(26, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        g_FontBody = CreateFontW(19, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        g_FontHint = CreateFontW(15, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");

        std::wstring title, text;
        ULONGLONG shownAt = 0;
        int h = 0;
        MSG msg;
        for (;;)
        {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
            if (g_Pending.exchange(false))
            {
                { std::lock_guard<std::mutex> lk(g_Lock); title = g_Title; text = g_Text; g_HintKey = g_PendingHintKey; g_PendingHintKey.clear(); }
                h = Render(title, text);
                shownAt = GetTickCount64();
                g_Dismissed = false;
                g_Never = false;
                Present(h);
                ShowWindow(g_Wnd, SW_SHOWNOACTIVATE);
            }
            // Another window in front (alt-tab): the notice waits hidden - its time doesn't run - and shows
            // again when the player is back in the game, so a message from the team isn't missed.
            static bool s_Away = false;
            if (shownAt && !g_Dismissed && !GameHasFocus())
            {
                if (!s_Away) { s_Away = true; ShowWindow(g_Wnd, SW_HIDE); }
                shownAt += 150;   // the loop sleeps 150 ms while away (below)
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                continue;
            }
            if (s_Away) { s_Away = false; if (shownAt) { Present(h); ShowWindow(g_Wnd, SW_SHOWNOACTIVATE); } }
            if (shownAt && (g_Dismissed || GetTickCount64() - shownAt > (g_HintKey.empty() ? kShowMs : kShowMs * 2)))
            {
                ShowWindow(g_Wnd, SW_HIDE);
                shownAt = 0;
                if (g_Never.exchange(false) && !g_HintKey.empty())
                {
                    VoiceConfig::WriteLine(g_HintKey, "1");
                    RVLog::Line("NOTICE", "hint '" + g_HintKey + "' - the player chose not to see it again");
                }
                g_HintKey.clear();
            }
            else if (shownAt)
            {
                static ULONGLONG s_LastPos = 0;
                if (GetTickCount64() - s_LastPos > 1000) { s_LastPos = GetTickCount64(); Present(h); }   // follow the game window, stay on top
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(shownAt ? 50 : 150));
        }
    }

    std::string Narrow(const std::wstring& w)
    {
        std::string s;
        for (wchar_t c : w) s += (c >= 32 && c < 127) ? (char)c : '?';
        return s;
    }
}

void Notice::Show(const std::wstring& title, const std::wstring& text, const std::string& id)
{
    if (text.empty()) return;
    {
        std::lock_guard<std::mutex> lk(g_Lock);
        const ULONGLONG now = GetTickCount64();
        if (!id.empty() && !g_SeenIds.insert(id).second) return;            // this notice was already shown
        // Same removal from a second source: the kick RPC carries no id, the launcher's copy does. Two
        // notices that BOTH have ids are two actions (a message sent twice) - both show.
        if (text == g_LastText && now - g_LastAt < kSameTextMs && (id.empty() || !g_LastHadId)) return;
        g_LastText = text; g_LastAt = now; g_LastHadId = !id.empty();
        g_Title = title; g_Text = text;
        // Only a hint's own id carries its buttons - news that replaces it before it shows does not.
        g_PendingHintKey = id.rfind("hint:", 0) == 0 ? id.substr(5) : std::string();
    }
    RVLog::Line("NOTICE", Narrow(title) + ": " + Narrow(text));
    g_Pending = true;
    if (!g_Started.exchange(true)) std::thread(UiThread).detach();
}

void Notice::ShowHint(const std::wstring& title, const std::wstring& text, const std::string& key)
{
    if (key.empty() || text.empty()) return;
    if (VoiceConfig::ReadLine(key, "0") == "1") return;   // they chose "Don't show again"
    Show(title, text, "hint:" + key);   // once per game session at most (the id), buttons from the id
}

void Notice::ShowReason(const std::wstring& text, const std::wstring& givenTitle, const std::string& id)
{
    if (!givenTitle.empty()) { Show(givenTitle, text, id); return; }
    std::wstring low = text;
    for (auto& c : low) c = (wchar_t)towlower(c);
    const wchar_t* title = low.find(L"banned") != std::wstring::npos ? L"Your account is banned"
        : (low.find(L"timed out") != std::wstring::npos || low.find(L"timeout") != std::wstring::npos) ? L"You're timed out"
        : (low.find(L"username") != std::wstring::npos && low.find(L"inappropriate") != std::wstring::npos) ? L"Change your username to play"
        : L"Removed from the match";
    Show(title, text, id);
}
