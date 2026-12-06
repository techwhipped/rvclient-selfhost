#pragma once

// SweatyBots: better Battle Royale bots (navigation, climbing, a launch to the loot, water
// safety, players hunted once a bot is ready). Config.<mode>.ini SweatyBots=false turns the
// whole module off and the server behaves exactly as the kit without it.
//
// dllmain.cpp owns the hooks and calls in here; everything else lives in SweatyBots.cpp.

namespace CG { class UObject; class UFunction; class UWorld; class AActor; }

namespace SweatyBots
{
	// One line of Config.<mode>.ini. Returns true when the line was one of ours.
	bool ConfigLine(const char* line);

	// The master switch (SweatyBots=, default on).
	bool Enabled();

	// SweatyBotsTestMatch=true, test rig only: the server's own pawn stands in for a joined player
	// so bots spawn and the barge launches with nobody connected. Never on a public server.
	bool TestMatch();

	// Game thread, once per frame, from the TickFlush hook.
	void Tick(CG::UWorld* world, float deltaSeconds);

	// Game thread, from the ProcessEvent hook, before anything else looks at the call.
	// Returns true when the call must be dropped.
	bool OnProcessEvent(CG::UObject* object, CG::UFunction* function, void* parms);

	// The bot spawner's place on the barge deck, once ServerBot has put it there.
	void SetSpawnerDeck(float x, float y, float z);

	// How many bots are alive and how many of them are standing on the island. Between the
	// cannon firing and the last one landing, a server cannot take a new player: the match is
	// not a place anyone can be put yet. False when the module is off or no bot has been seen,
	// and the caller falls back to its own timer then.
	bool LandedCount(int* alive, int* landed);

	// Move a bot a player is about to take over onto real, walkable ground inside the ring and
	// away from the other players: the same destination and the same checked teleport a bot the
	// storm is about to take gets. False when the module is off, the character is not one of our
	// bots, or no such place was found, and the bot is then left where it stands. On true x, y
	// and z are where it now stands.
	bool MoveForTakeover(CG::AActor* pawn, float* x, float* y, float* z);

	// Is this bot standing still enough to be taken over: one of ours, on its feet (walking), not
	// climbing, falling, grabbing or on an errand. True for a character this module does not drive
	// (the caller then judges it by its movement alone).
	bool IsSteady(CG::AActor* pawn);
}

// Services dllmain.cpp provides to the module.
namespace Host
{
	void Log(const char* msg);
	// The match ring the kit chose (known from the first join, before the match is live).
	// False until it is chosen.
	bool RingChoice(float* x, float* y, float* z, float* radius);
	// True in a Battle Royale mode (Solos to Squads, Last Standing).
	bool IsBRMode();
	// True when both characters are on the same non-empty team (Duos, Trios, Squads).
	// False in Solos, where every team id is empty.
	bool SameTeam(CG::AActor* a, CG::AActor* b);
	// True while a player is taking this bot's body over (dllmain holds it in place for the state copy):
	// the module must not move, rescue, climb or fight with it then.
	bool TakeoverHeld(CG::AActor* pawn);
	// Kills a bot the way a normal death does (the game's own death entry). For a bot no rescue can
	// bring back to the island: alive, its team keeps the match going and can even win it.
	void RemoveStuckBot(CG::AActor* pawn);
}
