// Voice.h - ODIN proximity voice chat entry point.
#pragma once

#include <string>
#include <vector>

// Starts the voice subsystem: config read, ODIN init, mic capture, playback, position
// sync and push-to-talk polling, each on its own background thread. Safe to call when
// voice is disabled in config - it simply does nothing. Call once from DllMain.
void StartVoiceThreads();

// Signals all voice threads to exit and releases WASAPI/ODIN resources. Called from
// DLL_PROCESS_DETACH. Sets gVoiceRunning/gWhosTalkingRunning to false so the thread
// loops exit on their next iteration; does not block (process termination will reap
// any thread that is mid-sleep). Safe to call when voice was never started.
void StopVoiceThreads();

// Ensures the ODIN runtime (odin_initialize) has been started exactly once, regardless of
// which subsystem calls this first or how many times, or whether voice chat itself is
// enabled in config (VoiceDeviceTest's local monitoring needs ODIN even when the real voice
// session in Voice.cpp never brings it up, e.g. voice_enabled=0 or no access key). Never
// calls odin_shutdown - this process treats the ODIN runtime as living for the whole
// process lifetime once started, same as Voice.cpp's own session already does. Returns
// true if the runtime is ready to use (either just started, or already was).
bool EnsureOdinInitialized();

namespace VoiceLive
{
    // Cached frontend state. Call PublishFrontendState() from the GAME thread ONLY (Hook.cpp's
    // LoadingHookDetour computes "at the main menu / locker room" and "in CollectibleWorld"
    // from the live UObject array while that array is stable, then publishes it here). The
    // voice background threads (VoicePositionThread) read AtMainMenu()/InCollectibleWorld()
    // instead of walking FindObjects<>()/GetFullName() themselves - doing that off-thread is
    // what crashed the game (ACCESS_VIOLATION reading the global object array during a
    // menu/world transition, escalating to hard heap-corruption kills). These are just a
    // one-tick-stale cache; a torn/racy read is harmless for a 100ms menu-detection gate.
    void PublishFrontendState(bool atMenu, bool inCollectibleWorld);
    // Local pawn position + facing basis, published from the GAME thread so the
    // voice threads never walk the UObject array themselves (valid=false when
    // there is no local pawn - frontend, loading, spectating).
    // out = this player is out of the match (KO'd / spectating): the camera is not on a living
    // character. Sent to the others on channel mask 0x04 so their Nearby lists leave us out.
    void PublishLocalPawn(bool valid, const float pos[3], const float fwd[3], const float right[3], bool out = false);
    bool AtMainMenu();
    bool InCollectibleWorld();

    // Asks the LIVE voice session to switch its microphone/speaker to the device whose name
    // contains this substring (same matching Voice.cpp already uses for the config-file
    // pick), without restarting the client. VoiceMicThread/VoicePlaybackThread pick this up
    // on their own next loop iteration - typically within a few milliseconds. Safe to call
    // even if voice chat isn't running; the request is simply never picked up.
    void RequestMicDevice(const std::string& deviceMatch);
    void RequestSpeakerDevice(const std::string& deviceMatch);

    // Live mic mode switch (Audio tab's VoiceChatMethodToggle). Push to Talk = mic opens
    // and transmits on PTT key; Listen Only = mic never opens, but you still hear others.
    // Persists to voice_mic_enabled in RVVoiceConfig.txt and takes effect immediately -
    // VoiceMicThread opens/closes the mic on its next iteration, no restart needed.
    void SetMicEnabled(bool enabled);
    bool IsMicEnabled();

    // Live switch for the hands-free open-mic icebreaker (Audio tab's VoiceChatMethodToggle,
    // "Push to Talk + Open Mic" option) - independent of SetMicEnabled: this is "is the
    // icebreaker allowed", not "is the mic device open at all". Persists to
    // voice_open_mic_intro in RVVoiceConfig.txt, takes effect immediately, no restart needed.
    void SetOpenMicIntroEnabled(bool enabled);
    bool IsOpenMicIntroEnabled();

    // Open mic (players asked, 2026-11-26): the mic sends whenever you speak - no key held. A noise
    // gate decides "speaking": the mic level (after mic volume) above SetOpenMicLevel's threshold opens
    // it, and it stays open ~300 ms after the last loud frame so words aren't clipped. The mute key and
    // Listen Only still win. Persists to voice_open_mic / voice_open_mic_level; live, no restart.
    void SetOpenMic(bool enabled);
    bool IsOpenMic();
    void SetOpenMicLevel(float level);   // 0.002 (very sensitive) .. 0.30 (only loud speech)
    float GetOpenMicLevel();

