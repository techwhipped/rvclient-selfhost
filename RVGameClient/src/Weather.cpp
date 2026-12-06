// Weather.cpp - see Weather.h.
#include "pch.h"
#include "Weather.h"
#include "WorldPrecipitation.h"
#include "WorldStorm.h"
#include "WorldTornado.h"
#include "WeatherParticles.h"
#include "Logger.h"

#include "SDK/BP_InGameHUD_Classes.h"
#include "SDK/Engine_Classes.h"
#include "SDK/Engine_Params.h"
#include "SDK/BP_Sky_Sphere_Classes.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

using namespace CG;

namespace
{
	// Kinds: A sunrise, D day (the game's own lighting, nothing added), R rain, S snow, T sunset, N night, M night with snow,
	// U sun (older servers; drawn as day). Zones (older servers) carry a centre and radius; radius 0 = whole island.
	struct Zone { char Kind = 0; float X = 0, Y = 0, Radius = 0; int Strength = 2; };   // 1 light, 2 normal, 3 downpour

	std::mutex g_Mx;
	std::vector<Zone> g_Zones;
	std::string g_Match;
	UWorld* g_ZonesWorld = nullptr;
	char g_Inside = 0;   // the kind last logged as "entered" (zones)

	// The whole-island weather and the change into it: Prev fades out while Cur fades in over kChangeSec.
	char g_Prev = 'D', g_Cur = 'D';
	double g_ChangeAt = -1000.0;
	constexpr double kChangeSec = 25.0;
	// Switched off from the panel ("O" from the server): back to the game's own look, quicker than a
	// ring change - 25 s felt too long for an off switch (owner, 2026-11-02).
	constexpr double kOffSec = 5.0;
	double g_FadeSec = kChangeSec;   // the fade in progress (guarded by g_Mx)
	constexpr float kFade = 4000.0f;   // zone edge

	float Clamp01(float V) { return V < 0.0f ? 0.0f : (V > 1.0f ? 1.0f : V); }
	float Lerp(float A, float B, float T) { return A + (B - A) * T; }
	FLinearColor Lerp(const FLinearColor& A, const FLinearColor& B, float T)
	{
		return FLinearColor(Lerp(A.R, B.R, T), Lerp(A.G, B.G, T), Lerp(A.B, B.B, T), Lerp(A.A, B.A, T));
	}

	float Hash01(uint32_t I)
	{
		I ^= I >> 16; I *= 0x7feb352du; I ^= I >> 15; I *= 0x846ca68bu; I ^= I >> 16;
		return (I & 0xFFFFFF) / 16777216.0f;
	}

	double Seconds()
	{
		using namespace std::chrono;
		static const auto Start = steady_clock::now();
		return duration<double>(steady_clock::now() - Start).count();
	}

	const char* KindName(char K)
	{
		switch (K)
		{
		case 'R': return "rain"; case 'S': return "snow"; case 'T': return "sunset"; case 'N': return "night";
		case 'M': return "night with snow"; case 'U': return "sun"; case 'D': return "day"; case 'A': return "sunrise";
		case 'B': return "sunrise with rain"; case 'C': return "sunrise with snow"; case 'E': return "sunset with rain";
		case 'F': return "sunset with snow"; case 'G': return "night with rain";
		default: return "none";
		}
	}
	bool Rains(char K) { return WeatherParticles::IsRainKind(K); }
	bool Snows(char K) { return WeatherParticles::IsSnowKind(K); }
	// The time of day under a mix (B / C -> sunrise, E / F -> sunset, G / M -> night; R / S are daytime).
	char TimeOf(char K)
	{
		switch (K) { case 'B': case 'C': return 'A'; case 'E': case 'F': return 'T'; case 'G': case 'M': return 'N'; default: return K; }
	}
	bool Dark(char K) { return TimeOf(K) == 'N'; }

	// ---------------------------------------------------------------- the screen layer (HUD canvas)

	// Tints go through the canvas with an explicit blend: AHUD::DrawRect only darkens. Additive adds the colour as
	// it is (alpha unused), so its strength goes into the colour. A null texture is the engine's white texture.
	void Fill(AHUD* Hud, const FLinearColor& Color, float X, float Y, float W, float H, EBlendMode Blend)
	{
		const FLinearColor C = Blend == EBlendMode::BLEND_Additive
			? FLinearColor(Color.R * Color.A, Color.G * Color.A, Color.B * Color.A, 1.0f) : Color;
		Hud->Canvas->K2_DrawTexture(nullptr, FVector2D(X, Y), FVector2D(W, H), FVector2D(0, 0), FVector2D(1, 1),
			C, Blend, 0.0f, FVector2D(0.5f, 0.5f));
	}

	// Rain on the glass: two layers of slanted streaks - many thin far ones and fewer long near ones - over a
	// grey wash. The 3D drops and splashes in the world come from the particles below.
	// Wash: the grey layer's strength - lighter at night, where the night look already darkens the picture.
	void DrawRain(AHUD* Hud, float W, float H, float Amount, float Scale, double T, bool ScreenParticles, float Wash)
	{
		Fill(Hud, FLinearColor(0.20f, 0.23f, 0.28f, Wash * Amount), 0, 0, W, H, EBlendMode::BLEND_Translucent);
		if (!ScreenParticles) return;
		const float Slant = 0.22f;
		for (int Layer = 0; Layer < 2; ++Layer)
		{
			const bool Near = Layer == 1;
			const int Count = static_cast<int>((Near ? 70 : 320) * Amount);
			const float Len = (Near ? 70.0f : 26.0f) * Scale;
			const float Thick = (Near ? 1.6f : 0.9f) * Scale;
			for (int i = 0; i < Count; ++i)
			{
				const uint32_t K = static_cast<uint32_t>(i * 7 + Layer * 100003);
				const float Speed = (Near ? 2600.0f : 1500.0f) * (0.8f + 0.4f * Hash01(K + 1)) * Scale;
				const float X = Hash01(K + 2) * (W + Len * Slant);
				const float Y = static_cast<float>(std::fmod(Hash01(K + 3) * (H + Len) + T * Speed, H + Len)) - Len;
				const float A = (Near ? 0.30f : 0.18f) * (0.6f + 0.4f * Hash01(K + 4)) * Amount;
				Hud->DrawLine(X, Y, X - Len * Slant, Y + Len, FLinearColor(0.78f, 0.84f, 0.95f, A), Thick);
			}
		}
	}

