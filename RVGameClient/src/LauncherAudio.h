#pragma once
// LauncherAudio - voice chat's microphone and speakers through the Linux launcher.
//
// Under Wine/Proton the game's Windows audio (WASAPI -> winepulse) is one more layer that can
// fail on a player's Linux setup. When the rVclient launcher runs on Linux it offers the real
// mic and speakers (PulseAudio / PipeWire) on 127.0.0.1:47818; Voice.cpp then sends its final
// stereo mix there and takes mic samples back. Rooms, positions, panning, push-to-talk, the
// overlay and text chat stay in Client.dll exactly as on Windows.
//
// Only used under Wine (or voice_audio_mode=launcher). If the launcher isn't there - play.sh,
// an older launcher - Voice.cpp keeps using WASAPI.
#include <cstdint>

namespace LauncherAudio
{
    constexpr uint32_t kRate  = 48000;   // both directions
    constexpr uint32_t kFrame = 960;     // 20 ms

    // Connects to the launcher's audio port, waiting up to timeoutMs. True = use it.
    bool Start(uint32_t timeoutMs);
    bool Active();        // Start() succeeded (stays true; reconnects in the background)
    bool Connected();     // the launcher is connected right now

    // One 20 ms stereo frame of the final voice mix (dropped while disconnected).
    void SendPlayback(const float* left, const float* right);
    // One 20 ms mono mic frame (48 kHz) if one is waiting.
    bool PopMic(float* out);
    // Open/close the launcher's microphone (listen-only mode keeps it closed).
    void SetMicOpen(bool open);
    void Stop();
}
