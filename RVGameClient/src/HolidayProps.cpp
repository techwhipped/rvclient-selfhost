// HolidayProps.cpp - see HolidayProps.h.
#include "pch.h"
#include "HolidayProps.h"
#include "Logger.h"

#include "SDK/Engine_Classes.h"
#include "SDK/Engine_Params.h"

#include <chrono>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace CG;

namespace
{
	// Which parts each swingable had (from the cooked blueprints' SCS node names) and, for the box trees, the
	// component they hang on: their trunk is rotated and scaled inside the actor, the lights follow the trunk.
	// Left out: the monorail lamp (its lamp sits off the actor's origin), Ribbons_05/06 (no such mesh) and wreaths.
	struct Kind { const char* ClassPath; const char* AttachTo; std::vector<const wchar_t*> Meshes; };

	const wchar_t* const kRibbons01 = L"/Game/Events/Holiday_Q4/Props/Swingable_lights/Meshes/Event_Wrapping_Ribbons_01.Event_Wrapping_Ribbons_01";
	const wchar_t* const kRibbons03 = L"/Game/Events/Holiday_Q4/Props/Swingable_lights/Meshes/Event_Wrapping_Ribbons_03.Event_Wrapping_Ribbons_03";
	const wchar_t* const kRibbons04 = L"/Game/Events/Holiday_Q4/Props/Swingable_lights/Meshes/Event_Wrapping_Ribbons_04.Event_Wrapping_Ribbons_04";
	const wchar_t* const kLights01 = L"/Game/Events/Holiday_Q4/Props/Swingable_lights/Meshes/Event_Wrapping_Lights_01.Event_Wrapping_Lights_01";
	const wchar_t* const kLights02 = L"/Game/Events/Holiday_Q4/Props/Swingable_lights/Meshes/Event_Wrapping_Lights_02.Event_Wrapping_Lights_02";
	const wchar_t* const kLights03 = L"/Game/Events/Holiday_Q4/Props/Swingable_lights/Meshes/Event_Wrapping_Lights_03.Event_Wrapping_Lights_03";
	const wchar_t* const kLights04 = L"/Game/Events/Holiday_Q4/Props/Swingable_lights/Meshes/Event_Wrapping_Lights_04.Event_Wrapping_Lights_04";
	const wchar_t* const kLights05 = L"/Game/Events/Holiday_Q4/Props/Swingable_lights/Meshes/Event_Wrapping_Lights_05.Event_Wrapping_Lights_05";
	const wchar_t* const kLights06 = L"/Game/Events/Holiday_Q4/Props/Swingable_lights/Meshes/Event_Wrapping_Lights_06.Event_Wrapping_Lights_06";
	const wchar_t* const kLights07 = L"/Game/Events/Holiday_Q4/Props/Swingable_lights/Meshes/Event_Wrapping_Lights_07.Event_Wrapping_Lights_07";
	const wchar_t* const kLights08 = L"/Game/Events/Holiday_Q4/Props/Swingable_lights/Meshes/Event_Wrapping_Lights_08.Event_Wrapping_Lights_08";

#define SWINGABLE(Name) "BlueprintGeneratedClass /Game/Environments/_S2/Generic/Blueprints/Swingables/" Name "." Name "_C"
	const Kind kKinds[] = {
		{ SWINGABLE("BP_Road_Lamppost_Swingable_01"), nullptr, { kRibbons01, kRibbons03, kRibbons04 } },
		{ SWINGABLE("BP_Road_Lamppost_Swingable_02"), nullptr, { kRibbons01, kRibbons03, kRibbons04 } },
		{ SWINGABLE("BP_Speaker_Pole_Swingable"), nullptr, { kLights01, kLights02 } },
		{ SWINGABLE("BP_Swingable_Tree_001"), "Trunk", { kLights04 } },
		{ SWINGABLE("BP_Swingable_Tree_002"), "Trunk", { kLights04, kLights05 } },
		{ SWINGABLE("Foliag_Tree_Palm_Swingable"), nullptr, { kLights06, kLights07 } },
		{ SWINGABLE("Foliag_Tree_Swingable"), nullptr, { kLights08, kLights03 } },
	};
#undef SWINGABLE

	UWorld* g_World = nullptr;                       // the world the server switched the decorations on for
	std::unordered_set<AActor*> g_Done;              // decorated in g_World
	std::unordered_map<std::wstring, UStaticMesh*> g_Meshes;
	int g_Added = 0;