	UTexture2D* FlakeTexture();   // below, with the other assets

	// Falling flakes: different sizes, drifting side to side as they fall. Each is the game's soft round dot
	// (T_SheikUI_Circle_x32) - plain filled squares read as square "snow" (2026-10-31); squares stay only as the
	// fallback if the texture cannot load. A few big near flakes fall faster than the many small far ones.
	void DrawSnow(AHUD* Hud, float W, float H, float Amount, float Scale, double T, bool ScreenParticles)
	{
		Fill(Hud, FLinearColor(0.85f, 0.90f, 1.0f, 0.05f * Amount), 0, 0, W, H, EBlendMode::BLEND_Additive);
		if (!ScreenParticles) return;
		UTexture2D* Dot = FlakeTexture();
		const int Count = static_cast<int>(200 * Amount);
		for (int i = 0; i < Count; ++i)
		{
			const bool Near = i % 8 == 0;
			const float Size = (Near ? 9.0f + 7.0f * Hash01(i * 5 + 1) : 3.0f + 4.0f * Hash01(i * 5 + 1)) * Scale;
			const float Speed = (Near ? 140.0f + 90.0f * Hash01(i * 5 + 2) : 45.0f + 80.0f * Hash01(i * 5 + 2)) * Scale;
			const float Sway = (Near ? 34.0f : 20.0f) * Scale * static_cast<float>(std::sin(T * (0.5 + Hash01(i * 5 + 3)) + i));
			const float X = Hash01(i * 5 + 4) * W + Sway;
			const float Y = static_cast<float>(std::fmod(Hash01(i * 5 + 5) * (H + Size) + T * Speed, H + Size)) - Size;
			const float A = (Near ? 0.55f : 0.45f + 0.4f * Hash01(i)) * Amount;
			if (Dot)
				Hud->Canvas->K2_DrawTexture(Dot, FVector2D(X, Y), FVector2D(Size, Size), FVector2D(0, 0), FVector2D(1, 1),
					FLinearColor(1.0f, 1.0f, 1.0f, A), EBlendMode::BLEND_Translucent, 0.0f, FVector2D(0.5f, 0.5f));
			else
				Fill(Hud, FLinearColor(1.0f, 1.0f, 1.0f, A), X, Y, Size * 0.5f, Size * 0.5f, EBlendMode::BLEND_Additive);
		}
	}

	void DrawSunrise(AHUD* Hud, float W, float H, float Amount)
	{
		// Softer and lighter than sunset: a pink-gold morning wash.
		Fill(Hud, FLinearColor(1.0f, 0.72f, 0.55f, 0.08f * Amount), 0, 0, W, H, EBlendMode::BLEND_Translucent);
	}

	void DrawSunset(AHUD* Hud, float W, float H, float Amount)
	{
		Fill(Hud, FLinearColor(1.0f, 0.45f, 0.18f, 0.10f * Amount), 0, 0, W, H, EBlendMode::BLEND_Translucent);
	}

	void DrawNight(AHUD* Hud, float W, float H, float Amount)
	{
		// Keeps it night where the game's auto exposure brightens the picture back up.
		// 0.30 made the night too dark to read the ground, stairs and fighters (2026-11-04): a light blue layer now,
		// the darkness comes from the dimmer sun / sky light.
		// 0.12 let the night read as day at sea (2026-11-05 11:20); 0.20 sits between that and the first 0.30.
		Fill(Hud, FLinearColor(0.02f, 0.04f, 0.12f, 0.20f * Amount), 0, 0, W, H, EBlendMode::BLEND_Translucent);
	}

	void DrawKind(AHUD* Hud, char K, float W, float H, float Amount, float Scale, double T, bool ScreenParticles = true)
	{
		if (Amount <= 0.01f) return;
		if (Dark(K)) DrawNight(Hud, W, H, Amount);
		if (TimeOf(K) == 'T') DrawSunset(Hud, W, H, Amount);
		if (TimeOf(K) == 'A') DrawSunrise(Hud, W, H, Amount);
		if (Rains(K)) DrawRain(Hud, W, H, Amount, Scale, T, ScreenParticles, Dark(K) ? 0.06f : 0.18f);
		if (Snows(K)) DrawSnow(Hud, W, H, Amount, Scale, T, ScreenParticles);
	}

	// ---------------------------------------------------------------- the world's own lighting

	// How each kind lights the island. Has = 0 leaves the game's own value; a change blends between the two
	// kinds' results. Day has nothing, so it is exactly the game's lighting.
	struct Look
	{
		float Has = 0;                       // 0 = day
		float SunMul = 1; FLinearColor SunCol{ 1, 1, 1, 1 };
		float SkyMul = 1; FLinearColor SkyCol{ 1, 1, 1, 1 };
		FLinearColor Fog{ 0, 0, 0, 1 };
		float SunHeight = 0; float Stars = 0;
		float Exposure = 0;                  // added to the game's exposure bias
		// Multipliers on the game's own values - 1 leaves them as they are (every kind but rain).
		float FogDensityMul = 1, FogStartMul = 1;   // height fog: thicker, and starting closer to the camera
		float CloudMul = 1, SunDiscMul = 1;         // sky dome: cloud opacity, brightness of the sun disc
		// Overcast (owner 2026-11-03: "more clouds"): 0..1 of the sky dome's own colours replaced by these fixed
		// grey ones - zenith, horizon, clouds - instead of the colours the dome takes from the sun's position.
		float Overcast = 0;
		FLinearColor OvZenith{ 0, 0, 0, 1 }, OvHorizon{ 0, 0, 0, 1 }, OvCloud{ 0, 0, 0, 1 };
	};

