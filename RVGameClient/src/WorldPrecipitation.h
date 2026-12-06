#pragma once
namespace CG { class UWorld; class APlayerController; }
namespace WorldPrecipitation {
// GAME THREAD only, after HUD draw. Returns true when the 3D renderer is ready;
// false keeps the existing screen precipitation as a fallback.
bool Tick(CG::UWorld* world, CG::APlayerController* player, float rain, float snow, double seconds);
void Hide(CG::UWorld* world);
// How hard rain / snow falls: 1 light, 2 normal, 3 downpour (the server's weather line). Game thread.
void SetStrength(int strength);
}
