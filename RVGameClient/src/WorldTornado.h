// WorldTornado.h - a tornado during a thunderstorm. The server decides where it is and throws the characters it
// catches; this only draws it. The game has no tornado of its own, so the funnel is built from the game's smoke
// and dust effects orbiting a moving centre (their smoke trails form the spiral).
#pragma once

namespace CG { class UWorld; class APlayerController; }

namespace WorldTornado
{
	// TEST BUILDS ONLY (the bridge takes it only with RV_TEST_BUILD): a looks-only tornado wandering 150 m in front
	// of the camera, which also cycles the candidate smoke / dust effects (each named in the log) for the look test.
	// Nothing about play changes - only the server can throw anyone. Any thread.
	void SetLocalTest(bool On);

	// Game thread, every HUD frame (Weather::DrawHud).
	void Tick(CG::UWorld* World, CG::APlayerController* Player, double Seconds);
}
