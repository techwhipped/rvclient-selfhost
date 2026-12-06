// WorldStorm.h - lightning in the world during a thunderstorm. Looks and sound only: no damage, no collision,
// nothing about play changes. The server picks each strike - where, when, how strong - and sends the same one to
// every player ("RVSPEC|L|..."), so everybody sees the same bolt in the same place; each player hears its thunder
// from where they stand, later the further away it is. The game has no lightning or thunder of its own: the bolt
// is drawn from the engine's cylinder and emissive material, the thunder is synthesized here (an original sound).
#pragma once
#include <string>

namespace CG { class UWorld; class APlayerController; }

namespace WorldStorm
{
	// "RVSPEC|L|<match>|<id>|<tx>,<ty>,<tz>|<gx>,<gy>,<gz>|<seed>|<strength 1-3>|<g ground / c cloud>". Any thread.
	void OnLine(const std::string& Line);

	// TEST BUILDS ONLY (the bridge takes WEATHER_STORM only with RV_TEST_BUILD): strikes made on this PC around the
	// camera, 0 off, 1 light, 2 normal, 3 heavy - to see and hear storms without a server; 4 = a test bolt straight
	// ahead every 6 s, held on 4 s (is a bolt drawn at all?). Any thread.
	void SetLocalTest(int Intensity);

	// Bracket Weather::DrawHud, including early returns. Remove the preceding frame's flash before
	// weather samples/writes its baseline, then apply this frame's flash after weather finishes.
	class SkyFrame
	{
	public:
		explicit SkyFrame(CG::UWorld* World);
		~SkyFrame();
		SkyFrame(const SkyFrame&) = delete;
		SkyFrame& operator=(const SkyFrame&) = delete;
	private:
		CG::UWorld* World;
	};

	// Game thread, every HUD frame (Weather::DrawHud): shows due strikes, fades them out, plays thunder.
	void Tick(CG::UWorld* World, CG::APlayerController* Player, double Seconds);
}
