#pragma once
// Is the game the window the player is using? Our overlays (who's talking, text chat, spectator HUD,
// notices) are always-on-top windows of their own - without this check they stayed on screen over the
// desktop, a browser or Discord after an alt-tab. True while the foreground window belongs to this process
// (the game, or one of our own overlay windows such as the text chat box).
#include <windows.h>

inline bool GameHasFocus()
{
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}