	// A grey overcast sky for rain / snow (Amount 0..1 of it). Snow's grey is a little lighter than rain's, but
	// not bright (owner 2026-11-03: "snow ... less bright").
	void SetOvercast(Look& L, bool Snow, float Amount)
	{
		L.Overcast = Amount;
		L.OvZenith = Snow ? FLinearColor{ 0.34f, 0.36f, 0.41f, 1 } : FLinearColor{ 0.28f, 0.31f, 0.36f, 1 };
		L.OvHorizon = Snow ? FLinearColor{ 0.50f, 0.52f, 0.57f, 1 } : FLinearColor{ 0.48f, 0.51f, 0.56f, 1 };
		L.OvCloud = Snow ? FLinearColor{ 0.58f, 0.60f, 0.64f, 1 } : FLinearColor{ 0.55f, 0.57f, 0.61f, 1 };
	}

	// How bright the night is, dry and wet. The first night (sun 0.07, sky 0.20, exposure -1.0, a 0.30 blue layer,
	// wet nights darker still) left the ground, stairs and fighters unreadable (2026-11-04). The wet night is set
	// on its own so the rain / snow cannot take the night back below what is readable.
	struct NightPreset { float Sun, Sky, Exposure, FogDensityMul, FogStartMul; };
	// Exposure -0.40 / -0.45 was too little (local test 2026-11-05 11:20, barge at sea): the auto exposure brought the
	// dim night straight back up and it read as daylight. Halfway back toward the first night's -1.0.
	constexpr NightPreset kNightDry{ 0.14f, 0.40f, -0.75f, 1.0f, 1.0f };
	constexpr NightPreset kNightWet{ 0.12f, 0.35f, -0.80f, 1.5f, 0.65f };

	// A time of day's look under rain or snow: a dimmer sun and sky, the fog pulled toward grey (not at night -
	// it stays the dark night blue, at kNightWet), thicker and closer, a heavily clouded, mostly grey sky (most of
	// the sunrise / sunset colour gone, the night sky kept) with the sun disc mostly hidden.
	Look Wet(Look L, bool Snow, bool Night)
	{
		L.CloudMul = 5.0f; L.SunDiscMul = 0.3f;
		if (Night)
		{
			L.SunMul = kNightWet.Sun; L.SkyMul = kNightWet.Sky; L.Exposure = kNightWet.Exposure;
			L.FogDensityMul = kNightWet.FogDensityMul; L.FogStartMul = kNightWet.FogStartMul;
			return L;
		}
		L.SunMul *= Snow ? 0.4f : 0.5f;
		L.SkyMul *= Snow ? 0.7f : 0.8f;
		const FLinearColor Grey = Snow ? FLinearColor{ 0.45f, 0.48f, 0.53f, 1 } : FLinearColor{ 0.40f, 0.43f, 0.48f, 1 };
		L.Fog = { L.Fog.R + (Grey.R - L.Fog.R) * 0.6f, L.Fog.G + (Grey.G - L.Fog.G) * 0.6f, L.Fog.B + (Grey.B - L.Fog.B) * 0.6f, 1 };
		SetOvercast(L, Snow, 0.7f);
		L.FogDensityMul = 3.0f; L.FogStartMul = 0.35f;
		L.Exposure -= Snow ? 0.5f : 0.3f;
		return L;
	}

	Look LookOf(char K)
	{
		Look L;
		switch (K)
		{
		case 'R':   // overcast
			// Heavier than before (owner 2026-11-03: the rain match looked like a sunny day): darker grey light,
			// thick grey fog that starts close so the distance washes out, cloudy sky, the sun disc mostly hidden.
			L = { 1, 0.25f, { 0.70f, 0.75f, 0.85f, 1 }, 0.60f, { 0.65f, 0.70f, 0.80f, 1 }, { 0.40f, 0.43f, 0.48f, 1 }, 0.20f, 0, -0.6f };
			L.FogDensityMul = 3.5f; L.FogStartMul = 0.3f; L.CloudMul = 5.0f; L.SunDiscMul = 0.2f;
			SetOvercast(L, false, 0.85f);   // a grey sky full of cloud
			break;
		case 'S':   // cold grey, foggy
			// Overcast snow light. Still "way too bright" at 0.45 sun (owner 2026-11-03), and wanted foggier: a dimmer,
			// cooler light, thick grey-white fog that starts close, a cloudy sky with the sun disc mostly hidden.
			// Less bright again (owner 2026-11-03): sun 0.30 -> 0.20, a dimmer sky light, darker exposure and fog.
			L = { 1, 0.20f, { 0.78f, 0.84f, 0.95f, 1 }, 0.45f, { 0.78f, 0.84f, 0.95f, 1 }, { 0.45f, 0.48f, 0.53f, 1 }, 0.15f, 0, -1.1f };
			L.FogDensityMul = 4.0f; L.FogStartMul = 0.25f; L.CloudMul = 5.0f; L.SunDiscMul = 0.15f;
			SetOvercast(L, true, 0.85f);
			break;
		case 'A':   // sunrise: a low pink-gold sun, pale morning haze, the last stars fading
			L = { 1, 0.75f, { 1.00f, 0.75f, 0.60f, 1 }, 0.75f, { 1.00f, 0.82f, 0.75f, 1 }, { 0.75f, 0.62f, 0.58f, 1 }, 0.12f, 0.3f, -0.2f };   // last stars fading at dawn
			break;
		case 'T':   // sunset
			L = { 1, 0.70f, { 1.00f, 0.55f, 0.30f, 1 }, 0.70f, { 1.00f, 0.70f, 0.55f, 1 }, { 0.60f, 0.35f, 0.25f, 1 }, 0.08f, 0.3f, -0.3f };   // first stars at dusk
			break;
		case 'N':   // night at kNightDry; characters also get their own fill light (NightLights), and the fog stays
			// dark blue, not black, so silhouettes show against it
			L = { 1, kNightDry.Sun, { 0.55f, 0.65f, 1.00f, 1 }, kNightDry.Sky, { 0.50f, 0.60f, 0.95f, 1 }, { 0.05f, 0.08f, 0.18f, 1 }, -0.7f, 3.5f, kNightDry.Exposure };   // stars (T_Sky_Stars) bright enough to read through the night tint
			break;
		// The mixes (owner 2026-11-03: "rain / snow in the morning, at night, ..."): the time of day's own look,
		// made wet - see Wet() above.
		case 'B': L = Wet(LookOf('A'), false, false); break;   // sunrise with rain
		case 'C': L = Wet(LookOf('A'), true, false); break;    // sunrise with snow
		case 'E': L = Wet(LookOf('T'), false, false); break;   // sunset with rain
		case 'F': L = Wet(LookOf('T'), true, false); break;    // sunset with snow
		case 'G': L = Wet(LookOf('N'), false, true); break;    // night with rain
		case 'M': L = Wet(LookOf('N'), true, true); break;     // night with snow
		default: break;
		}
		return L;
	}

