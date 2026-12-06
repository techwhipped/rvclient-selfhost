// StatsOverlay.h - FPS and network health rows in the game's Settings > Game tab,
// plus the in-game HUD readout they control.
#pragma once

namespace CG
{
	class UObject;
	class UFunction;
}
struct sockaddr;

namespace StatsOverlay
{
	// Called from the ProcessEvent hook after the original function has run.
	// Adds the settings rows when the Game tab is built or activated, and draws
	// the overlay after BP_InGameHUD_C::ReceiveDrawHUD.
	void OnPostProcessEvent(CG::UObject* Object, CG::UFunction* Function, void* Parms);

	// The game's Create Restricted Match screen is up: put Max Players / Bots / Launch When Full
	// under its Match Mode row (the live row, game thread). Once per row instance.
	void AttachCreateScreenRows(CG::UObject* MatchModeRow);

	// A packet the game is sending (Socket is a SOCKET, To may be null). WineSockFix calls this from
	// its own sendto / WSASendTo handlers: under Wine it hooks those two first, and one function can
	// carry only one hook, so the ping probe learns the game server's address through it instead.
	void NotePacket(unsigned long long Socket, const ::sockaddr* To);

	// The server says its holiday decorations are on ("RVSPEC|D|1"): load the island's HQ4 sections in this
	// world (once per world).
	void PinHolidayDecorations();
}
