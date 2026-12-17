#include "pch.h"
#include "VoiceControls.h"
#include "VoiceMuteModel.h"
#include "Voice.h"
#include "Bridge.h"
#include "TextChat.h"
#include "GameFocus.h"
#include "Logger.h"
#include <objidl.h>
#include <gdiplus.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <fstream>
#include <mutex>
#include <thread>
#undef min
#undef max
#pragma comment(lib, "gdiplus.lib")

namespace {
using namespace VoiceMuteModel;
using VoiceControls::Peer;
std::mutex stateMx, queueMx, peersMx, padMx;
State state;
std::vector<Peer> peers;
ULONGLONG peersAt = 0;
std::atomic<bool> open{false}, started{false};
std::atomic<ULONGLONG> closedAt{0};
enum class Action { Toggle, Up, Down, Select, Close, Refresh, Set };
struct Command { Action action; std::string name; bool muted = false; };
std::deque<Command> queue;
std::vector<Peer> rows; // frozen order while panel is open
int selected = 0, firstRow = 0;
std::wstring toast;
ULONGLONG toastUntil = 0;
bool dirty = false;
// In-game chat box (owner, 2026-11-02: "users should be able to respond directly in-game without alt+tab").
// While it is open a low-level keyboard hook - installed only for that time, on the worker thread that
// pumps its messages - turns key presses into text and keeps every one of them from the game.
std::atomic<bool> typing{false};
std::mutex typedMx;
std::wstring typed;                 // guarded by typedMx
int typeChannel = 1;                // 1 Nearby, 0 Global (TextChat::SendFromApp numbering)
HHOOK keyHook = nullptr;
int openKey = VK_OEM_2;             // text_chat_open_key ('/' by default; Enter and T belong to the game)
ULONGLONG typingClosedAt = 0;
std::string Utf8(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string out(n, ' ');
    if (n) WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), out.data(), n, nullptr, nullptr);
    return out;
}
void StopTyping(const char* why) {
    if (!typing.exchange(false)) return;
    if (keyHook) { UnhookWindowsHookEx(keyHook); keyHook = nullptr; }
    typingClosedAt = GetTickCount64();
    RVLog::Line("VOICEUI", std::string("chat box closed (") + why + ")");
}
LRESULT CALLBACK TypeHook(int code, WPARAM msg, LPARAM data) {
    if (code != HC_ACTION || !typing.load()) return CallNextHookEx(nullptr, code, msg, data);
    if (!GameHasFocus()) { StopTyping("game lost focus"); return CallNextHookEx(nullptr, code, msg, data); }
    const auto* k = (const KBDLLHOOKSTRUCT*)data;
    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) {
        const DWORD vk = k->vkCode;
        if (vk == VK_ESCAPE) { StopTyping("Esc"); return 1; }
        if (vk == VK_RETURN) {
            std::wstring text;
            { std::lock_guard<std::mutex> lock(typedMx); text.swap(typed); }
            while (!text.empty() && text.back() == L' ') text.pop_back();
            if (!text.empty()) {
                TextChat::SendFromApp(typeChannel, Utf8(text));
                RVLog::Line("VOICEUI", std::string("chat sent on ") + (typeChannel == 1 ? "Nearby" : "Global"));
            }
            StopTyping("sent");
            return 1;
        }
        if (vk == VK_TAB) { typeChannel = typeChannel == 1 ? 0 : 1; return 1; }
        if (vk == VK_BACK) { std::lock_guard<std::mutex> lock(typedMx); if (!typed.empty()) typed.pop_back(); return 1; }
        BYTE keys[256]{};
        for (int v : {VK_SHIFT, VK_LSHIFT, VK_RSHIFT, VK_CONTROL, VK_MENU, VK_RMENU})
            if (GetAsyncKeyState(v) & 0x8000) keys[v] = 0x80;
        if (GetKeyState(VK_CAPITAL) & 1) keys[VK_CAPITAL] = 1;
        wchar_t out[8]{};
        const int n = ToUnicodeEx(vk, k->scanCode, keys, out, 8, 4, GetKeyboardLayout(0));
        if (n > 0) {
            std::lock_guard<std::mutex> lock(typedMx);
            for (int i = 0; i < n; i++) if (out[i] >= 32 && typed.size() < 180) typed += out[i];
        }
    }
    return 1;   // nothing reaches the game while the box is open
}
void StartTyping() {
    if (typing.load()) return;
    { std::lock_guard<std::mutex> lock(typedMx); typed.clear(); }
    keyHook = SetWindowsHookExW(WH_KEYBOARD_LL, TypeHook, GetModuleHandleW(nullptr), 0);
    if (!keyHook) { RVLog::Line("VOICEUI", "chat box: keyboard hook failed - not opened"); return; }
    typing = true;
    RVLog::Line("VOICEUI", "chat box opened");
}
ULONGLONG hintUntil = 0;   // the "F9: Voice controls" hint: shown for a while after start and after closing
constexpr int W = 440, H = 590, ChatW = 660, ChatH = 215, VisibleRows = 6;

