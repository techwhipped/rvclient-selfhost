// PatchStubs.cpp - no-op shims for modules the PatchClient build doesn't carry.
//
// Voice.cpp calls VoiceDeviceTest::ShowToast for the mute-hotkey confirmation.
// VoiceDeviceTest.cpp itself (in-game device test UI + mic loopback) is not
// compiled into this build - see PatchBridge.cpp's MICTEST note. These stubs
// satisfy the linker so the voice stack stands alone.

#include "pch.h"
#include "VoiceDeviceTest.h"
#include <string>

namespace VoiceDeviceTest
{
    void ShowToast(const std::string&) {}
    void ShowToastFor(const std::string&, unsigned int) {}
}