	bool Guarded(UObject* Object, UFunction* Fn, void* Parms)
	{
		__try { Object->ProcessEvent(Fn, Parms); return true; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	// The engine loads the mesh from its path (KismetSystemLibrary.LoadAsset_Blocking with a soft pointer made by
	// MakeSoftObjectPath - the SDK FName constructor only finds names that already exist).
	UStaticMesh* LoadMesh(const wchar_t* Path)
	{
		auto Found = g_Meshes.find(Path);
		if (Found != g_Meshes.end()) return Found->second;
		UStaticMesh* Mesh = nullptr;
		UKismetSystemLibrary* KSL = UObject::FindObject<UKismetSystemLibrary>();
		UFunction* MakeFn = UObject::FindObject<UFunction>("Function Engine.KismetSystemLibrary.MakeSoftObjectPath");
		UFunction* LoadFn = UObject::FindObject<UFunction>("Function Engine.KismetSystemLibrary.LoadAsset_Blocking");
		if (KSL && MakeFn && LoadFn)
		{
			UKismetSystemLibrary_MakeSoftObjectPath_Params P{};
			P.PathString = FString(Path);
			if (Guarded(KSL, MakeFn, &P) && P.ReturnValue.AssetPathName.ComparisonIndex != 0)
			{
				unsigned char Buf[0x30] = {};
				*reinterpret_cast<int32_t*>(Buf) = -1;
				memcpy(Buf + 0x10, &P.ReturnValue, sizeof(FSoftObjectPath));
				if (Guarded(KSL, LoadFn, Buf))
				{
					UObject* Asset = *reinterpret_cast<UObject**>(Buf + 0x28);
					if (Asset && Asset->IsA(UStaticMesh::StaticClass())) Mesh = static_cast<UStaticMesh*>(Asset);
				}
			}
		}
		g_Meshes[Path] = Mesh;
		if (!Mesh)
		{
			std::string Narrow;
			for (const wchar_t* C = Path; *C; ++C) Narrow += static_cast<char>(*C);
			RVLog::Line("HOLIDAY", "could not load " + Narrow);
		}
		return Mesh;
	}

	USceneComponent* AttachParent(AActor* Actor, const char* Want)
	{
		if (!Want) return nullptr;
		TArray<UActorComponent*> Comps = Actor->K2_GetComponentsByClass(UStaticMeshComponent::StaticClass());
		for (int32_t I = 0; I < Comps.Count(); ++I)
			if (Comps[I] && Comps[I]->GetName().find(Want) != std::string::npos)
				return static_cast<USceneComponent*>(Comps[I]);
		return nullptr;
	}

	FTransform Identity()
	{
		FTransform T{};
		T.Rotation.W = 1.0f;
		T.Scale3D = FVector(1.0f, 1.0f, 1.0f);
		return T;
	}

	void Decorate(AActor* Actor, const Kind& K)
	{
		USceneComponent* Parent = AttachParent(Actor, K.AttachTo);
		for (const wchar_t* Path : K.Meshes)
		{
			UStaticMesh* Mesh = LoadMesh(Path);
			if (!Mesh) continue;
			UActorComponent* Made = Actor->AddComponentByClass(UStaticMeshComponent::StaticClass(), Parent != nullptr, Identity(), false);
			if (!Made || !Made->IsA(UStaticMeshComponent::StaticClass())) continue;
			auto* Smc = static_cast<UStaticMeshComponent*>(Made);
			if (Parent)
				Smc->K2_AttachToComponent(Parent, FName(), EAttachmentRule::KeepRelative, EAttachmentRule::KeepRelative,
					EAttachmentRule::KeepRelative, false);
			Smc->SetCollisionEnabled(ECollisionEnabled::NoCollision);
			Smc->SetStaticMesh(Mesh);
			++g_Added;
		}
	}

	void Pass(UWorld* World)
	{
		UGameplayStatics* GS = UObject::FindObject<UGameplayStatics>();
		if (!GS) return;
		int NewActors = 0;
		for (const Kind& K : kKinds)
		{
			UClass* Class = UObject::FindObject<UClass>(K.ClassPath);
			if (!Class) continue;   // none of these in the loaded part of the island yet
			TArray<AActor*> Actors;
			GS->GetAllActorsOfClass(World, Class, &Actors);
			for (int32_t I = 0; I < Actors.Count(); ++I)
			{
				AActor* A = Actors[I];
				if (!A || !g_Done.insert(A).second) continue;
				Decorate(A, K);
				++NewActors;
			}
		}
		if (NewActors)
			RVLog::Line("HOLIDAY", "wrapped " + std::to_string(NewActors) + " more swingable(s) in ribbons and lights (" +
				std::to_string(g_Added) + " part(s) so far)");
	}

	bool PassGuarded(UWorld* World)
	{
		__try { Pass(World); return true; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}
}

namespace HolidayProps
{
	void Enable()
	{
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (!World || World == g_World) return;
		g_World = World;
		g_Done.clear();
		g_Added = 0;
	}

	void Tick()
	{
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (!World || World != g_World) return;
		static auto s_Next = std::chrono::steady_clock::time_point{};
		const auto Now = std::chrono::steady_clock::now();
		if (Now < s_Next) return;
		s_Next = Now + std::chrono::seconds(3);
		if (!PassGuarded(World)) RVLog::Line("HOLIDAY", "a decoration pass failed - skipped");
	}
}
