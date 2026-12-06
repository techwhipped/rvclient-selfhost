// ShutdownGuard.h - a single process-wide "the game is closing" flag.
//
// The client has no DLL_PROCESS_DETACH handling and no teardown signal from the engine, so
// disk writes that fire on "screen became visible again" transitions (SyncLoadout/SyncEmotes)
// can also run while the game is tearing down - reading half-cleared game state and truncating
// the saved-appearance / saved-emotes files with garbage. Anything that persists to disk checks
// IsShuttingDown() first and skips the write; the last good in-session save already covers the
// user. Set from two independent triggers (Updater's own close burst, and a WNDPROC subclass on
// the game's main window watching WM_CLOSE/WM_ENDSESSION) - either one is enough.
//
// Deliberately depends on nothing (no SDK.h, no MinHook) so LoadoutStore can include it freely.
#pragma once

namespace ShutdownGuard
{
	// Idempotent, one-way. Safe to call from any thread.
	void MarkShuttingDown();

	// Cheap relaxed atomic load - safe from any thread.
	bool IsShuttingDown();
}
