// NightLights.cpp - see NightLights.h.
#include "pch.h"
#include "NightLights.h"
#include "Weather.h"
#include "Logger.h"

#include "SDK/Engine_Classes.h"
#include "SDK/Engine_Params.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

using namespace CG;

namespace
{
	// The lamp models placed on the island (Environments/... street, road, wall and beach lamps).
	const char* const kLampMeshes[] = {
		"ENV_Roads_Lamp_Post_02", "ENV_Roads_Lamp_Post_03", "SM_LampPost002_Off",
		"ENV_Prop_Streetlight_01", "ENV_Prop_Streetlight_02", "ENV_Props_StreetLight_01",
		"ENV_Props_Beach_Lamp_01", "ENV_Props_Wall_Lamp_01", "ENV_Bldng_08_Lamp_01",
		"ENV_Coast_Door02_A_Lamp", "ENV_Bldng_05_Door_01_Lamp_02",
	};

	// Materials the game has a lit twin for: the off one is swapped for the on one at night.
	struct Glow { const char* Off; const wchar_t* OnPath; };
	const Glow kGlows[] = {
		{ "ENV_TsqLight_01_MIC", L"/Game/Environments/Met/Props/TsqLight/Materials/ENV_TsqLight_01_MIC_ON.ENV_TsqLight_01_MIC_ON" },
		{ "MI_PoseSpot_NeonTube_Off", L"/Game/Environments/Gen/Interactive/Pose_Spot_01/Materials/MI_PoseSpot_NeonTube_On.MI_PoseSpot_NeonTube_On" },
		{ "MI_PoseSpot_NeonTube_Buoyancy_Off", L"/Game/Environments/Gen/Interactive/Pose_Spot_01/Materials/MI_PoseSpot_NeonTube_Buoyancy_On.MI_PoseSpot_NeonTube_Buoyancy_On" },
	};

	constexpr int kPool = 24;                 // lights at most (the lamps nearest the camera)
	constexpr float kReach = 6000.0f;         // only lamps within this of the camera get one
	constexpr float kIntensity = 5000.0f;
	constexpr int kScanPerPass = 60000;       // objects looked at per pass (spread so no frame hitches)

	struct Swap { UStaticMeshComponent* Comp; int32_t Index; int32_t Slot; UMaterialInterface* Off; UMaterialInterface* On; };

	// Still the same live object? Parts of the island unload as the player moves; a freed component's slot in the
	// object list is empty or holds something else. Compares pointers only - never reads the old object.
	bool Alive(UObject* O, int32_t Index)
	{
		auto& Objects = UObject::GetGlobalObjects();
		return Index >= 0 && Index < Objects.Count() && Objects.GetByIndex(Index) == O;
	}

	UWorld* g_World = nullptr;
	std::vector<FVector> g_Lamps;              // lamp heads found in this world
	std::vector<Swap> g_Swaps;
	std::unordered_map<UObject*, int> g_MeshKind;   // static mesh -> 1 lamp / 0 not (cached by pointer)
	std::unordered_map<UObject*, UMaterialInterface*> g_OnFor;   // off material -> its on twin, or null
	std::unordered_map<UObject*, bool> g_Seen;      // components already handled in this world
	int32_t g_ScanAt = 0;
	AActor* g_Owner = nullptr;
	std::vector<UPointLightComponent*> g_Pool;
	// Night: a soft moonlight that only characters receive (lighting channel 1 - the island's own lights are on
	// channel 0 and every character part is put on both). It comes from behind the camera, so whoever you look at
	// is lit from your side and an all-black skin still shows its shape; it never shows anything through walls.
	UDirectionalLightComponent* g_Fill = nullptr;
	std::vector<int32_t> g_PoolIdx;            // object-list slots of g_Pool, to check they are still ours
	int32_t g_FillIdx = -1;
	// A fill light that could not be made is tried again once a second, 5 times per camera manager.
	constexpr int kFillTries = 5;
	int g_FillTries = 0;
	std::chrono::steady_clock::time_point g_NextFillTry{};
	std::unordered_map<UObject*, bool> g_LitParts;   // character parts already on channel 1
	bool g_GlowOn = false;
	float g_LastLevel = -1.0f;