    // Live push-to-talk / master-mute hotkey rebind. `vk` is a Windows virtual-key code (the
    // same kind of value voice_ptt_key/voice_mute_key already hold in RVVoiceConfig.txt, e.g.
    // 0x56 for V). Persists to config and takes effect immediately - VoicePTTThread polls the
    // new key on its next iteration, no restart needed. Driven by VoiceDeviceTest.cpp's
    // in-game key-capture flow (Ctrl+P / Ctrl+M).
    void SetPTTKey(int vk);
    int GetPTTKey();
    void SetMuteKey(int vk);
    int GetMuteKey();

    // Live volume control (0.0 - 1.0). Persists to voice_mic_volume / voice_speaker_volume
    // in RVVoiceConfig.txt and takes effect immediately in the capture/playback threads.
    void SetMicVolume(float v);
    void SetSpeakerVolume(float v);
    // Mute everyone: silence all incoming voice while the mic keeps working (voice_mute_all).
    void SetMuteAll(bool on);
    bool GetMuteAll();
    // Live voice chat on/off (launcher toggle, voice_enabled). Off leaves the voice room,
    // closes the mic and hides the overlay at once; on rejoins, or starts the voice stack
    // if it was off when the game launched. Persists voice_enabled.
    void SetVoiceEnabled(bool on);
    bool GetVoiceEnabled();   // voice chat is on (the player has not switched it off)
    float GetMicVolume();
    float GetSpeakerVolume();

    // Live player name change: updates voice_player_name in config and reconnects to the
    // ODIN room with the new name so other players see it immediately. The WASAPI capture/
    // playback threads keep running - only the room connection is rebuilt. Also clears the
    // peer name/active maps so the "who's talking" overlay starts fresh.
    void SetPlayerName(const std::string& name);
    std::string GetPlayerName();

    // Call the instant the game server connection is lost/times out/we're kicked (see
    // SaveTracer.cpp's existing HandleNetworkError/HandleTravelError/ClientWasKicked/
    // ClientReturnToMainMenuWithTextReason detection). Locally mutes voice - stops
    // transmitting and stops playing back remote audio - WITHOUT tearing down the ODIN
    // room/encoder/decoders, so there's no reconnect step that could fail. Automatically
    // un-mutes the next time VoicePositionThread finds a valid pawn again (i.e. back in a
    // session) - no separate call needed to resume. Safe to call more than once.
    void MuteForDisconnect();

    // Call the instant OUR OWN local pawn is gone for any reason (death/respawn transition,
    // or any other momentary gap the pawn lookup can't see through) while we're still
    // genuinely in the same ODIN room - NOT a real disconnect. Same transmit/playback mute
    // as MuteForDisconnect() (auto-clears the same way, the next time a valid pawn is found),
    // but deliberately does NOT clear peer display names - only presence/activity data - so a
    // peer who never actually left the room shows their real name again immediately once
    // presence data resumes, instead of falling back to "Player <id>" forever. See its own
    // comment for the three linked bugs this fixes (couldn't hear a peer again until they
    // left+re-entered range, names resetting, and stale roster entries persisting).
    void MutePawnGap();

    // Force a full ODIN room teardown + reconnect. Called from the dead-end recovery
    // (Hook.cpp's TickDeadEndRecovery) when a connection loss leaves the player's voice
    // still connected to the old room while the game server is gone - without this, other
    // players can still hear/see the disconnected player until they manually leave/rejoin.
    // Uses the same teardown+recreate pattern as SetPlayerName. Safe to call when voice
    // isn't initialized (no-op).
    void ForceReconnect();

    // Shared room teardown+recreate - used by SetPlayerName, ForceReconnect, and
    // VoicePositionThread's auto-rejoin. Not for external use.
    bool ReconnectToRoom(const std::string& playerName);
}

namespace VoiceDevices
{
    // Enumerates the current Windows mic (capture) or speaker (render) devices by friendly
    // name - same enumeration Voice.cpp/VoiceDeviceTest.cpp already do internally, exposed
    // here for VoiceDeviceUI.cpp to populate the in-game Audio tab. Safe to call from the
    // game thread - creates and releases its own short-lived COM objects.
    std::vector<std::string> ListMicNames();
    std::vector<std::string> ListSpeakerNames();