	// The game's own values, read the first time each object is seen in this world.
	struct Orig { float F = 0; FLinearColor C{ 1, 1, 1, 1 }; float G = 0; bool B = false; float H = 0; float I = 0; };
	std::unordered_map<UObject*, Orig> g_Orig;
	struct SkyColours { FLinearColor Zenith, Horizon, Cloud; };   // the sky dome's own colours, for the overcast blend
	std::unordered_map<UObject*, SkyColours> g_SkyColours;
	UWorld* g_LightWorld = nullptr;
	// The island sun's own intensity in this world: the brightest directional light's original value (never one
	// we already dimmed). 0 until known - the character fill light stays off until then.
	float g_SunBase = 0.0f;

	FLinearColor FromFColor(const FColor& C)
	{
		return FLinearColor(C.R / 255.0f, C.G / 255.0f, C.B / 255.0f, 1.0f);
	}

	// One value as the blend of two kinds over the game's own: each kind's value is (game -> kind) by its Has,
	// then the old kind's result fades into the new one's.
	float Mix(float Game, float A, float AHas, float B, float BHas, float T)
	{
		return Lerp(Lerp(Game, A, AHas), Lerp(Game, B, BHas), T);
	}
	FLinearColor Mix(const FLinearColor& Game, const FLinearColor& A, float AHas, const FLinearColor& B, float BHas, float T)
	{
		return Lerp(Lerp(Game, A, AHas), Lerp(Game, B, BHas), T);
	}

