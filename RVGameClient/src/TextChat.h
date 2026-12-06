// TextChat.h - proximity + global text chat.
//
// Rides the SAME ODIN room the voice subsystem already joined (one fixed room,
// "rid":"rumbleverse"; proximity is done client-side by distance-filtering).
// Text is sent as ODIN datagrams with a magic prefix so Voice.cpp's OnDatagram
// can demux voice-vs-text. No second ODIN room, no Server.dll involvement.
//
// Channels:
//   GLOBAL - shown to everyone on the ODIN app regardless of distance.
//   NEARBY - shown only if the sender is within voice_range (same check voice
//            playback uses via odin_decoder_get_positions).
//   PARTY  - tab is drawn but disabled; no send/recv wiring in this version.
//
// UI is a layered top-most window (same tech as the who's-talking overlay,
// including the periodic HWND_TOPMOST re-assert). The input box NEVER opens on
// its own - only on the configured key - and while it's open it suppresses game
// movement/action input.
//
// User-editable config (RVVoiceConfig.txt):
//   text_chat_enabled   0/1
//   text_chat_open_key   0x.. virtual-key code (default 0x0D = Enter)
// Everything else (name length cap, rate limits, wire magic, colours, layout)
// is compiled in and NOT exposed in the config file.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace TextChat
{
    // Last five locally received messages, expiring after 20 seconds. Passive HUD only.
    std::vector<std::string> RecentOverlayLines();
	// Starts the text-chat overlay + input threads. Safe to call when
	// text_chat_enabled=0 (no-op). Call once from DllMain, after StartVoiceThreads.
	void Start();

	// Called by Voice.cpp's OnDatagram for every datagram that carries our text
	// magic prefix. `peerId` is OdinDatagramProperties::peer_id (== our own id
	// for echoes, which are dropped). `bytes`/`len` is the FULL datagram incl.
	// the 4-byte magic. Returns true if it was a text-chat datagram and was
	// handled (Voice.cpp must then NOT feed it to a decoder); false otherwise.
	// fromGlobalRoom: this arrived on the WORLDWIDE text room rather than the
	// server's own room. The room it came in on is what decides whether a message
	// is global - not the channel byte in the payload, which the sender controls.
	bool HandleIncomingDatagram(uint32_t peerId, const uint8_t* bytes, uint32_t len,
	                            bool fromGlobalRoom = false);

	// True while the in-game text input box is focused/open. Hook.cpp's input
	// path checks this and swallows movement/action keys so typing doesn't move
	// the character. Also true briefly on close to eat the closing keystroke.
	bool IsInputActive();

	// Send a message on behalf of the external app (Bridge.cpp). The in-game
	// input box is gone, so this is now the only way a message gets sent.
	void SendFromApp(int channel, const std::string& text);

	// First 4 bytes of every text-chat datagram. Opus voice packets never begin
	// with this sequence, so OnDatagram can branch on it cheaply.
	static constexpr uint8_t kMagic[4] = { 0xF3, 0x54, 0x43, 0x01 }; // 'xTC\x01'
}
