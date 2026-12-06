#pragma once
#include <string>

// Notice.h - an in-game message box for moderation news: removed from a match, banned, timed out,
// name blocked, invisible outfit. The game's own "kicked" popup comes up empty (no text, just Close),
// so players never saw why. Shown on top of the game (same layered-window approach as the text chat
// and who's-talking overlays), centred near the top, until clicked or for 20 s. Also used for messages
// from the team. A notice id (from the backend, via the launcher) shows once; the same text twice
// within 10 s (the kick RPC and the launcher's copy of the same removal) shows once. A new kick / ban /
// timeout / message always shows.
namespace Notice
{
    // Title + message (UTF-16). id: the backend's notice id ("" = none). Thread-safe; the box is drawn
    // on its own UI thread.
    void Show(const std::wstring& title, const std::wstring& text, const std::string& id = "");
    // A tip, not news: the launcher's colours and two buttons, "Got it" and "Don't show again". The second
    // saves key = 1 in RVVoiceConfig.txt and the hint never shows again; otherwise once per game session.
    void ShowHint(const std::wstring& title, const std::wstring& text, const std::string& key);
    // Title picked from the message (banned / timed out / username / removed) unless one is given.
    void ShowReason(const std::wstring& text, const std::wstring& title = L"", const std::string& id = "");
}
