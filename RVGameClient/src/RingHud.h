// RingHud.h - the ring timer at the top of the screen for a player who took over a bot.
//
// The game builds the match HUD and announces the ring during the barge and cannon start. A player who
// joins a running match in a bot's place skips all of that, so their timer stayed blank or wrong until the
// next ring started. The server tells their game where the ring is ("RVSPEC|G|<w|s>,<seconds left>",
// Server.dll TakeoverRingTell) and this hands it to the game's own timer widget, the same call the game
// makes when a ring starts holding or shrinking.
#pragma once
#include <string>

namespace CG { class ABP_InGameHUD_C; class APlayerController; }

namespace RingHud
{
	// The server's line: "RVSPEC|G|w,<seconds>" (the ring holds) or "RVSPEC|G|s,<seconds>" (it shrinks).
	void OnLine(const std::string& Line);

	// From the HUD draw (game thread): applies a line that arrived, once the timer widget exists.
	void Tick(CG::ABP_InGameHUD_C* Hud);
}

// The floor under a bot a player is taking over. The server holds the player's new character on the bot's
// spot until their own game has the floor there - a joiner's game can still be loading the roof, bridge or
// walkway the bot stood on, and a character let go too early dropped through it (live 2026-11-04). The
// server asks "RVSPEC|P|<id>|x,y,z"; this answers through ServerChangeName on our own controller with
// "#RVF|<id>|0" (asked, no floor yet) or "#RVF|<id>|1" (the floor is there). Only a server that asked ever
// gets an answer, so an older server never sees one as a name.
namespace TakeoverFloor
{
	// The server's question (ClientMessage, game thread). Pc = our controller that received it.
	void OnLine(const std::string& Line, CG::APlayerController* Pc);

	// From the HUD draw (game thread): looks again for the floor until it is there or the question is old.
	void Tick(CG::ABP_InGameHUD_C* Hud);
}

// "Ring Out In..." after a bot takeover. The game feeds its ring-out countdown widgets from the character it
// bound during the barge start; a player who takes over a bot gets a new character mid-match, so the
// countdown never showed for them unless the body came from their own barge (owner, 2026-11-16). The
// server arms the countdown on the new character as usual (replicated LastRingExitTimeStamp /
// ExpectedRingoutTimeStamp); after a takeover this reads them and hands the seconds to the same widget
// callbacks the game uses - only while the game's own value (USheikGameInfo::RingOutTimeUIDisplayed) is
// not following, so a character the game does track is never driven twice.
namespace RingOutHud
{
	// A takeover line arrived (RVSPEC|P or RVSPEC|G): watch this match's character from now on.
	void Arm();

	// From the HUD draw (game thread).
	void Tick(CG::ABP_InGameHUD_C* Hud);
}
