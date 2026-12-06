// NightLights.h - the island's lamps come on for sunset and night and go off with the sunrise (owner 2026-11-01).
//
// The road and street lamps have no "on" version in the game (plain material, no glow), so they get a real
// light: a pool of warm point lights, no shadows, moved to the lamps nearest the camera. The few lamps and signs
// that do have an ON material in the game (the Times Square light, the pose-spot neon tubes) are switched to it
// instead. Looks only; follows Weather::LampLevel().
#pragma once

namespace NightLights
{
	// After BP_InGameHUD_C::ReceiveDrawHUD (game thread).
	void Tick();
}