	void ApplyLighting(UWorld* World, char PrevK, char CurK, float T)
	{
		UGameplayStatics* GS = UObject::FindObject<UGameplayStatics>();
		if (!GS) return;
		if (World != g_LightWorld) { g_LightWorld = World; g_Orig.clear(); g_SkyColours.clear(); g_SunBase = 0.0f; }
		const Look A = LookOf(PrevK), B = LookOf(CurK);
		int Suns = 0, Skies = 0, Fogs = 0, Domes = 0, Volumes = 0;

		TArray<AActor*> Lights;
		GS->GetAllActorsOfClass(World, ADirectionalLight::StaticClass(), &Lights);
		for (int32_t I = 0; I < Lights.Count(); ++I)
		{
			ULightComponent* L = Lights[I] ? static_cast<ALight*>(Lights[I])->LightComponent : nullptr;
			if (!L) continue;
			auto It = g_Orig.find(L);
			if (It == g_Orig.end()) It = g_Orig.emplace(L, Orig{ L->Intensity, FromFColor(L->LightColor) }).first;
			// The character fill light is scaled from it. Our own fill is on the camera manager, not a
			// directional light actor, so it is never one of these.
			const float Own = It->second.F;
			if (std::isfinite(Own) && Own > 0.0f && Own < 1.0e5f && Own > g_SunBase) g_SunBase = Own;
			L->SetIntensity(Mix(It->second.F, It->second.F * A.SunMul, A.Has, It->second.F * B.SunMul, B.Has, T));
			L->SetLightColor(Mix(It->second.C, A.SunCol, A.Has, B.SunCol, B.Has, T), true);
			++Suns;
		}
		TArray<AActor*> SkyLights;
		GS->GetAllActorsOfClass(World, ASkyLight::StaticClass(), &SkyLights);
		for (int32_t I = 0; I < SkyLights.Count(); ++I)
		{
			USkyLightComponent* S = SkyLights[I] ? static_cast<ASkyLight*>(SkyLights[I])->LightComponent : nullptr;
			if (!S) continue;
			auto It = g_Orig.find(S);
			if (It == g_Orig.end()) It = g_Orig.emplace(S, Orig{ S->Intensity, FromFColor(S->LightColor) }).first;
			S->SetIntensity(Mix(It->second.F, It->second.F * A.SkyMul, A.Has, It->second.F * B.SkyMul, B.Has, T));
			S->SetLightColor(Mix(It->second.C, A.SkyCol, A.Has, B.SkyCol, B.Has, T));
			++Skies;
		}
		TArray<AActor*> Fog;
		GS->GetAllActorsOfClass(World, AExponentialHeightFog::StaticClass(), &Fog);
		for (int32_t I = 0; I < Fog.Count(); ++I)
		{
			UExponentialHeightFogComponent* F = Fog[I] ? static_cast<AExponentialHeightFog*>(Fog[I])->Component : nullptr;
			if (!F) continue;
			auto It = g_Orig.find(F);
			// FogDensity is the component's first property (+0x208, an unnamed gap in this SDK); StartDistance is named.
			float& Density = *reinterpret_cast<float*>(reinterpret_cast<char*>(F) + 0x208);
			if (It == g_Orig.end()) It = g_Orig.emplace(F, Orig{ Density, F->FogInscatteringColor, F->StartDistance }).first;
			F->SetFogInscatteringColor(Mix(It->second.C, A.Fog, A.Has, B.Fog, B.Has, T));
			F->SetFogDensity(Mix(It->second.F, It->second.F * A.FogDensityMul, A.Has, It->second.F * B.FogDensityMul, B.Has, T));
			F->SetStartDistance(Mix(It->second.G, It->second.G * A.FogStartMul, A.Has, It->second.G * B.FogStartMul, B.Has, T));
			++Fogs;
		}
		TArray<AActor*> SkyDomes;
		GS->GetAllActorsOfClass(World, ABP_Sky_Sphere_C::StaticClass(), &SkyDomes);
		for (int32_t I = 0; I < SkyDomes.Count(); ++I)
		{
			auto* Sky = static_cast<ABP_Sky_Sphere_C*>(SkyDomes[I]);
			if (!Sky) continue;
			auto It = g_Orig.find(Sky);
			if (It == g_Orig.end())
				It = g_Orig.emplace(Sky, Orig{ Sky->Sunheight, FLinearColor(), Sky->Starsbrightness, Sky->Colorsdeterminedbysunposition,
					Sky->Cloudopacity, Sky->Sunbrightness }).first;
			const float Weather = Mix(0.0f, 1.0f, A.Has, 1.0f, B.Has, T);
			// Overcast: the dome's own sky colours (kept the first time it is seen) blended toward the look's greys;
			// past half overcast the colours are ours, not the ones the dome would take from the sun's position.
			auto Sc = g_SkyColours.find(Sky);
			if (Sc == g_SkyColours.end()) Sc = g_SkyColours.emplace(Sky, SkyColours{ Sky->ZenithColor, Sky->Horizoncolor, Sky->Cloudcolor }).first;
			const float Ov = Mix(0.0f, A.Overcast, A.Has, B.Overcast, B.Has, T);
			Sky->ZenithColor = Mix(Sc->second.Zenith, A.OvZenith, A.Has * A.Overcast, B.OvZenith, B.Has * B.Overcast, T);
			Sky->Horizoncolor = Mix(Sc->second.Horizon, A.OvHorizon, A.Has * A.Overcast, B.OvHorizon, B.Has * B.Overcast, T);
			Sky->Cloudcolor = Mix(Sc->second.Cloud, A.OvCloud, A.Has * A.Overcast, B.OvCloud, B.Has * B.Overcast, T);
			Sky->Colorsdeterminedbysunposition = Ov > 0.5f ? false : Weather > 0.01f ? true : It->second.B;
			Sky->Sunheight = Mix(It->second.F, A.SunHeight, A.Has, B.SunHeight, B.Has, T);
			Sky->Starsbrightness = Mix(It->second.G, A.Stars, A.Has, B.Stars, B.Has, T);
			Sky->Cloudopacity = Mix(It->second.H, It->second.H * A.CloudMul, A.Has, It->second.H * B.CloudMul, B.Has, T);
			Sky->Sunbrightness = Mix(It->second.I, It->second.I * A.SunDiscMul, A.Has, It->second.I * B.SunDiscMul, B.Has, T);
			Sky->RefreshMaterial();
			++Domes;
		}
		TArray<AActor*> Vols;
		GS->GetAllActorsOfClass(World, APostProcessVolume::StaticClass(), &Vols);
		for (int32_t I = 0; I < Vols.Count(); ++I)
		{
			auto* V = static_cast<APostProcessVolume*>(Vols[I]);
			if (!V || !V->bUnbound) continue;
			auto It = g_Orig.find(V);
			if (It == g_Orig.end())
				It = g_Orig.emplace(V, Orig{ V->Settings.AutoExposureBias, FLinearColor(), 0, (bool)V->Settings.bOverride_AutoExposureBias }).first;
			const float Was = It->second.B ? It->second.F : 0.0f;
			const float Delta = Mix(0.0f, A.Exposure, A.Has, B.Exposure, B.Has, T);
			if (!It->second.B && std::fabs(Delta) < 0.01f) { V->Settings.bOverride_AutoExposureBias = 0; continue; }
			V->Settings.bOverride_AutoExposureBias = 1;
			V->Settings.AutoExposureBias = Was + Delta;
			++Volumes;
		}
		static UWorld* s_Logged = nullptr;
		if (s_Logged != World)
		{
			s_Logged = World;
			RVLog::Line("Weather", "lighting: " + std::to_string(Suns) + " sun(s), " + std::to_string(Skies) + " sky light(s), " +
				std::to_string(Fogs) + " fog(s), " + std::to_string(Domes) + " sky dome(s), " + std::to_string(Volumes) + " exposure volume(s)");
		}
	}

