// Weather.h - weather zones on the island: rain, snow or sun in a few round areas, picked by the server for
// each match ("RVSPEC|W|..."). Looks only - nothing about play changes. Rumbleverse has no weather of its
// own. Local test builds use WorldPrecipitation for depth-tested rain/snow meshes; the HUD keeps the
// lighting tints and the previous screen precipitation as a fallback. Weather timing still comes from the server.
#pragma once
#include <string>

namespace CG { class ABP_InGameHUD_C; }

namespace Weather
{
	// The server's line for this match: "RVSPEC|W|<match>|<kind>,<x>,<y>,<radius>;..." (kind R / S / U).
	void SetZones(const std::string& Line);

	// After BP_InGameHUD_C::ReceiveDrawHUD (game thread): draws the zone the camera is in, if any.
	void DrawHud(CG::ABP_InGameHUD_C* Hud);

	// How far the island's lamps should be on, 0..1: on for sunset and night, off by the end of sunrise, faded
	// with the weather's own changes (NightLights). 0 when the server sends no island-wide weather.
	float LampLevel();

	// How far it is night, 0..1 (night and night with snow; faded with the changes) - the characters' fill light.
	float NightLevel();

	// The island sun's own intensity before the weather touched it (0 until the first lighting pass).
	float SunBaseIntensity();

	// TEST BUILDS ONLY (the bridge takes it only with RV_TEST_BUILD): this screen shows Kind (A D T N R S B C E F G M)
	// at Strength 1..3 instead of the server's weather, in every match until it is cleared. Kind 0 = follow the
	// server again. Nothing leaves this PC - other players keep the server's weather. Any thread.
	void SetLocalOverride(char Kind, int Strength);
}
