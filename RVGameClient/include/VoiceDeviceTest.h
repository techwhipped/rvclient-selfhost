// VoiceDeviceTest.h - live mic/speaker auditioning for voice chat, without restarting.
//
// Keys (only while this process's window has focus):
//   Page Up / Page Down  - cycle microphone candidates. While cycling, you hear your own
//                           mic live (raw loopback to your current speaker) so you can tell
//                           which physical device is actually picking up your voice - useful
//                           when Windows sees several similarly-named or virtual devices
//                           (VoiceMeeter, a virtual cable, OBS's virtual mic, etc).
//   Home / End            - cycle speaker candidates. Each step plays a short test tone
//                           through the candidate device.
//   Enter                 - confirm whichever list you cycled most recently; saves that
//                           device into RVVoiceConfig.txt (voice_mic_device / voice_
//                           speaker_device) AND switches the LIVE voice session to it
//                           immediately - other players hear your new mic (or you hear
//                           through your new speaker) right away, no relaunch needed.
//   Backspace             - cancel; stops any test loopback/tone in progress, no save.
//   Ctrl+P                - rebind the Push-to-Talk key: the very next key or mouse button
//                           you press becomes the new PTT key, saved to voice_ptt_key in
//                           RVVoiceConfig.txt and live immediately. Esc cancels.
//   Ctrl+M                - same, for the master mute hotkey (voice_mute_key).
//
// Entirely separate audio session from the live VoiceMicThread/VoicePlaybackThread in
// Voice.cpp - normal voice chat keeps running the whole time you're auditioning devices.
#pragma once

#include <string>

namespace VoiceDeviceTest
{
    // ---- mic preview, driven from the launcher --------------------------------
    // Plays the named microphone straight back through the user's current speaker so
    // they can hear whether it is actually picking them up. Same loopback the in-game
    // Page Up/Page Down cycler uses: its own thread, bypassing ODIN entirely, so live
    // voice chat keeps running while a device is being auditioned.
    //
    // Returns false if the named device could not be found or opened. Starting a new
    // preview implicitly stops any previous one - there is only ever one session.
    bool StartMicPreview(const std::string& deviceName);
    void StopMicPreview();

    // Starts the background thread that polls the cycle/confirm/cancel keys. Safe to call
    // even when voice chat itself is disabled in config - device testing works independently.
    void Start();

    // Signals the device-test thread to exit. Called from DLL_PROCESS_DETACH.
    // Safe to call when never started.
    void Stop();

    // Shows the same on-screen toast popup the keybind picker uses (small borderless
    // always-on-top Win32 window, auto-closes). Exposed so the Settings > Audio tab's
    // device rows (SaveTracer.cpp's nav intercept) can give the same visible "saved"
    // feedback as the keybind picker.
    void ShowToast(const std::string& text);

    // Same toast, but stays visible for `holdMs` milliseconds instead of the default ~2s.
    // Used by the auto-updater so its status ("up to date", "downloading NN%", ...) is on
    // screen long enough to notice.
    void ShowToastFor(const std::string& text, unsigned int holdMs);
}
