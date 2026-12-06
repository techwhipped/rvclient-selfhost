#pragma once
#include <windows.h>
#include <Xinput.h>
#include <string>
#include <vector>

// Local test UI. Only consumes cached voice/chat data; never reads UObjects.
namespace VoiceControls {
struct Peer { std::string name; bool talking = false; bool named = true; };
bool Enabled();
void Start();
void PublishPeers(const std::vector<Peer>& peers);
bool IsMuted(const std::string& name);
// Queued onto the overlay worker, including persistence and bridge replies.
void SetMuted(const std::string& name, bool muted);
void SendSnapshot();
bool BlocksGameInput();
bool HandleWindowMessage(UINT message, WPARAM key, LPARAM detail);
void FilterController(DWORD index, XINPUT_STATE* state);
}
