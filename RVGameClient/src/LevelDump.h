// LevelDump.h - DEV-ONLY: writes the running world's levels + grabbable items to RVLevelDump.json.
// Inactive unless RVLevelDump.flag exists next to the game exe. See LevelDump.cpp.
#pragma once

namespace LevelDump
{
	void Tick();   // game thread, every frame
}
