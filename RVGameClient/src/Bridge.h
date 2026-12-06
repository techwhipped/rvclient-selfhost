// Bridge.h - named-pipe server that lets the standalone rVclient app drive the
// injected DLL.
//
// The in-game text-chat overlay was removed (it never rendered reliably); the
// UI now lives in the external WinUI app, and this pipe is how it reaches the
// game. The in-game VOICE overlay is untouched - it still draws who is talking.
//
// Transport: \\.\pipe\rvclient-bridge, UTF-8, one message per line.
//
// THREADING - the rule that matters here:
//   The pipe runs on its own thread. Anything that touches a UObject (menus,
//   loadouts, presets) MUST NOT run there; those calls are game-thread-only and
//   FindObjects/ProcessEvent from the pipe thread will race and crash. So
//   HandleCommand only parses and QUEUES; Bridge::Tick() drains that queue on
//   the game thread, driven from Hook.cpp's per-tick dispatch under a crash
//   guard. Commands that touch nothing (MUTE) are handled inline.
//
//   DLL -> app
//     MSG|<channel>|<name>|<text>      chat message received
//     NEAR|<name>|<0|1>                player entered / left voice range
//     SRV|<host:port>                  connected server (empty = disconnected)
//     SELF|<name>                      our own display name
//     PRESET|<index>|<name>            a saved preset slot and its label
//     STATE|<key>|<value>              injection / match state, see below
//     ITEM|<type>|<id>|<label>|<icon>|<rarity>  one owned wardrobe item
//     ITEMS_END|<count>                catalog finished (app renders on this)
//     WORN|<type>|<id>                 one currently-equipped item
//     WORN_END                         equipped set finished
//     ICON_DONE|<id>                   icon PNG exported successfully
//     ICON_FAIL|<id>|<reason>          icon export failed (no_texture / no_function / export_noop)
//     STATE|loadoutsaved|1             active loadout persisted to disk
//
//   STATE keys currently sent:
//     insession|<0|1>                  in a match / voice session
//     preset|<1-3>                     the slot most recently applied
//     locker|<0|1>                     a live Locker Room is available
//
//   <type> is EAccessoryType as an int (see Sheik_Structs.h):
//     1 BodyShape  2 SkinColor  3 HeadShape  4 EyeColor  5 Hair
//     6 Accessory  7 Emote      8 Outfit     9 Tattoo   10 Makeup  11 Eyebrow
//   <icon> is the item's TextureAssetPath, used by the app to find a PNG that
//   was extracted from the paks offline (tools/extract_icons). Empty if none.
//
//   app -> DLL
//     SEND|<channel>|<text>            send a chat message
//     MUTE|<name>|<0|1>                mute / unmute a player
//     PRESET_SAVE|<index>              save current appearance to a preset
//     PRESET_LOAD|<index>              apply a preset
//     WEAR|<id>                        equip one item by accessory id
//     TAKE_OFF|<id>                    remove one item by accessory id
//     WARDROBE                         send ITEM.. / WORN.. (owned catalog)
//     REFRESH                          re-send SELF / PRESET / STATE
//     ICON|<id>|<full_png_path>        export one item's UTexture2D to a PNG
//     SAVE_LOADOUT                     persist the current active loadout to disk
//
// The app stages an outfit locally and only sends WEAR/TAKE_OFF when the user
// applies it, so browsing never touches the character.
//
// NOTE: there is no slot-indexed "inventory". A character is an appearance
// identity (BodyType, SkinColorId, Accessories, ...) - see LoadoutStore.h. Items
// are addressed by their accessory FName id, and WEAR/TAKE_OFF drive the Locker
// Room's own PreviewAccessory/RemoveAccessory + SaveCharacterLoadout path, which
// is why they require a live USheikLockerRoom (STATE|locker|1).
#pragma once

#include <string>
#include <vector>

namespace Bridge
{
    // Starts the pipe server thread. Safe to call once from DllMain. No-op if
    // already running. The app may connect and disconnect freely; the server
    // just waits for the next client.
    void Start();

    // Signals the pipe thread to exit and closes any connected pipe. Called
    // from DLL_PROCESS_DETACH so the process can terminate cleanly instead of
    // hanging on an infinite pipe-read loop. Safe to call when never started.
    void Stop();

    // Drains commands queued by the pipe thread. MUST be called from the game
    // thread only (Hook.cpp's tick dispatch). Cheap no-op when the queue is
    // empty, which is the common case.
    void Tick();

    // True while an app is connected. Callers use this to skip work nobody is
    // listening for (e.g. building a snapshot).
    bool IsConnected();

    // Queue one line for the connected app. Thread-safe; drops the line when no
    // app is connected rather than blocking the game thread.
    void Send(const std::string& line);

    // Push the current snapshot (SELF / PRESET / STATE) to the app. Game-thread
    // only - it reads preset names and player state. Called on REFRESH and when
    // a preset is applied.
    void SendSnapshot();

    // Push the owned-item catalog and the currently-worn set (ITEM.. /
    // ITEMS_END / WORN.. / WORN_END). Game-thread only; needs a live
    // USheikAccessorySystem, so it reports an empty catalog before the frontend
    // has finished loading.
    void SendWardrobe();

    // Apply any WEAR requests that arrived while no Locker Room existed.
    // No-op unless a Locker Room with a live preview actor is present, so it is
    // safe to call on the Locker-Room-became-visible edge. Game-thread only.
    void FlushPendingWear();

    // True if this player has been muted from the app. Voice and text both
    // consult this, so one mute covers both.
    bool IsMuted(const std::string& playerName);
    std::vector<std::string> MutedNames(); // legacy text+voice blocks; snapshot, no borrowed references
}