	bool ApplyLightingGuarded(UWorld* World, char PrevK, char CurK, float T)
	{
		__try { ApplyLighting(World, PrevK, CurK, T); return true; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	// ---------------------------------------------------------------- particles in the world

	// Rain: the game's dripping-water effect (P_WaterDrip: drops falling under gravity, a splash and ripple where
	// they land) placed in a ring above the player with its "Spawn Rate" turned up. Snow: the snowball machine's
	// snow (P_SnowMachineGenerating_Large) around the player at a few heights - the game has no falling-snow
	// effect, the 2D flakes above do the falling. Both follow the player's character and are rebuilt when it
	// changes; the game frees them with the character.
	const wchar_t* const kRainFx = L"/Game/VFX/Environment/Water/ParticleSystem/P_WaterDrip.P_WaterDrip";
	const wchar_t* const kSnowFx = L"/Game/VFX/Environment/LTE/Snowfall/P_SnowMachineGenerating_Large.P_SnowMachineGenerating_Large";

	struct FxSet { APawn* Pawn = nullptr; char Kind = 0; std::vector<UParticleSystemComponent*> Comps; };
	FxSet g_Fx;
	std::unordered_map<std::wstring, UParticleSystem*> g_FxAssets;

	bool Guarded(UObject* Object, UFunction* Fn, void* Parms)
	{
		__try { Object->ProcessEvent(Fn, Parms); return true; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	// The engine loads an asset from its path (KismetSystemLibrary.LoadAsset_Blocking with a soft pointer made by
	// MakeSoftObjectPath - the SDK FName constructor only finds names that already exist).
	UObject* LoadAsset(const wchar_t* Path)
	{
		UKismetSystemLibrary* KSL = UObject::FindObject<UKismetSystemLibrary>();
		UFunction* MakeFn = UObject::FindObject<UFunction>("Function Engine.KismetSystemLibrary.MakeSoftObjectPath");
		UFunction* LoadFn = UObject::FindObject<UFunction>("Function Engine.KismetSystemLibrary.LoadAsset_Blocking");
		if (!KSL || !MakeFn || !LoadFn) return nullptr;
		UKismetSystemLibrary_MakeSoftObjectPath_Params P{};
		P.PathString = FString(Path);
		if (!Guarded(KSL, MakeFn, &P) || P.ReturnValue.AssetPathName.ComparisonIndex == 0) return nullptr;
		unsigned char Buf[0x30] = {};
		*reinterpret_cast<int32_t*>(Buf) = -1;
		memcpy(Buf + 0x10, &P.ReturnValue, sizeof(FSoftObjectPath));
		return Guarded(KSL, LoadFn, Buf) ? *reinterpret_cast<UObject**>(Buf + 0x28) : nullptr;
	}

	UParticleSystem* LoadFx(const wchar_t* Path)
	{
		auto Found = g_FxAssets.find(Path);
		if (Found != g_FxAssets.end()) return Found->second;
		UObject* Asset = LoadAsset(Path);
		UParticleSystem* Fx = Asset && Asset->IsA(UParticleSystem::StaticClass()) ? static_cast<UParticleSystem*>(Asset) : nullptr;
		g_FxAssets[Path] = Fx;
		RVLog::Line("Weather", std::string(Fx ? "loaded " : "could not load ") + (Path == kRainFx ? "the rain drops" : "the snow"));
		return Fx;
	}

	UTexture2D* FlakeTexture()
	{
		static bool s_Tried = false;
		static UTexture2D* s_Dot = nullptr;
		if (s_Tried) return s_Dot;
		s_Tried = true;
		UObject* Asset = LoadAsset(L"/Game/UI/Textures/Generic/T_SheikUI_Circle_x32.T_SheikUI_Circle_x32");
		if (Asset && Asset->IsA(UTexture2D::StaticClass())) s_Dot = static_cast<UTexture2D*>(Asset);
		RVLog::Line("Weather", s_Dot ? "snow flakes: using the round flake texture" : "snow flakes: no round texture - squares");
		return s_Dot;
	}

	void ClearFx()
	{
		for (UParticleSystemComponent* C : g_Fx.Comps)
			if (C) { C->SetActive(false, false); C->K2_DestroyComponent(C); }
		g_Fx.Comps.clear();
		g_Fx.Kind = 0;
	}

	void BuildFx(APawn* Pawn, char Kind)
	{
		UGameplayStatics* GS = UObject::FindObject<UGameplayStatics>();
		USceneComponent* Root = Pawn ? Pawn->RootComponent : nullptr;
		if (!GS || !Root) return;
		UParticleSystem* Fx = LoadFx(Kind == 'R' ? kRainFx : kSnowFx);
		if (!Fx) return;
		const int Count = Kind == 'R' ? 16 : 10;
		for (int i = 0; i < Count; ++i)
		{
			const float Ang = 6.2831853f * (i + 0.5f * Hash01(i)) / Count;
			const float Dist = Kind == 'R' ? 250.0f + 1100.0f * Hash01(i * 3 + 1) : 300.0f + 900.0f * Hash01(i * 3 + 1);
			const float Up = Kind == 'R' ? 900.0f + 300.0f * Hash01(i * 3 + 2) : 80.0f + 500.0f * Hash01(i * 3 + 2);
			UParticleSystemComponent* C = GS->SpawnEmitterAttached(Fx, Root, FName(),
				FVector(std::cos(Ang) * Dist, std::sin(Ang) * Dist, Up), FRotator(), FVector(1.0f, 1.0f, 1.0f),
				EAttachLocation::KeepRelativeOffset, false, EPSCPoolMethod::None, true);
			if (!C) continue;
			if (Kind == 'R') C->SetFloatParameter(FName("Spawn Rate"), 30.0f);
			else
			{
				// Only the machine's flakes (SnowStartL / SnowStartR): its big soft puffs and glow drew as large white
				// blobs hanging in the air (2026-10-31).
				C->SetEmitterEnable(FName("SnowPuffs"), false);
				C->SetEmitterEnable(FName("WhiteEnergy"), false);
			}
			g_Fx.Comps.push_back(C);
		}
		g_Fx.Pawn = Pawn;
		g_Fx.Kind = Kind;
	}

	// Which particles the current weather wants (only once the change into it is under way).
	void UpdateFx(APawn* Pawn, char PrevK, char CurK, float T)
	{
		// Rain only. The snowball machine's flakes (BuildFx 'S') spray ~100 a second from one small spot, so every
		// copy hung in the air as a dense speckled clump or column (2026-10-31, even with its puffs switched off) -
		// snow is the round screen flakes alone.
		const char Want = T >= 0.3f ? (Rains(CurK) ? 'R' : 0) : (Rains(PrevK) ? 'R' : 0);
		if (Pawn != g_Fx.Pawn)
		{
			// A new character (respawn, takeover): the old one's particles went with it - forget them, never touch them.
			g_Fx.Comps.clear();
			g_Fx.Kind = 0;
		}
		if (Pawn != g_Fx.Pawn || Want != g_Fx.Kind)
		{
			ClearFx();
			g_Fx.Pawn = Pawn;
			if (Want && Pawn) BuildFx(Pawn, Want);
		}
		if (g_Fx.Kind == 'R')
		{
			// The drops thin out as the rain fades away.
			const float Rate = 30.0f * (Rains(CurK) ? Clamp01(T) : 1.0f - Clamp01(T));
			for (UParticleSystemComponent* C : g_Fx.Comps) if (C) C->SetFloatParameter(FName("Spawn Rate"), (std::max)(2.0f, Rate));
		}
	}

	bool UpdateFxGuarded(APawn* Pawn, char PrevK, char CurK, float T)
	{
		__try { UpdateFx(Pawn, PrevK, CurK, T); return true; }
		__except (EXCEPTION_EXECUTE_HANDLER) { g_Fx.Comps.clear(); g_Fx.Kind = 0; g_Fx.Pawn = nullptr; return false; }
	}
}

namespace
{
	// SetLocalOverride (test builds): the kind shown on this screen instead of the server's, 0 = none. The server's
	// last line is kept so clearing the override goes back to it.
	char g_LocalKind = 0;
	int g_LocalStrength = 2;
	std::string g_ServerLine;
	std::mutex g_LocalMx;
	void ApplyZones(const std::string& Line);
	std::string LocalLine(const std::string& Match)
	{
		char B[96];
		snprintf(B, sizeof(B), "RVSPEC|W|%s|%c,0,0,0,%d", Match.c_str(), g_LocalKind, g_LocalStrength);
		return B;
	}
}

namespace Weather
{
	void SetZones(const std::string& Line)
	{
		std::lock_guard<std::mutex> Lock(g_LocalMx);
		g_ServerLine = Line;
		if (!g_LocalKind) { ApplyZones(Line); return; }
		// A local test override: the server's match name (a new match picks it up at once), our kind.
		const std::string Body = Line.substr(9);
		ApplyZones(LocalLine(Body.substr(0, Body.find('|'))));
	}

	void SetLocalOverride(char Kind, int Strength)
	{
		if (Kind && !std::strchr("ADTNRSBCEFGM", Kind)) return;
		std::lock_guard<std::mutex> Lock(g_LocalMx);
		g_LocalKind = Kind;
		g_LocalStrength = Strength >= 1 && Strength <= 3 ? Strength : 2;
		std::string Match;
		{
			std::lock_guard<std::mutex> ZLock(g_Mx);
			Match = g_Match;
		}
		if (Match.empty()) Match = "local";
		RVLog::Line("Weather", Kind ? std::string("local test: showing ") + KindName(Kind) + " on this screen only (strength " +
			std::to_string(g_LocalStrength) + ")" : std::string("local test: back to the server's weather"));
		// The same match name: a fade, as a real change. Cleared: the server's own line again, or off.
		if (Kind) ApplyZones(LocalLine(Match));
		else if (!g_ServerLine.empty()) ApplyZones(g_ServerLine);
		else ApplyZones("RVSPEC|W|" + Match + "|O,0,0,0");
	}
}

namespace
{
	void ApplyZones(const std::string& Line)
	{
		// "RVSPEC|W|<match>|<kind>,x,y,r;..." - one zone of radius 0 is the whole island's weather.
		const std::string Body = Line.substr(9);
		const size_t Bar = Body.find('|');
		const std::string Match = Body.substr(0, Bar);
		std::vector<Zone> Zones;
		bool Off = false;
		if (Bar != std::string::npos)
		{
			size_t At = Bar + 1;
			while (At < Body.size() && Zones.size() < 8)
			{
				size_t End = Body.find(';', At);
				if (End == std::string::npos) End = Body.size();
				const std::string Part = Body.substr(At, End - At);
				Zone Z;
				char Kind = 0;
				int Strength = 2;   // a 5th number from newer servers: how hard it rains / snows
				const int Got = sscanf_s(Part.c_str(), "%c,%f,%f,%f,%d", &Kind, 1, &Z.X, &Z.Y, &Z.Radius, &Strength);
				Z.Strength = Got == 5 && Strength >= 1 && Strength <= 3 ? Strength : 2;
				if (Got >= 4 &&
					Kind && std::strchr("ADRSTNMUOBCEFG", Kind) && Z.Radius >= 0.0f && Z.Radius < 100000.0f)
				{
					if (Kind == 'O') { Off = true; Kind = 'D'; }   // off = the game's own look, over kOffSec
					Z.Kind = Kind == 'U' ? 'D' : Kind;
					Zones.push_back(Z);
				}
				At = End + 1;
			}
		}
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		std::lock_guard<std::mutex> Lock(g_Mx);
		const bool Whole = Zones.size() == 1 && Zones[0].Radius <= 0.0f;
		const bool NewMatch = Match != g_Match || World != g_ZonesWorld;
		if (!NewMatch && Whole && !g_Zones.empty() && g_Zones[0].Radius <= 0.0f && g_Zones[0].Kind == Zones[0].Kind)
		{
			if (g_Zones[0].Strength != Zones[0].Strength)   // only the strength moved: no fade, just harder / softer
			{
				g_Zones[0].Strength = Zones[0].Strength;
				RVLog::Line("Weather", "match " + Match + ": strength " + std::to_string(Zones[0].Strength) + " (1 light, 2 normal, 3 downpour)");
			}
			return;   // told again, nothing else changed
		}
		if (Whole)
		{
			// A new match starts in its weather; a change in the same match fades over kChangeSec.
			const char Kind = Zones[0].Kind;
			if (NewMatch) { g_Prev = Kind; g_Cur = Kind; g_ChangeAt = -1000.0; }
			else { g_Prev = g_Cur; g_Cur = Kind; g_ChangeAt = Seconds(); }
			g_FadeSec = Off ? kOffSec : kChangeSec;
		}
		g_Match = Match;
		g_Zones = Zones;
		g_ZonesWorld = World;
		g_Inside = 0;
		std::string Text = "match " + Match + ":";
		for (const Zone& Z : Zones)
			Text += Z.Radius <= 0.0f ? std::string(" ") + KindName(Z.Kind) + " over the whole island"
				: std::string(" ") + KindName(Z.Kind) + " at (" + std::to_string(static_cast<int>(Z.X)) + ", " +
				std::to_string(static_cast<int>(Z.Y)) + ") r " + std::to_string(static_cast<int>(Z.Radius));
		RVLog::Line("Weather", Text);
		RVLog::Flush();
	}
}

namespace Weather
{
	float LampLevel()
	{
		std::lock_guard<std::mutex> Lock(g_Mx);
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (g_Zones.size() != 1 || g_Zones[0].Radius > 0.0f || World != g_ZonesWorld) return 0.0f;
		auto On = [](char K) { return TimeOf(K) == 'T' || TimeOf(K) == 'N' ? 1.0f : 0.0f; };   // sunset and night, wet or dry
		const float T = Clamp01(static_cast<float>((Seconds() - g_ChangeAt) / g_FadeSec));
		return Lerp(On(g_Prev), On(g_Cur), T);
	}

	float NightLevel()
	{
		std::lock_guard<std::mutex> Lock(g_Mx);
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (g_Zones.size() != 1 || g_Zones[0].Radius > 0.0f || World != g_ZonesWorld) return 0.0f;
		auto Dark = [](char K) { return TimeOf(K) == 'N' ? 1.0f : 0.0f; };
		const float T = Clamp01(static_cast<float>((Seconds() - g_ChangeAt) / g_FadeSec));
		return Lerp(Dark(g_Prev), Dark(g_Cur), T);
	}

	float SunBaseIntensity() { return g_SunBase; }

	void DrawHud(ABP_InGameHUD_C* Hud)
	{
		if (!Hud || !Hud->Canvas || !Hud->PlayerOwner || !Hud->PlayerOwner->PlayerCameraManager) return;
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		const float W = static_cast<float>(Hud->Canvas->SizeX), H = static_cast<float>(Hud->Canvas->SizeY);
		if (W <= 0.0f || H <= 0.0f) return;
		WorldStorm::SkyFrame StormSky(World);
		// Lightning (server strikes, or the dev launcher's local test storm) - its own pool and timing.
		WorldStorm::Tick(World, Hud->PlayerOwner, Seconds());
		WorldTornado::Tick(World, Hud->PlayerOwner, Seconds());
		{
			// A local test override follows this screen into a world the server sent no weather for (yet).
			std::lock_guard<std::mutex> Lock(g_LocalMx);
			if (g_LocalKind)
			{
				bool Stale;
				{
					std::lock_guard<std::mutex> ZLock(g_Mx);
					Stale = World != g_ZonesWorld;
				}
				if (Stale) ApplyZones(LocalLine("local"));
			}
		}
		const float Scale = std::clamp(H / 1080.0f, 1.0f, 3.0f);
		const double T = Seconds();

		bool Whole = false;
		char PrevK = 'D', CurK = 'D';
		float Mixed = 1.0f;
		Zone Best;
		float Amount = 0.0f;
		{
			std::lock_guard<std::mutex> Lock(g_Mx);
			if (g_Zones.empty()) { WorldPrecipitation::Hide(World); return; }
			if (World != g_ZonesWorld) { g_Zones.clear(); g_Match.clear(); WorldPrecipitation::Hide(World); return; }   // a new match, no word yet
			if (g_Zones.size() == 1 && g_Zones[0].Radius <= 0.0f)
			{
				Whole = true;
				PrevK = g_Prev; CurK = g_Cur;
				Mixed = Clamp01(static_cast<float>((T - g_ChangeAt) / g_FadeSec));
				WorldPrecipitation::SetStrength(g_Zones[0].Strength);
			}
			else
			{
				const FVector Cam = Hud->PlayerOwner->PlayerCameraManager->GetCameraLocation();
				for (const Zone& Z : g_Zones)
				{
					const float Dx = Cam.X - Z.X, Dy = Cam.Y - Z.Y;
					const float A = Clamp01((Z.Radius - std::sqrt(Dx * Dx + Dy * Dy)) / kFade);
					if (A > Amount) { Amount = A; Best = Z; }
				}
				const char Now = Amount > 0.5f ? Best.Kind : 0;
				if (Now != g_Inside)
				{
					RVLog::Line("Weather", Now ? std::string("entered ") + KindName(Now) : std::string("left ") + KindName(g_Inside));
					g_Inside = Now;
				}
			}
		}

		if (!Whole)
		{
			const bool WorldFx = WorldPrecipitation::Tick(World, Hud->PlayerOwner,
				Rains(Best.Kind) ? Amount : 0.0f, Snows(Best.Kind) ? Amount : 0.0f, T);
			DrawKind(Hud, Best.Kind, W, H, Amount, Scale, T, !WorldFx);
			return;
		}

		const bool WorldFx = WorldPrecipitation::Tick(World, Hud->PlayerOwner,
			WeatherParticles::RainWeight(PrevK, CurK, Mixed), WeatherParticles::SnowWeight(PrevK, CurK, Mixed), T);
		if (WorldFx && g_Fx.Kind)
			UpdateFxGuarded(Hud->PlayerOwner->AcknowledgedPawn, 'D', 'D', 1.0f);

		// The world: lighting every 0.5 s while a change is fading, every 5 s otherwise (more of the map streams in).
		static auto s_NextLight = std::chrono::steady_clock::time_point{};
		const auto Now = std::chrono::steady_clock::now();
		if (Now >= s_NextLight)
		{
			s_NextLight = Now + std::chrono::milliseconds(Mixed < 1.0f ? 500 : 5000);
			if (!ApplyLightingGuarded(World, PrevK, CurK, Mixed)) RVLog::Line("Weather", "changing the lights failed - skipped");
			APawn* Pawn = Hud->PlayerOwner->AcknowledgedPawn;
			if (!WorldFx && !UpdateFxGuarded(Pawn, PrevK, CurK, Mixed)) RVLog::Line("Weather", "the rain / snow particles failed - skipped");
		}
		DrawKind(Hud, PrevK, W, H, 1.0f - Mixed, Scale, T, !WorldFx);
		DrawKind(Hud, CurK, W, H, Mixed, Scale, T, !WorldFx);
	}
}
