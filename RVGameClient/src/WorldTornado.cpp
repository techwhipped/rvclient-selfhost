// WorldTornado.cpp - see WorldTornado.h.
#include "pch.h"
#include "WorldTornado.h"
#include "Logger.h"

#include "SDK/Engine_Classes.h"
#include "SDK/Engine_Params.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

using namespace CG;

namespace
{
	// The funnel: kLevels rings up the axis, kPerLevel emitters on each, widening toward the top. The base: dust
	// emitters orbiting at ground level. Every emitter circles the axis, so its smoke trail draws the spiral.
	constexpr int kLevels = 6, kPerLevel = 3, kBase = 4;
	constexpr int kEmitters = kLevels * kPerLevel + kBase;
	constexpr float kHeight = 12000.0f;        // 120 m of funnel
	constexpr float kRadiusLow = 400.0f;       // 4 m at the ground
	constexpr float kRadiusTop = 3500.0f;      // 35 m at the top
	constexpr float kBaseRadius = 1500.0f;     // the dust ring at the ground
	constexpr double kTurnSec = 2.0;           // one turn of the funnel
	constexpr double kLookSec = 25.0;          // look test: next candidate effects after this

	// Candidates for the look test (the game's own effects; every one is named in the log when shown).
	const wchar_t* const kFunnelFx[] = {
		L"/Game/VFX/Environment/Shared/Smoke/P_VolcanoSmoke_FrontEnd.P_VolcanoSmoke_FrontEnd",
		L"/Game/VFX/Environment/Shared/Smoke/P_SmokeStacks.P_SmokeStacks",
		L"/Game/VFX/Environment/Shared/Smoke/P_ChimneySmoke.P_ChimneySmoke",
		L"/Game/VFX/Environment/Smoke/P_Smoke_Rise_Small.P_Smoke_Rise_Small",
	};
	const wchar_t* const kBaseFx[] = {
		L"/Game/VFX/Environment/S2/Sand/P_SandGusts.P_SandGusts",
		L"/Game/VFX/Environment/Dust/ParticleSystems/P_GroundDust.P_GroundDust",
		L"/Game/VFX/Environment/Wind/ParticleSystem/P_WindGust.P_WindGust",
		L"/Game/VFX/Environment/S2/Dust/P_DustFlakes.P_DustFlakes",
	};

	template<class T> struct Ref
	{
		T* Pointer = nullptr; int Index = -1; mutable int Serial = 0;
		void Set(T* P)
		{
			Pointer = P; Index = P ? P->InternalIndex : -1;
			auto* Item = P ? UObject::GetGlobalObjects().GetItemByIndex(Index) : nullptr;
			Serial = Item ? Item->SerialNumber : 0;
		}
		T* Get() const
		{
			auto& Objects = UObject::GetGlobalObjects();
			if (Index < 0 || Index >= Objects.Count()) return nullptr;
			auto* Item = Objects.GetItemByIndex(Index);
			if (!Item || Item->Object != Pointer || Item->IsPendingKill() || Item->IsUnreachable()) return nullptr;
			if (Serial == 0) Serial = Item->SerialNumber;
			else if (Item->SerialNumber != Serial) return nullptr;
			return Pointer;
		}
	};

	std::atomic<bool> g_LocalTest{ false };
	UWorld* g_World = nullptr;
	Ref<AActor> g_Owner;
	std::array<Ref<UParticleSystemComponent>, kEmitters> g_Fx;
	bool g_Built = false, g_Failed = false;
	FVector g_Centre{}, g_Home{};
	float g_Ground = 0;
	double g_Start = -1, g_LookAt = -1, g_NextGround = 0;
	int g_Look = -1;
	uint32_t g_Rng = 0x2545F491u;

	float Rand01() { g_Rng ^= g_Rng << 13; g_Rng ^= g_Rng >> 17; g_Rng ^= g_Rng << 5; return (g_Rng & 0xFFFFFF) / 16777216.0f; }

	double Now()
	{
		using namespace std::chrono;
		static const auto Start = steady_clock::now();
		return duration<double>(steady_clock::now() - Start).count();
	}

	FTransform Identity() { FTransform T{}; T.Rotation.W = 1; T.Scale3D = FVector(1, 1, 1); return T; }