void Enqueue(Action a, const std::string& name = {}, bool muted = false) {
    if (!VoiceControls::Enabled()) return;
    std::lock_guard<std::mutex> lock(queueMx);
    if (queue.size() < 128) queue.push_back({a, name, muted});
}
std::wstring Wide(const std::string& text) {
    int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), nullptr, 0);
    std::wstring out(n, L' ');
    if (n) MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), out.data(), n);
    return out;
}
State Snapshot() { std::lock_guard<std::mutex> lock(stateMx); return state; }
std::string SettingsPath() { return VoiceConfig::GetPath() + ".overlay"; }
bool Save() {
    auto copy = Snapshot();
    const auto path = SettingsPath(), tmp = path + ".tmp";
    std::ofstream out(tmp, std::ios::trunc | std::ios::binary);
    out << "chat " << copy.showChat << '\n';
    for (auto& [key, choice] : copy.choices)
        out << "voice " << Hex(choice.name) << ' ' << choice.muted << '\n';
    out.flush();
    bool ok = out.good(); out.close();
    return ok && MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}
void Load() {
    State loaded;
    std::ifstream in(SettingsPath(), std::ios::binary);
    std::string line;
    while (std::getline(in, line)) {
        if (line == "chat 0") loaded.showChat = false;
        else if (line.rfind("voice ", 0) == 0) {
            auto split = line.find(' ', 6);
            if (split == std::string::npos) continue;
            auto value = line.substr(split + 1);
            if (value != "0" && value != "1") continue;
            loaded.Set(Unhex(line.substr(6, split - 6)), value == "1");
        }
    }
    std::lock_guard<std::mutex> lock(stateMx); state = std::move(loaded);
}
void PublishState() {
    auto copy = Snapshot();
    // The worker serializes snapshots and edits. The launcher never replays cached
    // voice overrides on reconnect; the DLL is the single persistent authority.
    std::map<std::string, Choice> effective;
    for (auto& n : Bridge::MutedNames()) effective[Key(n)] = {n, true};
    for (auto& [key, choice] : copy.choices) effective[key] = choice;
    Bridge::Send("VMUTES_BEGIN");
    for (auto& [key, choice] : effective)
        Bridge::Send("VMUTE_STATE|" + Hex(choice.name) + "|" + (choice.muted ? "1" : "0"));
    Bridge::Send("VMUTES_END");
}
void ShowToast(const std::wstring& message) { toast = message; toastUntil = GetTickCount64() + 3500; }
void Apply(const std::string& name, bool muted) {
    bool ok;
    { std::lock_guard<std::mutex> lock(stateMx); ok = state.Set(name, muted); }
    if (!ok) { ShowToast(L"Cannot save this player: voice list is full."); return; }
    dirty = !Save();
    ShowToast(Wide(name) + (muted ? L": voice muted" : L": voice unmuted") + (dirty ? L" (save failed)" : L""));
    PublishState();
}
void Close() {
    if (open) RVLog::Line("VOICEUI","panel closed");
    open = false; closedAt = GetTickCount64(); hintUntil = GetTickCount64() + 5000;
}
void Open() {
    rows.clear();
    { std::lock_guard<std::mutex> lock(peersMx);
      if (GetTickCount64() - peersAt < 3500) rows = peers; }
    std::map<std::string, bool> added;
    for (const auto& peer : rows) added[Key(peer.name)] = true;
    auto add = [&](const std::string& name) {
        if (!added.count(Key(name)) && VoiceControls::IsMuted(name)) {
            rows.push_back({name, false, true}); added[Key(name)] = true;
        }
    };
    for (auto& n : Bridge::MutedNames()) add(n);
    for (auto& [key, choice] : Snapshot().choices) add(choice.name);
    selected = firstRow = 0; open = true;
    RVLog::Line("VOICEUI","panel opened - " + std::to_string(rows.size()) + " player(s)");
}
void Process(const Command& command) {
    switch (command.action) {
    case Action::Toggle: if (open) Close(); else Open(); break;
    case Action::Close: Close(); break;
    case Action::Refresh: PublishState(); break;
    case Action::Set: Apply(command.name, command.muted); break;
    case Action::Up: if (open) selected = selected == 0 ? (int)rows.size() : selected - 1; break;
    case Action::Down: if (open) selected = (selected + 1) % ((int)rows.size() + 1); break;
    case Action::Select:
        if (!open) break;
        if (selected == (int)rows.size()) {
            { std::lock_guard<std::mutex> lock(stateMx); state.showChat = !state.showChat; }
            dirty = !Save();
            if (dirty) ShowToast(L"Chat preference changed; could not save to disk.");
        } else if (rows[selected].named) {
            Apply(rows[selected].name, !VoiceControls::IsMuted(rows[selected].name));
        } else ShowToast(L"Waiting for this player's name.");
        break;
    }
    if (selected < (int)rows.size()) {
        if (selected < firstRow) firstRow = selected;
        if (selected >= firstRow + VisibleRows) firstRow = selected - VisibleRows + 1;
    }
}
BOOL CALLBACK FindGame(HWND h, LPARAM data) {
    DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    wchar_t cls[64]{};
    if (pid == GetCurrentProcessId() && IsWindowVisible(h) &&
        GetClassNameW(h, cls, 64) && wcscmp(cls, L"UnrealWindow") == 0) {
        *(HWND*)data = h; return FALSE;
    }
    return TRUE;
}
// Reuses two DIBs; there are no GDI allocations on each draw.
struct Surface {
    HWND window{}; HDC dc{}; HBITMAP bitmap{}, old{}; void* pixels{}; int width, height;
    Surface(int w, int h) : width(w), height(h) {
        // Not topmost: the window is owned by the game window (Own), so Windows keeps it just above the
        // game - shown whenever the game is, focused or not, and covered by other apps like the game is.
        window = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT |
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"RVVoiceControlsTest", L"", WS_POPUP,
            0, 0, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        dc = CreateCompatibleDC(nullptr);
        BITMAPINFO info{}; info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = w; info.bmiHeader.biHeight = -h;
        info.bmiHeader.biPlanes = 1; info.bmiHeader.biBitCount = 32; info.bmiHeader.biCompression = BI_RGB;
        bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        old = (HBITMAP)SelectObject(dc, bitmap);
    }
    ~Surface() { if (window) DestroyWindow(window); SelectObject(dc, old); DeleteObject(bitmap); DeleteDC(dc); }
    // What is on screen now, so nothing is pushed to Windows unless it changed. Re-sending a topmost
    // layered window every 50 ms made Windows compose it over the game all the time - the lag
    // players felt (2026-11-02).
    bool shown = false; int atX = -1, atY = -1; std::wstring drawn;
    void Present(int x, int y, bool redrawn) {
        // ULW source is 1:1. Logical layout is intentionally capped to fit 720p+.
        if (shown && !redrawn && x == atX && y == atY) return;
        POINT pos{x, y}, origin{}; SIZE size{width, height}; BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        UpdateLayeredWindow(window, nullptr, &pos, &size, dc, &origin, 0, &blend, ULW_ALPHA);
        if (!shown) ShowWindow(window, SW_SHOWNOACTIVATE);
        shown = true; atX = x; atY = y;
    }
    void Hide() { if (shown) { ShowWindow(window, SW_HIDE); shown = false; drawn.clear(); } }
    HWND owner = nullptr;
    void Own(HWND game) { if (game != owner) { SetWindowLongPtrW(window, GWLP_HWNDPARENT, (LONG_PTR)game); owner = game; } }
};
void Text(Gdiplus::Graphics& g, const std::wstring& text, float x, float y,
          float width, float size, Gdiplus::Color color, bool shadow = false) {
    Gdiplus::FontFamily family(L"Segoe UI");
    Gdiplus::Font font(&family, size, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::StringFormat format;
    format.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    if (shadow) {
        Gdiplus::SolidBrush dark(Gdiplus::Color(240, 0, 0, 0));
        g.DrawString(text.c_str(), -1, &font, Gdiplus::RectF(x+1,y+2,width,30), &format, &dark);
    }
    Gdiplus::SolidBrush brush(color);
    g.DrawString(text.c_str(), -1, &font, Gdiplus::RectF(x,y,width,32), &format, &brush);
}
void DrawPanel(Surface& s) {
    using namespace Gdiplus;
    Bitmap image(s.width, s.height, s.width*4, PixelFormat32bppPARGB, (BYTE*)s.pixels);
    Graphics g(&image); g.Clear(Color(0,0,0,0)); g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    const Color white(255,245,247,255), dim(255,172,181,199), yellow(255,255,211,83);
    if (open) {
        SolidBrush panel(Color(235,18,23,37)), active(Color(255,49,61,86)), row(Color(230,29,36,53));
        g.FillRectangle(&panel, 0, 0, W, 530);
        Text(g,L"VOICE CONTROLS",20,15,390,24,white);
        Text(g,L"Hides their voice and text chat",20,49,390,15,dim);
        if (rows.empty()) Text(g,L"No nearby players yet",20,110,390,19,dim);
        std::vector<Peer> current;
        { std::lock_guard<std::mutex> lock(peersMx); if (GetTickCount64()-peersAt < 3500) current=peers; }
        for (int slot=0; slot<VisibleRows; ++slot) {
            int i=firstRow+slot; if (i >= (int)rows.size()) break;
            const auto& p=rows[i]; int y=85+slot*53;
            g.FillRectangle(i==selected ? &active : &row, 12,y,W-24,48);
            const bool muted=p.named && VoiceControls::IsMuted(p.name);
            auto live=std::find_if(current.begin(),current.end(),[&](const Peer& n){return Key(n.name)==Key(p.name);});
            std::wstring status = !p.named ? L"Name pending" : muted ? L"Voice muted" :
                live==current.end() ? L"Out of range" : live->talking ? L"Speaking" : L"Nearby";
            Text(g,Wide(p.name),23,(float)y+1,250,18,white);
            Text(g,status,23,(float)y+24,250,13,muted ? yellow : dim);
            Text(g,p.named ? (muted ? L"UNMUTE" : L"MUTE") : L"WAIT",310,(float)y+12,105,16,muted ? yellow : white);
        }
        if (rows.size()>VisibleRows) Text(g,std::to_wstring(firstRow+1)+L" - "+std::to_wstring(std::min(firstRow+VisibleRows,(int)rows.size()))+L" of "+std::to_wstring(rows.size()),20,407,390,13,dim);
        g.FillRectangle(selected==(int)rows.size() ? &active : &row,12,432,W-24,38);
        Text(g,L"Show text chat",23,439,290,18,white);
        Text(g,Snapshot().showChat ? L"ON" : L"OFF",350,439,65,18,yellow);
        Text(g,L"Up / Down select  |  Enter / A toggle",20,478,400,15,dim);
        Text(g,L"F9 / Esc / B close  |  hold View / Create on a pad",20,502,400,14,dim);
    }
    if (GetTickCount64()<toastUntil) {
        SolidBrush bg(Color(235,18,23,37)); g.FillRectangle(&bg,0,546,W,40);
        Text(g,toast,12,554,W-24,16,yellow);
    }
}
std::vector<std::string> ChatLines() {
    if (!Snapshot().showChat) return {};
    return TextChat::RecentOverlayLines();
}
void DrawChat(Surface& s, const std::vector<std::string>& messages, bool hint, bool box, const std::wstring& text, int channel) {
    using namespace Gdiplus;
    Bitmap image(s.width,s.height,s.width*4,PixelFormat32bppPARGB,(BYTE*)s.pixels);
    Graphics g(&image); g.Clear(Color(0,0,0,0)); g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    if (hint) Text(g,L"F9: Voice controls   |   / : chat   |   hold View / Create on a pad",3,2,ChatW-6,14,Color(230,224,229,244),true);
    int y=34;
    for (const auto& message : messages) {
        Text(g,Wide(message),3,(float)y,ChatW-6,18,Color(255,245,247,255),true); y+=28;
    }
    if (box) {
        SolidBrush bg(Color(215,18,23,37)), tag(Color(255,49,61,86));
        const float by=(float)ChatH-36;
        g.FillRectangle(&bg,0.f,by,(float)ChatW,34.f);
        g.FillRectangle(&tag,4.f,by+4,84.f,26.f);
        Text(g,channel==1 ? L"Nearby" : L"Global",10,by+6,76,15,Color(255,255,211,83));
        Text(g,text + L"_",96,by+5,(float)ChatW-190,17,Color(255,245,247,255));
        Text(g,L"Tab  Enter  Esc",(float)ChatW-92,by+9,88,12,Color(255,172,181,199));
    }
}
// Everything the panel shows, as text: it is redrawn only when this changes.
std::wstring PanelKey() {
    std::wstring k = open ? L"open|" : L"closed|";
    if (open) {
        k += std::to_wstring(selected) + L"|" + std::to_wstring(firstRow) + L"|" + (Snapshot().showChat ? L"chat|" : L"nochat|");
        std::vector<Peer> current;
        { std::lock_guard<std::mutex> lock(peersMx); if (GetTickCount64()-peersAt < 3500) current=peers; }
        for (const auto& p : rows) {
            auto live=std::find_if(current.begin(),current.end(),[&](const Peer& n){return Key(n.name)==Key(p.name);});
            k += Wide(p.name) + (p.named && VoiceControls::IsMuted(p.name) ? L"+m" : L"") +
                (live==current.end() ? L"+o" : live->talking ? L"+t" : L"+n") + L"|";
        }
    }
    if (GetTickCount64()<toastUntil) k += L"toast:" + toast;
    return k;
}
void Worker() {
    Load();
    Gdiplus::GdiplusStartupInput input; ULONG_PTR token{};
    if (Gdiplus::GdiplusStartup(&token,&input,nullptr) != Gdiplus::Ok) {
        RVLog::Line("VOICEUI","GDI+ startup failed"); return;
    }
    WNDCLASSW wc{}; wc.lpfnWndProc=DefWindowProcW; wc.hInstance=GetModuleHandleW(nullptr); wc.lpszClassName=L"RVVoiceControlsTest"; RegisterClassW(&wc);
    Surface panel(W,H), chat(ChatW,ChatH);
    if (!panel.window || !chat.window || !panel.pixels || !chat.pixels) { RVLog::Line("VOICEUI","surface creation failed"); return; }
    RVLog::Line("VOICEUI","local test controls ready: F9; controller: hold View / Create");
    bool f9WasDown=false; ULONGLONG lastDraw=0,lastRetry=0,lastUse=0;
    hintUntil = GetTickCount64() + 15000;
    {
        const int vk = (int)strtol(VoiceConfig::ReadLine("text_chat_open_key", "0xBF").c_str(), nullptr, 0);
        openKey = (vk > 0 && vk < 256 && vk != VK_RETURN && vk != 'T') ? vk : VK_OEM_2;
    }
    bool openKeyWasDown = false;
    // The panel's keys are read here, straight from the keyboard, not from the game window's messages:
    // depending on how the game reads input those messages never arrived, so the panel could not be
    // moved or closed while it was holding every key (owner, 2026-11-02).
    struct Pad { int vk; Action a; bool down; } keys[] = {
        {VK_UP,Action::Up,false},{VK_DOWN,Action::Down,false},{VK_RETURN,Action::Select,false},
        {VK_SPACE,Action::Select,false},{VK_ESCAPE,Action::Close,false} };
    HWND game=nullptr;
    for (;;) {
        MSG msg{}; while (PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        bool focus=GameHasFocus();
        bool f9=(GetAsyncKeyState(VK_F9)&0x8000)!=0;
        if (focus && f9 && !f9WasDown) { Enqueue(Action::Toggle); lastUse=GetTickCount64(); }
        f9WasDown=f9;
        for (auto& k : keys) {
            const bool d=(GetAsyncKeyState(k.vk)&0x8000)!=0;
            if (open && focus && d && !k.down) { Enqueue(k.a); lastUse=GetTickCount64(); }
            k.down=d;
        }
        if (!focus && open) Close();
        if (!focus) StopTyping("game lost focus");
        // The chat box: its key while the voice panel is closed. (The box itself is typed into by TypeHook.)
        const bool ok=(GetAsyncKeyState(openKey)&0x8000)!=0;
        if (focus && ok && !openKeyWasDown && !open && !typing.load() && GetTickCount64()-typingClosedAt>300) StartTyping();
        openKeyWasDown=ok;
        { std::lock_guard<std::mutex> lock(queueMx); if (!queue.empty()) lastUse=GetTickCount64(); }
        // Never leave a player without their controls: the panel closes itself after 20 s untouched.
        if (open && lastUse && GetTickCount64()-lastUse>20000) { RVLog::Line("VOICEUI","panel closed after 20 s untouched"); Close(); }
        std::deque<Command> commands;
        { std::lock_guard<std::mutex> lock(queueMx); commands.swap(queue); }
        for (auto& command:commands) Process(command);
        ULONGLONG now=GetTickCount64();
        if (dirty && now-lastRetry>5000) { lastRetry=now; dirty=!Save(); }
        if (now-lastDraw>=100) {
            lastDraw=now;
            if (!game || !IsWindow(game)) { game=nullptr; EnumWindows(FindGame,(LPARAM)&game); }
            RECT r{}; POINT origin{};
            // Drawn while the game window is on screen, not only while it has focus: chat that arrives while
            // you look at another window must still show on the game (owner, 2026-11-02). The panel and the
            // chat box still close when the game loses focus.
            if (game && IsWindowVisible(game) && !IsIconic(game) && GetClientRect(game,&r) && ClientToScreen(game,&origin) && r.right>=720 && r.bottom>=600) {
                panel.Own(game); chat.Own(game);
                // The panel: only while it is open or a message is up. Redrawn only when what it shows changed.
                if (open || now<toastUntil) {
                    const std::wstring key=PanelKey();
                    const bool redraw=key!=panel.drawn;
                    if (redraw) { DrawPanel(panel); panel.drawn=key; }
                    panel.Present(origin.x+r.right-W-18,origin.y+std::max<LONG>(8,(r.bottom-H)/2),redraw);
                } else panel.Hide();
                // The chat: only when there is chat to show (or the hint, for a few seconds).
                const auto lines=ChatLines();
                const bool hint=now<hintUntil, box=typing.load();
                std::wstring text; { std::lock_guard<std::mutex> lock(typedMx); text=typed; }
                if (!lines.empty() || hint || box) {
                    std::wstring key=std::wstring(hint ? L"hint|" : L"|") + (box ? L"box" + std::to_wstring(typeChannel) + L":" + text + L"|" : L"");
                    for (const auto& l : lines) key+=Wide(l)+L"\n";
                    const bool redraw=key!=chat.drawn;
                    if (redraw) { DrawChat(chat,lines,hint,box,text,typeChannel); chat.drawn=key; }
                    // Higher up the screen than before, clear of the health bars (owner, 2026-11-02).
                    chat.Present(origin.x+20,origin.y+std::max<LONG>(20,r.bottom-ChatH-300),redraw);
                } else chat.Hide();
            } else { panel.Hide(); chat.Hide(); }
        }
        Sleep(10);
    }
}
}

// On in every build since 2026-11-02 (tested; owner: "flip the voice panel on"). It was test-build only.
// Self-host: voice controls (who's talking, mute list) only when the community has an ODIN access key - without one
// there is no voice at all, so nothing to show. Read from the config file once (not the voice thread's own copy).
bool VoiceControls::Enabled()
{
    static const bool s_HasKey = !VoiceConfig::ReadLine("voice_access_key", "").empty();
    return s_HasKey;
}
void VoiceControls::Start() { if (Enabled() && !started.exchange(true)) std::thread(Worker).detach(); }
void VoiceControls::PublishPeers(const std::vector<Peer>& value) {
    if (!Enabled()) return;
    std::lock_guard<std::mutex> lock(peersMx); peers=value; peersAt=GetTickCount64();
}
bool VoiceControls::IsMuted(const std::string& name) {
    bool legacy=Bridge::IsMuted(name);
    if (!Enabled()) return legacy;
    std::lock_guard<std::mutex> lock(stateMx); return state.IsMuted(name,legacy);
}
void VoiceControls::SetMuted(const std::string& name,bool muted) { if (Valid(name)) Enqueue(Action::Set,name,muted); }
void VoiceControls::SendSnapshot() { Enqueue(Action::Refresh); }
bool VoiceControls::BlocksGameInput() {
    if (!Enabled()) return false;
    auto close=closedAt.load(); return open || typing.load() || (close && GetTickCount64()-close<250);
}
bool VoiceControls::HandleWindowMessage(UINT message,WPARAM key,LPARAM detail) {
    if (!Enabled()) return false;
    if ((message==WM_KEYDOWN || message==WM_KEYUP) && key==VK_F9) return true;
    static bool swallowed[256]{}; // game-window thread only
    if (key < 256 && (message == WM_KEYUP || message == WM_SYSKEYUP) && swallowed[key]) {
        swallowed[key] = false; return true;
    }
    if (key < 256 && (message == WM_KEYDOWN || message == WM_SYSKEYDOWN) && swallowed[key] && !BlocksGameInput()) return true;
    if (!BlocksGameInput()) return false;
    if (key < 256 && (message == WM_KEYDOWN || message == WM_SYSKEYDOWN)) swallowed[key] = true;
    (void)detail;   // the panel's keys are read by the worker (see Worker)
    return (message>=WM_KEYFIRST && message<=WM_KEYLAST) ||
           (message>=WM_MOUSEFIRST && message<=WM_MOUSELAST) || message==WM_INPUT;
}
void VoiceControls::FilterController(DWORD index,XINPUT_STATE* value) {
    if (!Enabled() || !value || index>=4) return;
    std::lock_guard<std::mutex> lock(padMx);
    static WORD previous[4]{}; static bool swallow[4]{};
    // HOLD View / Create (Xbox / PS5) for about a second opens and closes the panel. Every one of the 20
    // pad buttons is bound by the game (DefaultInput.ini - View is the emote wheel), so no free button or
    // combo exists (owner, 2026-11-02; the old Back + Start also opened the emote wheel and the pause
    // menu). We see the pad before the game, so View is held back from the game while it is down: let go
    // early and the game is handed the press at once (a tap still opens the emote wheel, a moment later);
    // hold it and the game never sees it.
    static ULONGLONG viewSince[4]{}, tapUntil[4]{}; static bool viewUsed[4]{};
    constexpr ULONGLONG kHoldMs = 800, kTapMs = 90;
    const ULONGLONG now = GetTickCount64();
    WORD buttons=value->Gamepad.wButtons, pressed=buttons & ~previous[index];
    previous[index]=buttons;
    if (!GameHasFocus()) { if (open) Close(); viewSince[index]=0; return; }
    const bool view=(buttons&XINPUT_GAMEPAD_BACK)!=0;
    if (view) {
        if (!viewSince[index]) { viewSince[index]=now; viewUsed[index]=false; }
        if (!viewUsed[index] && now-viewSince[index]>=kHoldMs) { viewUsed[index]=true; swallow[index]=true; Enqueue(Action::Toggle); }
    } else if (viewSince[index]) {
        if (!viewUsed[index] && !open) tapUntil[index]=now+kTapMs;   // a tap: the game gets it now
        viewSince[index]=0;
    }
    WORD toGame=buttons & ~XINPUT_GAMEPAD_BACK;
    if (now<tapUntil[index]) toGame|=XINPUT_GAMEPAD_BACK;
    value->Gamepad.wButtons=toGame;
    if (open) {
        if (pressed&XINPUT_GAMEPAD_DPAD_UP) Enqueue(Action::Up);
        if (pressed&XINPUT_GAMEPAD_DPAD_DOWN) Enqueue(Action::Down);
        if (pressed&XINPUT_GAMEPAD_A) Enqueue(Action::Select);
        if (pressed&XINPUT_GAMEPAD_B) Enqueue(Action::Close);
    }
    if (!buttons) swallow[index]=false;
    else if (BlocksGameInput()) swallow[index]=true;
    // Only while the panel is open, or for the press that opened / closed it - Back on its own is the
    // game's button and must still reach it.
    if (BlocksGameInput() || swallow[index]) {
        ZeroMemory(&value->Gamepad,sizeof(value->Gamepad));
    }
}