    // Current voice_mic_device / voice_speaker_device values from config, so the Audio tab
    // UI can highlight the active selection when it's populated.
    std::string GetPreferredMicDevice();
    std::string GetPreferredSpeakerDevice();
}

namespace VoiceConfig
{
    // Same path Voice.cpp's own config reader uses (next to the game exe, falling back to
    // the dev path on this machine). Exposed so other modules - e.g. VoiceDeviceTest.cpp -
    // read/write the same file Voice.cpp will read on the next launch.
    std::string GetPath();

    // Rewrites one "key=value" line in the config, preserving every other line (including
    // comments) exactly. Appends the line if it's missing. Plain text file I/O only - safe,
    // does not touch any live audio device or engine object.
    bool WriteLine(const std::string& key, const std::string& value);

    // Returns the value for "key=" from the config, trimmed of surrounding whitespace and a
    // trailing '\r'. Returns `def` if the file is missing, the key is absent, or its value
    // is empty. Plain text read only. Used by the auto-updater (Updater.cpp) for its
    // auto_update / update_repo / update_skip_version keys.
    std::string ReadLine(const std::string& key, const std::string& def);
}

// Thin bridge for TextChat.cpp: it needs to send/receive on the LIVE ODIN room
// that Voice.cpp owns, and to distance-check a peer for the Nearby channel. All
// of this lives on statics inside Voice.cpp; these are the only handles exposed.
namespace VoiceBridge
{
    // Send a raw datagram (already framed by the caller, including any magic
    // prefix) on the live voice room. No-op / returns false if the room isn't up.
    bool SendRoomDatagram(const unsigned char* bytes, unsigned int len);

    // Text chat transport. Sends an arbitrary payload on ODIN's peer MESSAGE
    // channel (via the room RPC), NOT the datagram channel - the datagram channel
    // only relays encoder-produced voice packets and silently drops anything else,
    // which is why text chat never reached other players. See the implementation
    // comment in Voice.cpp for the full diagnosis.
    bool SendRoomMessage(const unsigned char* bytes, unsigned int len);

    // Send on the WORLDWIDE text room instead of the server's room.
    //
    // Global chat has to reach players on other servers, but the main room is
    // pinned to the game server on purpose - voice and Nearby depend on that,
    // because ODIN positions are bare world coordinates with no server identity.
    // So Global gets its own room, joined lazily on first use and carrying text
    // only: no encoder, no decoders, nothing audio.
    bool SendGlobalRoomMessage(const unsigned char* bytes, unsigned int len);

    // Close the worldwide text room, if one was opened. Safe when it was not.
    void CloseGlobalRoom();

    // Our own ODIN peer id, or 0 if we haven't received the Joined RPC yet.
    unsigned int OwnPeerId();

    // The player's current display name (voice_player_name, or the fallback).
    std::string PlayerName();

    // true iff we have a decoder position for `peerId` AND that peer is within
    // full voice range of us right now. If we have no position for the peer,
    // `outHavePos` is set false and the return value is false - the caller
    // decides whether "unknown distance" should show or hide (voice fails open).
    bool PeerWithinVoiceRange(unsigned int peerId, bool* outHavePos);

    // "The player is actually in a match/session where voice works" - valid pawn,
    // NOT the main menu / lobby / Collectible World, healthy server connection.
    // This is gInSessionRecently, the same signal the who's-talking overlay uses
    // to decide whether to show "Voice chat connected". TextChat uses it to only
    // show its panel in a match.
    bool InSession();

    // True while we are in the shared worldwide ODIN room (no game server address
    // known) instead of this server's own room. Callers that assume "everyone here
    // is on my server" - nearby chat above all - must check this first.
    bool InGlobalFallbackRoom();

    // Cross-server voice leak fix. Call with the "host:port" the client connected to
    // (parsed from the "open ip:port" console command), or "" on a disconnect / return
    // to menu. The ODIN gateway is one global service, so the room id must be scoped per
    // game server or players on a UK server hear players on the US server whenever they're
    // near the same world coordinates. Voice.cpp turns this into
    // "rumbleverse-<hash(host:port)>" and (re)joins that room from VoicePositionThread;
    // until an address is known it joins NO room at all. Idempotent - safe to call on
    // every "open". Text chat rides the same room, so it's fixed too.
    void SetGameServer(const std::string& hostPort);
    std::string GameServer();   // current normalized "host:port", or "" if unknown
}