	UObject* Load(const wchar_t* Path)
	{
		static UKismetSystemLibrary* Ksl = UObject::FindObject<UKismetSystemLibrary>();
		static UFunction* Make = UObject::FindObject<UFunction>("Function Engine.KismetSystemLibrary.MakeSoftObjectPath");
		static UFunction* LoadFn = UObject::FindObject<UFunction>("Function Engine.KismetSystemLibrary.LoadAsset_Blocking");
		if (!Ksl || !Make || !LoadFn) return nullptr;
		UKismetSystemLibrary_MakeSoftObjectPath_Params P{}; P.PathString = FString(Path);
		Ksl->ProcessEvent(Make, &P);
		if (!P.ReturnValue.AssetPathName.ComparisonIndex) return nullptr;
		alignas(8) unsigned char Args[0x30]{}; *reinterpret_cast<int32_t*>(Args) = -1;
		memcpy(Args + 0x10, &P.ReturnValue, sizeof(FSoftObjectPath));
		Ksl->ProcessEvent(LoadFn, Args);
		return *reinterpret_cast<UObject**>(Args + 0x28);
	}

	UParticleSystem* LoadFx(const wchar_t* Path)
	{
		UObject* A = Load(Path);
		return A && A->IsA(UParticleSystem::StaticClass()) ? static_cast<UParticleSystem*>(A) : nullptr;
	}

	std::string Short(const wchar_t* Path)
	{
		std::wstring W(Path);
		const size_t Dot = W.rfind(L'.');
		const size_t Slash = W.rfind(L'/');
		W = W.substr(Slash == std::wstring::npos ? 0 : Slash + 1, Dot == std::wstring::npos ? std::wstring::npos : Dot - Slash - 1);
		return std::string(W.begin(), W.end());
	}

	// The emitters on an actor of their own, shown in game (a hidden actor hides everything on it - the lightning
	// on the camera manager was never seen).
	bool Build(UWorld* World)
	{
		UGameplayStatics* Gs = UObject::FindObject<UGameplayStatics>();
		AActor* Owner = Gs ? Gs->BeginDeferredActorSpawnFromClass(World, AActor::StaticClass(), Identity(),
			ESpawnActorCollisionHandlingMethod::AlwaysSpawn, nullptr) : nullptr;
		if (Owner) Owner = Gs->FinishSpawningActor(Owner, Identity());
		if (!Owner) { RVLog::Line("Tornado", "off: could not make its actor"); return false; }
		Owner->SetActorEnableCollision(false);
		Owner->SetActorHiddenInGame(false);
		g_Owner.Set(Owner);
		int Made = 0;
		for (auto& Slot : g_Fx)
		{
			UActorComponent* C = Owner->AddComponentByClass(UParticleSystemComponent::StaticClass(), false, Identity(), false);
			if (!C || !C->IsA(UParticleSystemComponent::StaticClass())) continue;
			auto* P = static_cast<UParticleSystemComponent*>(C);
			P->SetAutoActivate(false);
			P->SetActive(false, false);
			P->SetAbsolute(true, true, true);
			P->SetVisibility(false, false);
			Slot.Set(P); ++Made;
		}
		RVLog::Line("Tornado", "ready: " + std::to_string(Made) + " emitter(s)");
		return Made > 0;
	}

	// The look test: the next pair of candidate effects on every emitter.
	void NextLook()
	{
		++g_Look;
		const wchar_t* FunnelPath = kFunnelFx[g_Look % (sizeof(kFunnelFx) / sizeof(*kFunnelFx))];
		const wchar_t* BasePath = kBaseFx[g_Look % (sizeof(kBaseFx) / sizeof(*kBaseFx))];
		UParticleSystem* Funnel = LoadFx(FunnelPath);
		UParticleSystem* Base = LoadFx(BasePath);
		int I = 0;
		for (auto& Slot : g_Fx)
		{
			UParticleSystemComponent* P = Slot.Get();
			UParticleSystem* T = I < kLevels * kPerLevel ? Funnel : Base;
			++I;
			if (!P) continue;
			if (!T) { P->SetVisibility(false, false); P->SetActive(false, false); continue; }
			P->SetTemplate(T);
			P->SetVisibility(true, false);
			P->SetActive(true, true);
		}
		RVLog::Line("Tornado", "look test " + std::to_string(g_Look + 1) + ": funnel " + Short(FunnelPath) + (Funnel ? "" : " (did not load)") +
			", base " + Short(BasePath) + (Base ? "" : " (did not load)"));
	}

	float GroundAt(UWorld* World, APlayerController* Player, float X, float Y, float Z)
	{
		static UKismetSystemLibrary* Ksl = UObject::FindObject<UKismetSystemLibrary>();
		FHitResult Hit{};
		std::vector<AActor*> Ignore;
		if (Player && Player->AcknowledgedPawn) Ignore.push_back(Player->AcknowledgedPawn);
		TArray<AActor*> View; View._data = Ignore.data(); View._count = View._max = (int)Ignore.size();
		const bool Got = Ksl && Ksl->LineTraceSingle(World, FVector(X, Y, Z + 30000), FVector(X, Y, Z - 30000),
			ETraceTypeQuery::TraceTypeQuery1, false, View, EDrawDebugTrace::None, &Hit, true, FLinearColor(), FLinearColor(), 0) &&
			Hit.bBlockingHit && !Hit.bStartPenetrating;
		return Got ? Hit.ImpactPoint.Z : Z;
	}