	bool Guarded(UObject* Object, UFunction* Fn, void* Parms)
	{
		__try { Object->ProcessEvent(Fn, Parms); return true; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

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

	FVector Rotate(const FQuat& Q, const FVector& V)
	{
		// v' = v + 2w(q x v) + 2 q x (q x v)
		const float Tx = 2.0f * (Q.Y * V.Z - Q.Z * V.Y), Ty = 2.0f * (Q.Z * V.X - Q.X * V.Z), Tz = 2.0f * (Q.X * V.Y - Q.Y * V.X);
		return FVector(V.X + Q.W * Tx + (Q.Y * Tz - Q.Z * Ty), V.Y + Q.W * Ty + (Q.Z * Tx - Q.X * Tz), V.Z + Q.W * Tz + (Q.X * Ty - Q.Y * Tx));
	}

	FVector ToWorld(const FTransform& T, const FVector& Local)
	{
		const FVector S(Local.X * T.Scale3D.X, Local.Y * T.Scale3D.Y, Local.Z * T.Scale3D.Z);
		const FVector R = Rotate(T.Rotation, S);
		return FVector(R.X + T.Translation.X, R.Y + T.Translation.Y, R.Z + T.Translation.Z);
	}

	// Where on a lamp the light goes, in the model's own space: tall posts at the top of their bounds (under
	// the head, which sits over the middle of the box for arm lamps), small wall / door lamps in their middle.
	FVector HeadOf(UStaticMesh* Mesh)
	{
		const FBoxSphereBounds B = Mesh->GetBounds();
		const bool Tall = B.BoxExtent.Z > 200.0f;
		return FVector(B.Origin.X, B.Origin.Y, Tall ? B.Origin.Z + B.BoxExtent.Z - 40.0f : B.Origin.Z);
	}

	bool IsLampMesh(UStaticMesh* Mesh)
	{
		auto It = g_MeshKind.find(Mesh);
		if (It != g_MeshKind.end()) return It->second == 1;
		const std::string Name = Mesh->GetName();
		bool Lamp = false;
		for (const char* L : kLampMeshes) if (Name == L) { Lamp = true; break; }
		g_MeshKind[Mesh] = Lamp ? 1 : 0;
		return Lamp;
	}

	UMaterialInterface* OnTwin(UMaterialInterface* Mat)
	{
		auto It = g_OnFor.find(Mat);
		if (It != g_OnFor.end()) return It->second;
		UMaterialInterface* On = nullptr;
		const std::string Name = Mat->GetName();
		for (const Glow& G : kGlows)
			if (Name == G.Off)
			{
				UObject* A = LoadAsset(G.OnPath);
				if (A && A->IsA(UMaterialInterface::StaticClass())) On = static_cast<UMaterialInterface*>(A);
				break;
			}
		g_OnFor[Mat] = On;
		return On;
	}

	void Collect(UStaticMeshComponent* C)
	{
		UStaticMesh* Mesh = C->StaticMesh;
		if (Mesh && IsLampMesh(Mesh))
		{
			const FVector Head = HeadOf(Mesh);
			if (C->IsA(UInstancedStaticMeshComponent::StaticClass()))
			{
				auto* Ism = static_cast<UInstancedStaticMeshComponent*>(C);
				const int32_t N = (std::min)(Ism->GetInstanceCount(), 4000);
				for (int32_t I = 0; I < N; ++I)
				{
					FTransform T{};
					if (Ism->GetInstanceTransform(I, &T, true)) g_Lamps.push_back(ToWorld(T, Head));
				}
			}
			else
				g_Lamps.push_back(ToWorld(C->K2_GetComponentToWorld(), Head));
		}
		for (int32_t Slot = 0; Slot < 4; ++Slot)
		{
			UMaterialInterface* Mat = C->GetMaterial(Slot);
			if (!Mat) continue;
			if (UMaterialInterface* On = OnTwin(Mat)) g_Swaps.push_back({ C, C->InternalIndex, Slot, Mat, On });
		}
	}

	// A slice of the object list: every static mesh component in this world not looked at yet. Streaming keeps
	// adding parts of the island, so the scan never stops; it just goes round again.
	void ScanSlice(UWorld* World)
	{
		auto& Objects = UObject::GetGlobalObjects();
		const int32_t Count = Objects.Count();
		if (g_ScanAt >= Count) g_ScanAt = 0;
		const int32_t End = (std::min)(Count, g_ScanAt + kScanPerPass);
		for (int32_t I = g_ScanAt; I < End; ++I)
		{
			UObject* O = Objects.GetByIndex(I);
			if (!O || !O->IsA(UStaticMeshComponent::StaticClass())) continue;
			if (O->GetName().rfind("Default__", 0) == 0) continue;
			if (!g_Seen.emplace(O, true).second) continue;
			Collect(static_cast<UStaticMeshComponent*>(O));
		}
		g_ScanAt = End;
	}

	bool ScanSliceGuarded(UWorld* World)
	{
		__try { ScanSlice(World); return true; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	// The light pool lives on the player's camera manager (an actor that lasts the whole match); each light is
	// placed in world space, so where its owner is does not matter.
	FTransform Identity()
	{
		FTransform Id{};
		Id.Rotation.W = 1.0f;
		Id.Scale3D = FVector(1.0f, 1.0f, 1.0f);
		return Id;
	}

	// The character fill light on the camera manager. Made on its own so a failed one can be tried again without
	// rebuilding the lamp lights.
	bool MakeFill(AActor* Owner)
	{
		g_Fill = nullptr; g_FillIdx = -1;
		UActorComponent* Made = Owner->AddComponentByClass(UDirectionalLightComponent::StaticClass(), true, Identity(), false);
		if (!Made || !Made->IsA(UDirectionalLightComponent::StaticClass())) return false;
		g_Fill = static_cast<UDirectionalLightComponent*>(Made);
		g_FillIdx = g_Fill->InternalIndex;
		g_Fill->SetMobility(EComponentMobility::Movable);
		g_Fill->SetAbsolute(true, true, true);
		g_Fill->SetCastShadows(false);
		g_Fill->SetLightingChannels(false, true);
		g_Fill->SetLightColor(FLinearColor(0.75f, 0.82f, 1.0f, 1.0f), true);
		g_Fill->SetIntensity(0.0f);
		return true;
	}

	void BuildPool(AActor* Owner)
	{
		g_Pool.clear(); g_PoolIdx.clear();
		g_Owner = Owner;
		const FTransform Id = Identity();
		for (int I = 0; I < kPool; ++I)
		{
			UActorComponent* Made = Owner->AddComponentByClass(UPointLightComponent::StaticClass(), true, Id, false);
			if (!Made || !Made->IsA(UPointLightComponent::StaticClass())) continue;
			auto* L = static_cast<UPointLightComponent*>(Made);
			L->SetMobility(EComponentMobility::Movable);
			L->SetAbsolute(true, true, true);
			L->SetCastShadows(false);
			L->SetAttenuationRadius(1400.0f);
			L->SetSourceRadius(20.0f);
			L->SetLightColor(FLinearColor(1.0f, 0.78f, 0.50f, 1.0f), true);
			L->SetIntensity(0.0f);
			g_Pool.push_back(L);
			g_PoolIdx.push_back(L->InternalIndex);
		}
		g_FillTries = 1;
		g_NextFillTry = std::chrono::steady_clock::now() + std::chrono::seconds(1);
		const bool Fill = MakeFill(Owner);
		RVLog::Line("Weather", "lamps: " + std::to_string(g_Pool.size()) + " light(s) ready" +
			(Fill ? ", character fill light ready" : ", NO character fill light yet - trying again"));
	}

	// A missing fill light: tried again once a second, kFillTries times per camera manager in all.
	void RetryFill(AActor* Owner)
	{
		if (g_Fill || g_FillTries >= kFillTries) return;
		const auto Now = std::chrono::steady_clock::now();
		if (Now < g_NextFillTry) return;
		g_NextFillTry = Now + std::chrono::seconds(1);
		++g_FillTries;
		if (MakeFill(Owner))
			RVLog::Line("Weather", "lamps: character fill light ready (try " + std::to_string(g_FillTries) + ")");
		else if (g_FillTries >= kFillTries)
			RVLog::Line("Weather", "lamps: NO character fill light after " + std::to_string(kFillTries) + " tries - night without it");
	}

	// Our lights on the old camera manager, switched off and removed - only the ones still alive in their slot.
	// Never called for a world that is gone (its objects went with it).
	void DropPool()
	{
		for (size_t I = 0; I < g_Pool.size() && I < g_PoolIdx.size(); ++I)
			if (g_Pool[I] && Alive(g_Pool[I], g_PoolIdx[I])) { g_Pool[I]->SetIntensity(0.0f); g_Pool[I]->K2_DestroyComponent(g_Pool[I]); }
		if (g_Fill && Alive(g_Fill, g_FillIdx)) { g_Fill->SetIntensity(0.0f); g_Fill->K2_DestroyComponent(g_Fill); }
		g_Pool.clear(); g_PoolIdx.clear(); g_Fill = nullptr; g_FillIdx = -1; g_Owner = nullptr;
	}

	bool DropPoolGuarded()
	{
		__try { DropPool(); return true; }
		__except (EXCEPTION_EXECUTE_HANDLER) { g_Pool.clear(); g_PoolIdx.clear(); g_Fill = nullptr; g_FillIdx = -1; g_Owner = nullptr; return false; }
	}

	// Every character's parts (body, outfit, held items) on lighting channel 1 too, so the fill light reaches them.
	void LightCharacters(UWorld* World)
	{
		UGameplayStatics* GS = UObject::FindObject<UGameplayStatics>();
		if (!GS) return;
		TArray<AActor*> Chars;
		GS->GetAllActorsOfClass(World, ACharacter::StaticClass(), &Chars);
		for (int32_t I = 0; I < Chars.Count(); ++I)
		{
			if (!Chars[I]) continue;
			TArray<UActorComponent*> Parts = Chars[I]->K2_GetComponentsByClass(UPrimitiveComponent::StaticClass());
			for (int32_t J = 0; J < Parts.Count(); ++J)
				if (Parts[J] && g_LitParts.emplace(Parts[J], true).second)
					static_cast<UPrimitiveComponent*>(Parts[J])->SetLightingChannels(true, true);
		}
	}

	void UpdateFill(APlayerCameraManager* Cam, float Night)
	{
		if (!g_Fill) return;
		const float Base = Weather::SunBaseIntensity();   // 0 until this world's sun is known
		g_Fill->SetIntensity(std::isfinite(Base) && Base > 0.0f ? Base * 0.45f * Night : 0.0f);
		if (Night <= 0.01f) return;
		FRotator R = Cam->GetCameraRotation();
		R.Pitch -= 25.0f;   // a little from above, like the moon
		g_Fill->K2_SetWorldRotation(R, false, nullptr, true);
	}

	void Update(UWorld* World, APlayerCameraManager* Cam, float Level, float Night)
	{
		if (World != g_World)
		{
			g_World = World;
			g_Lamps.clear(); g_Swaps.clear(); g_Seen.clear(); g_Pool.clear(); g_PoolIdx.clear(); g_LitParts.clear();
			g_ScanAt = 0; g_Owner = nullptr; g_GlowOn = false; g_LastLevel = -1.0f; g_Fill = nullptr; g_FillIdx = -1;
		}
		if (!ScanSliceGuarded(World)) RVLog::Line("Weather", "lamps: a scan pass failed - skipped");
		if (Cam != g_Owner)
		{
			// A new camera manager in the same world: the old one's lights go first, so none are left lit on it.
			if (g_Owner && !DropPoolGuarded()) RVLog::Line("Weather", "lamps: removing the old lights failed - skipped");
			BuildPool(Cam);
		}
		else
			RetryFill(Cam);
		if (Night > 0.0f)
		{
			static auto s_NextChars = std::chrono::steady_clock::time_point{};
			const auto Now = std::chrono::steady_clock::now();
			if (Now >= s_NextChars) { s_NextChars = Now + std::chrono::seconds(2); LightCharacters(World); }
		}
		UpdateFill(Cam, Night);

		// Signs with a lit twin: on above half, off below.
		const bool GlowOn = Level > 0.5f;
		if (GlowOn != g_GlowOn)
		{
			g_GlowOn = GlowOn;
			for (const Swap& S : g_Swaps) if (Alive(S.Comp, S.Index)) S.Comp->SetMaterial(S.Slot, GlowOn ? S.On : S.Off);
		}

		if (Level <= 0.01f)
		{
			if (g_LastLevel != 0.0f) for (UPointLightComponent* L : g_Pool) L->SetIntensity(0.0f);
			g_LastLevel = 0.0f;
			return;
		}
		g_LastLevel = Level;
		const FVector C = Cam->GetCameraLocation();
		std::vector<std::pair<float, int>> Near;
		Near.reserve(g_Lamps.size());
		for (int I = 0; I < static_cast<int>(g_Lamps.size()); ++I)
		{
			const float Dx = g_Lamps[I].X - C.X, Dy = g_Lamps[I].Y - C.Y, Dz = g_Lamps[I].Z - C.Z;
			const float D = Dx * Dx + Dy * Dy + Dz * Dz;
			if (D < kReach * kReach) Near.push_back({ D, I });
		}
		const size_t Take = (std::min)(Near.size(), g_Pool.size());
		std::partial_sort(Near.begin(), Near.begin() + Take, Near.end());
		for (size_t I = 0; I < g_Pool.size(); ++I)
		{
			UPointLightComponent* L = g_Pool[I];
			if (I < Take)
			{
				L->K2_SetWorldLocation(g_Lamps[Near[I].second], false, nullptr, true);
				L->SetIntensity(kIntensity * Level);
			}
			else
				L->SetIntensity(0.0f);
		}
		static size_t s_Logged = 0;
		if (g_Lamps.size() / 100 != s_Logged)
		{
			s_Logged = g_Lamps.size() / 100;
			RVLog::Line("Weather", "lamps: " + std::to_string(g_Lamps.size()) + " lamp(s) and " +
				std::to_string(g_Swaps.size()) + " glowing sign part(s) found so far");
		}
	}

	bool UpdateGuarded(UWorld* World, APlayerCameraManager* Cam, float Level, float Night)
	{
		__try { Update(World, Cam, Level, Night); return true; }
		// Our lights are switched off and removed before the next pass builds new ones (they used to be forgotten
		// while still lit on the camera manager).
		__except (EXCEPTION_EXECUTE_HANDLER) { DropPoolGuarded(); return false; }
	}
}

namespace NightLights
{
	void Tick()
	{
		static auto s_Next = std::chrono::steady_clock::time_point{};
		const auto Now = std::chrono::steady_clock::now();
		if (Now < s_Next) return;
		s_Next = Now + std::chrono::milliseconds(500);
		const float Level = Weather::LampLevel();
		const float Night = Weather::NightLevel();
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (!World) return;
		// Nothing to do in a world that never got island weather (frontend, Playground, custom matches).
		if (Level <= 0.0f && World != g_World) return;
		UGameplayStatics* GS = UObject::FindObject<UGameplayStatics>();
		APlayerController* PC = GS ? GS->GetPlayerController(World, 0) : nullptr;
		APlayerCameraManager* Cam = PC ? PC->PlayerCameraManager : nullptr;
		if (!Cam) return;
		if (!UpdateGuarded(World, Cam, Level, Night)) RVLog::Line("Weather", "lamps: an update failed - skipped");
	}
}