	void Hide()
	{
		for (auto& Slot : g_Fx)
			if (UParticleSystemComponent* P = Slot.Get()) { P->SetActive(false, false); P->SetVisibility(false, false); }
	}

	void Reset(UWorld* World)
	{
		// The old world's actor and emitters went with it - never touch them.
		g_World = World; g_Owner = {}; g_Fx = {}; g_Built = false; g_Failed = false;
		g_Start = -1; g_Look = -1;
	}
}

namespace WorldTornado
{
	void SetLocalTest(bool On)
	{
		if (g_LocalTest.exchange(On) != On)
			RVLog::Line("Tornado", On ? "local test: a tornado on this screen only (looks only - nobody is thrown)" : "local test: tornado off");
	}

	void Tick(UWorld* World, APlayerController* Player, double /*Seconds*/)
	{
		if (!World || !Player || !Player->PlayerCameraManager) return;
		if (World != g_World) Reset(World);
		const bool On = g_LocalTest.load();
		if (!On)
		{
			if (g_Start >= 0) { Hide(); g_Start = -1; g_Look = -1; }
			return;
		}
		if (g_Failed) return;
		if (!g_Built || !g_Owner.Get())
		{
			g_Fx = {};
			g_Built = Build(World);
			if (!g_Built) { g_Failed = true; return; }
		}
		const double T = Now();
		const FVector Cam = Player->PlayerCameraManager->GetCameraLocation();
		if (g_Start < 0)
		{
			// 150 m in front of the camera, on the ground there.
			const float Yaw = Player->PlayerCameraManager->GetCameraRotation().Yaw * 3.14159265f / 180.0f;
			g_Home = FVector(Cam.X + std::cos(Yaw) * 15000.0f, Cam.Y + std::sin(Yaw) * 15000.0f, Cam.Z);
			g_Centre = g_Home;
			g_Ground = GroundAt(World, Player, g_Centre.X, g_Centre.Y, Cam.Z);
			g_Start = T; g_LookAt = T; g_NextGround = T + 1.0;
			NextLook();
		}
		if (T - g_LookAt >= kLookSec) { g_LookAt = T; NextLook(); }

		// A slow wander within 60 m of where it started (the server's tornado moves on its own path).
		static double s_Last = T;
		const float Dt = (float)(std::min)(0.1, T - s_Last); s_Last = T;
		static float s_Heading = 0.0f;
		s_Heading += (Rand01() - 0.5f) * 1.5f * Dt;
		const float Dx = g_Centre.X - g_Home.X, Dy = g_Centre.Y - g_Home.Y;
		if (Dx * Dx + Dy * Dy > 6000.0f * 6000.0f) s_Heading = std::atan2(-Dy, -Dx);   // back toward home
		g_Centre.X += std::cos(s_Heading) * 700.0f * Dt;
		g_Centre.Y += std::sin(s_Heading) * 700.0f * Dt;
		if (T >= g_NextGround) { g_NextGround = T + 1.0; g_Ground = GroundAt(World, Player, g_Centre.X, g_Centre.Y, g_Ground); }

		// Forming: it grows from the ground over the first 4 s.
		const float Grow = (float)(std::min)(1.0, (T - g_Start) / 4.0);
		const double Spin = T / kTurnSec * 6.2831853;
		int I = 0;
		for (int L = 0; L < kLevels; ++L)
			for (int K = 0; K < kPerLevel; ++K, ++I)
				if (UParticleSystemComponent* P = g_Fx[I].Get())
				{
					const float F = (float)L / (kLevels - 1);
					const float R = kRadiusLow + (kRadiusTop - kRadiusLow) * std::pow(F, 1.5f);
					const double A = Spin + 6.2831853 * K / kPerLevel + L * 0.6;
					const FVector At(g_Centre.X + (float)std::cos(A) * R, g_Centre.Y + (float)std::sin(A) * R, g_Ground + kHeight * F * Grow);
					P->K2_SetWorldLocation(At, false, nullptr, true);
					const float S = (1.0f + 3.0f * F) * Grow;
					P->SetWorldScale3D(FVector(S, S, S));
				}
		for (int K = 0; K < kBase; ++K, ++I)
			if (UParticleSystemComponent* P = g_Fx[I].Get())
			{
				const double A = Spin * 1.3 + 6.2831853 * K / kBase;
				P->K2_SetWorldLocation(FVector(g_Centre.X + (float)std::cos(A) * kBaseRadius, g_Centre.Y + (float)std::sin(A) * kBaseRadius, g_Ground + 100.0f), false, nullptr, true);
				P->SetWorldScale3D(FVector(2.0f, 2.0f, 2.0f));
			}
	}
}
