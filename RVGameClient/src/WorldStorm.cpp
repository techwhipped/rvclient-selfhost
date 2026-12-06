// WorldStorm.cpp - see WorldStorm.h.
#include "pch.h"
#include "WorldStorm.h"
#include "Logger.h"

#include "SDK/Engine_Classes.h"
#include "SDK/Engine_Params.h"

#include <windows.h>
#include <xaudio2.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

using namespace CG;

namespace
{
	// ---------------------------------------------------------------- limits (plan: at most two bolts, two lights, four thunders)
	constexpr int kBolts = 2;                 // bolts shown at once
	constexpr int kSegsPerBolt = 96;          // 32 main channel + 2 cloud crawlers + up to 5 branches, 8 each
	constexpr int kThunderVoices = 4;
	constexpr int kPendingMax = 8;            // strikes waiting to be shown
	constexpr double kExpireSec = 2.0;        // a strike that could not be shown within this is dropped, not replayed late
	constexpr float kThunderMaxM = 9000.0f;   // no thunder from further away than this
	constexpr float kLightMaxM = 8000.0f;     // no flash light for strikes further away than this

	struct Strike
	{
		uint32_t Id = 0; FVector Top{}, End{}; uint32_t Seed = 0; int Strength = 2; bool Cloud = false; double Received = 0;
		double Hold = 0;   // seconds held fully on before the flashes (the dev launcher's test bolt only)
	};

	std::mutex g_Mx;                          // g_Pending, g_Seen, g_Match, g_LocalLevel
	std::deque<Strike> g_Pending;
	std::unordered_set<uint32_t> g_Seen;      // this match's strike ids - a strike resent or duplicated is shown once
	std::string g_Match;
	std::atomic<int> g_LocalLevel{ 0 };
	std::atomic<bool> g_LocalChanged{ false }; // bridge requests; only Tick writes game-thread timing

	double Now()
	{
		using namespace std::chrono;
		static const auto Start = steady_clock::now();
		return duration<double>(steady_clock::now() - Start).count();
	}

	uint32_t Next(uint32_t& S) { S ^= S << 13; S ^= S >> 17; S ^= S << 5; return S; }
	float Rand01(uint32_t& S) { return (Next(S) & 0xFFFFFF) / 16777216.0f; }
	float RandRange(uint32_t& S, float A, float B) { return A + (B - A) * Rand01(S); }

	bool Finite(const FVector& V) { return std::isfinite(V.X) && std::isfinite(V.Y) && std::isfinite(V.Z); }
	FVector Add(const FVector& A, const FVector& B) { return FVector(A.X + B.X, A.Y + B.Y, A.Z + B.Z); }
	FVector Sub(const FVector& A, const FVector& B) { return FVector(A.X - B.X, A.Y - B.Y, A.Z - B.Z); }
	FVector Mul(const FVector& A, float K) { return FVector(A.X * K, A.Y * K, A.Z * K); }
	float Len(const FVector& A) { return std::sqrt(A.X * A.X + A.Y * A.Y + A.Z * A.Z); }

	// ---------------------------------------------------------------- engine objects (game thread only)
	// The same serial-checked reference WorldPrecipitation uses: a streamed world can reuse an object's slot.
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

	struct Bolt
	{
		std::array<Ref<UStaticMeshComponent>, kSegsPerBolt> Segs;
		std::array<float, kSegsPerBolt> Reveal{};   // seconds into the leader when each piece shows (top first)
		std::array<bool, kSegsPerBolt> On{};
		Ref<UPointLightComponent> Light;
		Ref<UMaterialInstanceDynamic> Glow;          // this bolt's own copy of the glow, so it can fade
		bool Busy = false; double Shown = 0, Hold = 0; float Peak = 0, Bright = -1; int Used = 0, Strokes = 2;
	};

	UWorld* g_World = nullptr;
	Ref<AActor> g_Owner;
	std::array<Bolt, kBolts> g_Pool;
	bool g_Built = false, g_Failed = false;
	UStaticMesh* g_Cylinder = nullptr;
	UMaterialInterface* g_Glow = nullptr;
	UMaterialInterface* g_GlowParent = nullptr;   // the crates' emissive material each bolt copies (null: no fading)
	std::vector<FName> g_GlowColours, g_GlowScalars;
	float g_CylHeight = 100.0f, g_CylWidth = 100.0f;

	void ForgetAssets()
	{
		// C++ globals are not Unreal GC roots. Never reuse a previous world's material instance.
		g_Cylinder = nullptr; g_Glow = nullptr; g_GlowParent = nullptr;
		g_GlowColours.clear(); g_GlowScalars.clear();
	}

	// The glow at Level (0..1): the colour that read as lightning at 1 (screenshot 11:05), dimmer below.
	void SetBright(UMaterialInstanceDynamic* Mid, float Level)
	{
		const float K = 0.15f + 0.85f * Level;
		for (const FName& N : g_GlowColours) Mid->SetVectorParameterValue(N, FLinearColor(2.6f * K, 3.0f * K, 4.4f * K, 1.0f));
		for (const FName& N : g_GlowScalars) Mid->SetScalarParameterValue(N, 6.0f * K);
	}
	double g_NextLocal = 0;
	uint32_t g_LocalSeed = 0x9E3779B9u, g_LocalId = 0;
	int g_Lines = 0;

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

	void Say(const std::string& Text) { if (g_Lines++ < 200) RVLog::Line("Storm", Text); }

	// The pool lives on the storm's own actor (Tick spawns it - shown in game, unlike the camera manager), in world space.
	bool Build(AActor* Owner)
	{
		if (!g_Cylinder)
		{
			UObject* Mesh = Load(L"/Engine/BasicShapes/Cylinder.Cylinder");
			if (!Mesh || !Mesh->IsA(UStaticMesh::StaticClass()))
			{
				RVLog::Line("Storm", "lightning off: the cylinder mesh did not load");
				return false;
			}
			g_Cylinder = static_cast<UStaticMesh*>(Mesh);
			// The engine's EmissiveMeshMaterial glowed too dimly to see through night / rain fog (2026-11-05: 18 strikes
			// shown, none seen). The game's own glowing materials are tried first: the first one with a colour /
			// emissive parameter is copied and pushed to a bright blue-white, every candidate's parameters are logged.
			// The particle trail material drew NOTHING on a mesh (it has no static-mesh shaders in the shipped game:
			// "Had to pass SMU back to game thread" in the game's log, local test 2026-11-05). The crates' emissive
			// material is made for meshes: it goes first, with every usual colour / emissive name tried on a copy.
			static UKismetMaterialLibrary* Lib = UObject::FindObject<UKismetMaterialLibrary>();
			if (UObject* Crate = Load(L"/Game/VFX/Materials/M_CrateEmissive.M_CrateEmissive"))
				if (Crate->IsA(UMaterialInterface::StaticClass()) && Lib)
					{
						// 9/10/14 bloomed into a wide pillar (screenshot 11:02); SetBright's 2.6/3/4.4 at full is the look.
						for (const char* N : { "Color", "EmissiveColor", "Emissive", "EmissiveColour", "Tint", "GlowColor", "BaseColor" })
						{
							const FName Name(N);
							if (Name.ComparisonIndex) g_GlowColours.push_back(Name);
						}
						for (const char* N : { "EmissiveStrength", "EmissiveIntensity", "Intensity", "Brightness", "Glow" })
						{
							const FName Name(N);
							if (Name.ComparisonIndex) g_GlowScalars.push_back(Name);
						}
						// Keep the asset here; the component-owned MIDs below are the only dynamic copies.
						g_Glow = static_cast<UMaterialInterface*>(Crate);
						g_GlowParent = static_cast<UMaterialInterface*>(Crate);
						RVLog::Line("Storm", "bolts use M_CrateEmissive (a mesh material), made bright");
					}
			static const wchar_t* const kLooks[] = { L"" };
			for (const wchar_t* Path : kLooks)
			{
				if (g_Glow || !*Path) break;
				UObject* A = Load(Path);
				if (!A || !A->IsA(UMaterialInstance::StaticClass())) continue;
				auto* Inst = static_cast<UMaterialInstance*>(A);
				std::string Names; std::vector<FName> Glow;
				for (int I = 0; I < Inst->VectorParameterValues.Count(); ++I)
				{
					const FName N = Inst->VectorParameterValues[I].ParameterInfo.Name;
					std::string S = N.GetName(), Low = S;
					for (char& C : Low) C = (char)tolower((unsigned char)C);
					Names += " '" + S + "'";
					if (Low.find("color") != std::string::npos || Low.find("colour") != std::string::npos || Low.find("emissive") != std::string::npos ||
						Low.find("tint") != std::string::npos || Low.find("glow") != std::string::npos) Glow.push_back(N);
				}
				RVLog::Line("Storm", "bolt look " + A->GetName() + " colour parameters:" + (Names.empty() ? std::string(" none") : Names));
				if (Glow.empty() || !Lib) continue;
				UMaterialInstanceDynamic* Mid = Lib->CreateDynamicMaterialInstance(Owner, Inst, FName(), EMIDCreationFlags::Transient);
				if (!Mid) continue;
				for (const FName& N : Glow) Mid->SetVectorParameterValue(N, FLinearColor(9.0f, 10.0f, 14.0f, 1.0f));
				g_Glow = Mid;
				RVLog::Line("Storm", "bolts use " + A->GetName() + ", made bright (" + std::to_string(Glow.size()) + " parameter(s))");
				break;
			}
			if (!g_Glow)
			{
				UObject* Mat = Load(L"/Engine/EngineMaterials/EmissiveMeshMaterial.EmissiveMeshMaterial");
				if (!Mat || !Mat->IsA(UMaterialInterface::StaticClass()))
				{
					RVLog::Line("Storm", "lightning off: no glowing material loaded");
					return false;
				}
				g_Glow = static_cast<UMaterialInterface*>(Mat);
			}
			const FBoxSphereBounds B = g_Cylinder->GetBounds();
			g_CylHeight = (std::max)(1.0f, 2.0f * B.BoxExtent.Z);
			g_CylWidth = (std::max)(1.0f, 2.0f * (std::max)(B.BoxExtent.X, B.BoxExtent.Y));
		}
		int Made = 0;
		static UKismetMaterialLibrary* MatLib = UObject::FindObject<UKismetMaterialLibrary>();
		for (Bolt& Slot : g_Pool)
		{
			// Each bolt its own glow, so two bolts fade on their own.
			UMaterialInterface* Look = g_Glow;
			if (g_GlowParent && MatLib)
				if (UMaterialInstanceDynamic* Mid = MatLib->CreateDynamicMaterialInstance(Owner, g_GlowParent, FName(), EMIDCreationFlags::Transient))
				{
					SetBright(Mid, 1.0f);
					Slot.Glow.Set(Mid);
					Look = Mid;
				}
			for (auto& Seg : Slot.Segs)
			{
				UActorComponent* C = Owner->AddComponentByClass(UStaticMeshComponent::StaticClass(), false, Identity(), false);
				if (!C || !C->IsA(UStaticMeshComponent::StaticClass())) continue;
				auto* M = static_cast<UStaticMeshComponent*>(C);
				M->SetMobility(EComponentMobility::Movable);
				M->SetAbsolute(true, true, true);
				M->SetCollisionEnabled(ECollisionEnabled::NoCollision);
				M->SetGenerateOverlapEvents(false);
				M->SetCastShadow(false);
				M->SetReceivesDecals(false);
				M->bCanEverAffectNavigation = false;
				if (!M->SetStaticMesh(g_Cylinder)) { M->K2_DestroyComponent(M); continue; }
				M->SetMaterial(0, Look);
				M->SetVisibility(false, false);
				Seg.Set(M); ++Made;
			}
			UActorComponent* L = Owner->AddComponentByClass(UPointLightComponent::StaticClass(), true, Identity(), false);
			if (L && L->IsA(UPointLightComponent::StaticClass()))
			{
				auto* P = static_cast<UPointLightComponent*>(L);
				P->SetMobility(EComponentMobility::Movable);
				P->SetAbsolute(true, true, true);
				P->SetCastShadows(false);
				P->SetAttenuationRadius(25000.0f);
				P->SetSourceRadius(400.0f);
				P->SetLightColor(FLinearColor(0.78f, 0.84f, 1.0f, 1.0f), true);
				P->SetIntensity(0.0f);
				Slot.Light.Set(P);
			}
			Slot.Busy = false; Slot.On.fill(false);
		}
		RVLog::Line("Storm", "lightning ready: " + std::to_string(Made) + " bolt segment(s) using " + g_Glow->GetName());
		return Made > 0;
	}

	// ---------------------------------------------------------------- the bolt's shape (same seed = same bolt everywhere)
	struct Seg { FVector A, B; float W; float R = 0; };   // R: seconds into the leader when it shows

	FVector Perp(const FVector& Dir, uint32_t& S)
	{
		FVector R(RandRange(S, -1, 1), RandRange(S, -1, 1), RandRange(S, -1, 1));
		const float L = Len(Dir);
		if (L > 0.0f)
		{
			const FVector D = Mul(Dir, 1.0f / L);
			const float Dot = R.X * D.X + R.Y * D.Y + R.Z * D.Z;
			R = Sub(R, Mul(D, Dot));
		}
		const float RL = Len(R);
		return RL > 1e-4f ? Mul(R, 1.0f / RL) : FVector(1, 0, 0);
	}

	// A jagged line: the straight one split in half again and again, each new middle point pushed sideways.
	void Channel(const FVector& A, const FVector& B, int Depth, float Jag, uint32_t& S, std::vector<FVector>& Out)
	{
		std::vector<FVector> Pts{ A, B };
		float Disp = Len(Sub(B, A)) * Jag;
		for (int Level = 0; Level < Depth; ++Level)
		{
			std::vector<FVector> Next{ Pts[0] };
			for (size_t I = 1; I < Pts.size(); ++I)
			{
				const FVector Mid = Mul(Add(Pts[I - 1], Pts[I]), 0.5f);
				Next.push_back(Add(Mid, Mul(Perp(Sub(Pts[I], Pts[I - 1]), S), RandRange(S, -Disp, Disp))));
				Next.push_back(Pts[I]);
			}
			Pts.swap(Next);
			Disp *= 0.55f;
		}
		Out = Pts;
	}

	// Real lightning (owner 2026-11-05: "more realistic, more directly out of the clouds"): a fine zig-zag main
	// channel, thin at the cloud and thicker near the ground; two "crawlers" spreading sideways along the cloud
	// base where it starts, so it comes out of the cloud rather than out of clear sky; and 3-5 forks that thin out
	// and mostly stop short of the ground. Every piece carries the moment the downward leader reaches it (R).
	constexpr double kLeaderSec = 0.10;
	void Shape(const Strike& K, float Width, std::vector<Seg>& Out)
	{
		uint32_t S = K.Seed ? K.Seed : 1u;
		std::vector<FVector> Main;
		Channel(K.Top, K.End, 5, K.Cloud ? 0.08f : 0.09f, S, Main);   // 33 points, 32 pieces
		const size_t N = Main.size() - 1;
		for (size_t I = 1; I <= N; ++I)
		{
			const float F = (float)I / N;
			Out.push_back({ Main[I - 1], Main[I], Width * (0.45f + 0.55f * F), (float)(kLeaderSec * F) });
		}
		const FVector Dir = Sub(K.End, K.Top);
		const float Span = Len(Dir);
		const FVector Down = Mul(Dir, 1.0f / (std::max)(1.0f, Span));
		auto Arm = [&](const FVector& Start, FVector Way, float W0, float W1, float R0)
		{
			if (Out.size() + 8 > (size_t)kSegsPerBolt) return;
			std::vector<FVector> Pts;
			Channel(Start, Add(Start, Way), 3, 0.14f, S, Pts);         // 9 points, 8 pieces
			for (size_t I = 1; I < Pts.size(); ++I)
			{
				const float F = (float)I / (Pts.size() - 1);
				Out.push_back({ Pts[I - 1], Pts[I], W0 + (W1 - W0) * F, R0 + (float)(kLeaderSec * 0.35 * F) });
			}
		};
		// Along the cloud base: nearly level, either side of where the bolt leaves the cloud.
		for (int C = 0; C < 2; ++C)
		{
			FVector Side = Perp(Down, S); Side.Z *= 0.2f;
			const float SL = (std::max)(1e-3f, Len(Side));
			const float L = Span * RandRange(S, 0.18f, 0.32f) * (C ? -1.0f : 1.0f);
			const FVector Way(Side.X / SL * L, Side.Y / SL * L, -Span * RandRange(S, 0.0f, 0.05f));
			Arm(Main[1 + Next(S) % 3], Way, Width * 0.35f, Width * 0.12f, 0.0f);
		}
		// Forks down and out from the upper two thirds of the channel.
		const int Forks = (std::min)(5, 2 + K.Strength + (int)(Rand01(S) * 1.5f));
		for (int B = 0; B < Forks; ++B)
		{
			const size_t From = 3 + Next(S) % 19;
			const FVector Start = Main[(std::min)(From, N - 1)];
			FVector Way = Add(Down, Mul(Perp(Dir, S), RandRange(S, 0.6f, 1.2f)));
			Way = Mul(Way, Span * RandRange(S, 0.10f, 0.28f) / (std::max)(1e-3f, Len(Way)));
			Arm(Start, Way, Width * 0.38f, Width * 0.10f, (float)(kLeaderSec * From / N));
		}
	}

	// The cylinder (axis Z) laid along A -> B.
	FTransform Along(const Seg& G)
	{
		FTransform T = Identity();
		const FVector D = Sub(G.B, G.A);
		const float L = (std::max)(1.0f, Len(D));
		const FVector U = Mul(D, 1.0f / L);
		// Rotation taking (0,0,1) onto U: axis z x U, angle acos(U.z).
		const float Cos = std::clamp(U.Z, -1.0f, 1.0f);
		FVector Axis(-U.Y, U.X, 0.0f);
		const float AL = Len(Axis);
		if (AL < 1e-5f) Axis = FVector(1, 0, 0); else Axis = Mul(Axis, 1.0f / AL);
		const float Half = std::acos(Cos) * 0.5f, Sin = std::sin(Half);
		T.Rotation.X = Axis.X * Sin; T.Rotation.Y = Axis.Y * Sin; T.Rotation.Z = Axis.Z * Sin; T.Rotation.W = std::cos(Half);
		T.Translation = Mul(Add(G.A, G.B), 0.5f);
		T.Scale3D = FVector(G.W / g_CylWidth, G.W / g_CylWidth, L / g_CylHeight);
		return T;
	}

	// ---------------------------------------------------------------- thunder: an original sound made here
	// A crack (only close by) and a rolling rumble: shaped noise, darker and quieter the further away, panned to
	// where the bolt is. Played through XAudio2 (xaudio2_9.dll - Windows 10+, and Wine), at most kThunderVoices.
	typedef HRESULT(WINAPI* XAudio2CreateFn)(IXAudio2**, UINT32, XAUDIO2_PROCESSOR);
	struct ThunderJob { double Due; uint32_t Seed; float DistM; float Pan; int Strength; unsigned Gen; };
	std::mutex g_AudioMx;
	std::condition_variable g_AudioCv;
	std::deque<ThunderJob> g_Jobs;
	std::atomic<unsigned> g_Gen{ 0 };
	bool g_AudioStarted = false;

	constexpr int kRate = 22050;

	std::vector<int16_t> MakeThunder(const ThunderJob& J)
	{
		uint32_t S = J.Seed * 2654435761u + 7u;
		const float Near = std::clamp(1.0f - J.DistM / 2500.0f, 0.0f, 1.0f);
		const float Seconds = 5.5f + (std::min)(J.DistM / 1500.0f, 2.5f);
		const int N = (int)(Seconds * kRate);
		std::vector<float> Mono(N, 0.0f);

		// Rolls: a few swells of rumble, later and longer the further away.
		struct Roll { float Start, Attack, Decay, Amp; };
		std::vector<Roll> Rolls;
		const int Count = 3 + (int)(Next(S) % 4);
		for (int I = 0; I < Count; ++I)
			Rolls.push_back({ I == 0 ? 0.0f : RandRange(S, 0.1f, 1.6f + J.DistM / 2500.0f), RandRange(S, 0.05f, 0.35f),
				RandRange(S, 0.7f, 1.8f), I == 0 ? 1.0f : RandRange(S, 0.35f, 0.95f) });

		float Brown = 0, Low = 0, Clap = 0;
		const float LowK = 0.02f + 0.04f * Near;   // closer = a little brighter rumble (0.10 more read as hiss)
		for (int I = 0; I < N; ++I)
		{
			const float T = (float)I / kRate;
			const float White = RandRange(S, -1.0f, 1.0f);
			Brown = Brown * 0.996f + White * 0.06f;
			Low += (Brown - Low) * LowK;
			float Env = 0;
			for (const Roll& R : Rolls)
			{
				const float Rt = T - R.Start;
				if (Rt < 0) continue;
				Env += R.Amp * (Rt < R.Attack ? Rt / R.Attack : std::exp(-(Rt - R.Attack) / R.Decay));
			}
			float V = Low * Env * 3.0f;
			// A close strike opens with a deep clap: low noise, quick attack, half-second decay. The first version's
			// bright high-passed "crack" read as a whoosh, like a fighting move (owner 2026-11-05), so no hiss at all.
			Clap += (White - Clap) * 0.05f;
			if (Near > 0 && T < 1.2f)
				V += Clap * (T < 0.015f ? T / 0.015f : std::exp(-(T - 0.015f) / 0.35f)) * Near * 2.2f;
			Mono[I] = V;
		}
		float Peak = 1e-4f;
		for (float V : Mono) Peak = (std::max)(Peak, std::fabs(V));
		const float Gain = std::clamp(1.4f / (1.0f + J.DistM / 1200.0f), 0.12f, 1.0f) * (0.75f + 0.125f * J.Strength) * 0.8f;
		const float Pan = std::clamp(J.Pan, -1.0f, 1.0f);
		const float Lg = std::cos((Pan + 1.0f) * 0.7853982f), Rg = std::sin((Pan + 1.0f) * 0.7853982f);
		std::vector<int16_t> Out(N * 2);
		const int FadeIn = kRate / 200, FadeOut = (int)(0.6f * kRate);
		for (int I = 0; I < N; ++I)
		{
			float V = Mono[I] / Peak * 0.9f * Gain;
			if (I < FadeIn) V *= (float)I / FadeIn;
			if (I > N - FadeOut) V *= (float)(N - I) / FadeOut;
			Out[I * 2] = (int16_t)std::clamp(V * Lg * 32767.0f, -32767.0f, 32767.0f);
			Out[I * 2 + 1] = (int16_t)std::clamp(V * Rg * 32767.0f, -32767.0f, 32767.0f);
		}
		return Out;
	}

	void AudioThread()
	{
		HMODULE Lib = LoadLibraryW(L"xaudio2_9.dll");
		if (!Lib) Lib = LoadLibraryW(L"xaudio2_9redist.dll");
		auto Create = Lib ? (XAudio2CreateFn)GetProcAddress(Lib, "XAudio2Create") : nullptr;
		IXAudio2* Engine = nullptr; IXAudio2MasteringVoice* Master = nullptr;
		CoInitializeEx(nullptr, COINIT_MULTITHREADED);   // this thread's own; already-initialised is fine too
		if (!Create || FAILED(Create(&Engine, 0, XAUDIO2_DEFAULT_PROCESSOR)) || !Engine ||
			FAILED(Engine->CreateMasteringVoice(&Master)) || !Master)
		{
			RVLog::Line("Storm", "thunder off: XAudio2 could not start");
			if (Engine) Engine->Release();
			return;
		}
		RVLog::Line("Storm", "thunder: sound engine ready (XAudio2, default output device)");
		int Played = 0;
		struct Playing { IXAudio2SourceVoice* Voice; std::vector<int16_t> Pcm; unsigned Gen; };
		std::vector<Playing> Live;
		WAVEFORMATEX Fmt{}; Fmt.wFormatTag = WAVE_FORMAT_PCM; Fmt.nChannels = 2; Fmt.nSamplesPerSec = kRate;
		Fmt.wBitsPerSample = 16; Fmt.nBlockAlign = 4; Fmt.nAvgBytesPerSec = kRate * 4;
		for (;;)
		{
			ThunderJob Job{};
			{
				std::unique_lock<std::mutex> Lock(g_AudioMx);
				g_AudioCv.wait_for(Lock, std::chrono::milliseconds(250));
				// Finished voices go first (their buffers die with them).
				for (auto It = Live.begin(); It != Live.end();)
				{
					XAUDIO2_VOICE_STATE St{}; It->Voice->GetState(&St);
					if (St.BuffersQueued == 0 || It->Gen != g_Gen.load()) { It->Voice->DestroyVoice(); It = Live.erase(It); } else ++It;
				}
				const unsigned Gen = g_Gen.load();
				while (!g_Jobs.empty() && g_Jobs.front().Gen != Gen) g_Jobs.pop_front();   // an old world's thunder
				if (g_Jobs.empty() || g_Jobs.front().Due > Now()) continue;
				Job = g_Jobs.front(); g_Jobs.pop_front();
			}
			if ((int)Live.size() >= kThunderVoices) continue;   // busy sky: this one is not heard
			Playing P{ nullptr, MakeThunder(Job), Job.Gen };
			if (Job.Gen != g_Gen.load()) continue; // world changed while synthesizing the sound
			HRESULT Hr = Engine->CreateSourceVoice(&P.Voice, &Fmt);
			if (FAILED(Hr) || !P.Voice)
			{
				if (Played < 40) RVLog::Line("Storm", "thunder: could not make a voice (0x" + std::to_string((unsigned long)Hr) + ")");
				continue;
			}
			XAUDIO2_BUFFER Buf{}; Buf.Flags = XAUDIO2_END_OF_STREAM;
			Buf.AudioBytes = (UINT32)(P.Pcm.size() * sizeof(int16_t)); Buf.pAudioData = reinterpret_cast<const BYTE*>(P.Pcm.data());
			if (FAILED(Hr = P.Voice->SubmitSourceBuffer(&Buf)) || FAILED(Hr = P.Voice->Start(0)))
			{
				if (Played < 40) RVLog::Line("Storm", "thunder: playing failed (0x" + std::to_string((unsigned long)Hr) + ")");
				P.Voice->DestroyVoice(); continue;
			}
			if (Played++ < 40)
				RVLog::Line("Storm", "thunder playing: " + std::to_string((int)Job.DistM) + " m, pan " + std::to_string(Job.Pan).substr(0, 5) +
					", " + std::to_string(P.Pcm.size() / 2 / kRate) + " s, " + std::to_string((int)Live.size() + 1) + " playing");
			Live.push_back(std::move(P));
		}
	}

	void QueueThunder(const ThunderJob& J)
	{
		std::lock_guard<std::mutex> Lock(g_AudioMx);
		if (!g_AudioStarted) { g_AudioStarted = true; std::thread(AudioThread).detach(); }
		std::deque<ThunderJob>::iterator At = g_Jobs.begin();
		while (At != g_Jobs.end() && At->Due <= J.Due) ++At;
		if (g_Jobs.size() < 8) g_Jobs.insert(At, J);
		g_AudioCv.notify_one();
	}

	// ---------------------------------------------------------------- the sky flash
	// One soft sky pulse per strike. Bolt return strokes remain detailed, but the entire sky does not strobe.
	// SkyFrame restores our last colour BEFORE weather runs and composes AFTER it, so weather owns the baseline.
	Ref<UExponentialHeightFogComponent> g_Fog;
	FLinearColor g_FogBase{};
	FLinearColor g_FogWritten{};
	bool g_FogApplied = false;
	double g_FlashAt = -1.0;
	float g_FlashGain = 0;

	float Level(double Age, int Strokes);

	void RestoreFlash()
	{
		if (!g_FogApplied) return;
		if (auto* F = g_Fog.Get())
		{
			const auto& C = F->FogInscatteringColor;
			// If another system has written since us, that value is authoritative. Do not undo it.
			if (C.R == g_FogWritten.R && C.G == g_FogWritten.G && C.B == g_FogWritten.B && C.A == g_FogWritten.A)
				F->SetFogInscatteringColor(g_FogBase);
		}
		g_FogApplied = false;
	}

	void StartFlash(UWorld* World, float DistM, int Strength, double T)
	{
		if (!g_Fog.Get())
		{
			UGameplayStatics* Gs = UObject::FindObject<UGameplayStatics>();
			TArray<AActor*> Fogs;
			if (Gs) Gs->GetAllActorsOfClass(World, AExponentialHeightFog::StaticClass(), &Fogs);
			for (int32_t I = 0; I < Fogs.Count(); ++I)
				if (Fogs[I] && static_cast<AExponentialHeightFog*>(Fogs[I])->Component)
				{
					g_Fog.Set(static_cast<AExponentialHeightFog*>(Fogs[I])->Component);
					break;
				}
		}
		UExponentialHeightFogComponent* F = g_Fog.Get();
		if (!F) return;
		g_FlashAt = T;
		g_FlashGain = std::clamp(1.0f - DistM / 7000.0f, 0.15f, 1.0f) * (0.6f + 0.2f * Strength);
	}

	void AnimateFlash(double T)
	{
		if (g_FlashAt < 0) return;
		UExponentialHeightFogComponent* F = g_Fog.Get();
		if (!F) { g_FlashAt = -1; return; }
		const double Age = T - g_FlashAt;
		if (Age >= 0.9) { g_FlashAt = -1; return; }
		const float X = std::clamp(static_cast<float>(Age < 0.12 ? Age / 0.12 : (0.9 - Age) / 0.78), 0.0f, 1.0f);
		const float L = X * X * (3.0f - 2.0f * X); // smooth attack and decay
		const float Gain = g_FlashGain * L;
		const float K = 1.0f + 1.5f * Gain;
		g_FogBase = F->FogInscatteringColor;
		g_FogWritten = FLinearColor(g_FogBase.R * K + 0.07f * Gain, g_FogBase.G * K + 0.09f * Gain,
			g_FogBase.B * K + 0.14f * Gain, g_FogBase.A);
		F->SetFogInscatteringColor(g_FogWritten);
		g_FogApplied = true;
	}

	// ---------------------------------------------------------------- showing a strike
	void Show(const Strike& K, const FVector& Cam, float CamYawDeg, double T, UWorld* World)
	{
		Bolt* Slot = nullptr;
		for (Bolt& B : g_Pool) if (!B.Busy) { Slot = &B; break; }
		if (!Slot) return;   // two bolts already up: this one is skipped (its thunder too)
		const FVector Mid = Mul(Add(K.Top, K.End), 0.5f);
		const float DistUu = Len(Sub(K.Cloud ? Mid : K.End, Cam));
		const float DistM = DistUu / 100.0f;
		// Wider the further away, so a far bolt is still a line on screen rather than a hair.
		const float Width = std::clamp(DistUu * 0.0015f, 60.0f, 1500.0f) * (0.8f + 0.15f * K.Strength);
		std::vector<Seg> Segs;
		Shape(K, Width, Segs);
		// Pieces are placed hidden; Animate shows them as the leader comes down, then the strokes light them all.
		int Used = 0;
		for (size_t I = 0; I < Segs.size() && I < Slot->Segs.size(); ++I)
			if (UStaticMeshComponent* M = Slot->Segs[I].Get())
			{
				M->K2_SetWorldTransform(Along(Segs[I]), false, nullptr, true);
				M->SetVisibility(false, false);
				Slot->Reveal[Used] = Segs[I].R;
				Slot->On[Used] = false;
				if (Used != (int)I) std::swap(Slot->Segs[Used], Slot->Segs[I]);   // the drawn pieces first
				++Used;
			}
		Slot->Busy = true; Slot->Shown = T; Slot->Used = Used; Slot->Hold = K.Hold; Slot->Bright = -1;
		Slot->Strokes = 2 + (K.Strength >= 2 ? 1 : 0) + (K.Strength >= 3 && (K.Seed & 1) ? 1 : 0);   // 2-4 return strokes
		if (DistM < 8000.0f && K.Hold <= 0) StartFlash(World, DistM, K.Strength, T);
		Slot->Peak = DistM < kLightMaxM ? 120000.0f * (0.6f + 0.2f * K.Strength) : 0.0f;
		if (UPointLightComponent* L = Slot->Light.Get())
			L->K2_SetWorldLocation(K.Cloud ? Mid : Add(K.End, FVector(0, 0, 8000)), false, nullptr, true);

		float Pan = 0;
		{
			const float Yaw = CamYawDeg * 3.14159265f / 180.0f;
			const FVector To = Sub(K.Cloud ? Mid : K.End, Cam);
			const float H = std::sqrt(To.X * To.X + To.Y * To.Y);
			if (H > 1.0f) Pan = (To.X * -std::sin(Yaw) + To.Y * std::cos(Yaw)) / H;   // dot with the camera's right
		}
		const bool Hear = DistM <= kThunderMaxM;
		if (Hear) QueueThunder({ Now() + DistM / 343.0, K.Seed, DistM, Pan, K.Strength, g_Gen.load() });
		char B[200];
		snprintf(B, sizeof(B), "strike #%u %s %.0f m away (%s), %d piece(s)%s%s", K.Id, K.Cloud ? "in the clouds" : "to the ground",
			DistM, Pan < -0.3f ? "left" : Pan > 0.3f ? "right" : "ahead/behind", Used,
			K.Hold > 0 ? " [test bolt]" : "",
			Hear ? (", thunder in " + std::to_string((int)(DistM / 343.0f + 0.5f)) + " s").c_str() : ", too far to hear");
		Say(B);
	}

	// How real lightning flashes: a dim leader feels its way down from the cloud (kLeaderSec), then the return
	// stroke lights the whole channel, then 1-3 more strokes down the same path with short dark gaps, then a short
	// afterglow. About 0.7 s in all.
	float Level(double Age, int Strokes)
	{
		if (Age < kLeaderSec) return 0.35f;
		const double T = Age - kLeaderSec, On = 0.07, Gap = 0.06;
		for (int S = 0; S < Strokes; ++S)
		{
			const double St = S * (On + Gap);
			if (T < St) return 0.08f;
			if (T < St + On) return S == 0 ? 1.0f : (std::max)(0.55f, 0.9f - 0.12f * S);
		}
		const double End = (Strokes - 1) * (On + Gap) + On, F = (T - End) / 0.30;
		return F < 1.0 ? (float)(0.5 * (1.0 - F)) : 0.0f;
	}

	void Animate(double T)
	{
		for (Bolt& B : g_Pool)
		{
			if (!B.Busy) continue;
			const double Age = T - B.Shown;
			const bool Held = Age < B.Hold;
			const double A = Held ? 0.0 : Age - B.Hold;
			const float L = Held ? 1.0f : Level(A, B.Strokes);
			const bool Leader = !Held && B.Hold <= 0 && A < kLeaderSec;
			for (int I = 0; I < B.Used; ++I)
			{
				const bool Want = L > 0.02f && (!Leader || A >= B.Reveal[I]);
				if (Want == B.On[I]) continue;
				B.On[I] = Want;
				if (UStaticMeshComponent* M = B.Segs[I].Get()) M->SetVisibility(Want, false);
			}
			if (UMaterialInstanceDynamic* G = B.Glow.Get())
				if (std::fabs(L - B.Bright) > 0.03f) { SetBright(G, L); B.Bright = L; }
			if (UPointLightComponent* P = B.Light.Get()) P->SetIntensity(B.Peak * (Leader ? 0.1f : L));
			if (!Held && !Leader && L <= 0.0f)
			{
				for (int I = 0; I < B.Used; ++I) if (UStaticMeshComponent* M = B.Segs[I].Get()) M->SetVisibility(false, false);
				B.On.fill(false);
				B.Busy = false;
			}
		}
	}

	// TEST: a strike made here, around the camera (WEATHER_STORM from the dev launcher).
	// Within 45 degrees of where the camera looks, so a test strike is seen (server strikes stay anywhere).
	bool LocalStrike(UWorld* World, APlayerController* Player, const FVector& Cam, float YawDeg, Strike& Out)
	{
		uint32_t& S = g_LocalSeed;
		Next(S);
		const float Ang = YawDeg * 3.14159265f / 180.0f + RandRange(S, -0.785f, 0.785f), Dist = RandRange(S, 30000.0f, 150000.0f);   // 0.3 - 1.5 km, inside the fog
		const float X = Cam.X + std::cos(Ang) * Dist, Y = Cam.Y + std::sin(Ang) * Dist;
		static UKismetSystemLibrary* Ksl = UObject::FindObject<UKismetSystemLibrary>();
		FHitResult Hit{};
		std::vector<AActor*> Ignore;
		if (Player && Player->AcknowledgedPawn) Ignore.push_back(Player->AcknowledgedPawn);
		TArray<AActor*> View; View._data = Ignore.data(); View._count = View._max = (int)Ignore.size();
		const bool Ground = Ksl && Ksl->LineTraceSingle(World, FVector(X, Y, Cam.Z + 80000), FVector(X, Y, Cam.Z - 80000),
			ETraceTypeQuery::TraceTypeQuery1, false, View, EDrawDebugTrace::None, &Hit, true, FLinearColor(), FLinearColor(), 0) &&
			Hit.bBlockingHit && !Hit.bStartPenetrating;
		Out.Id = 0x80000000u | ++g_LocalId; Out.Seed = Next(S); Out.Strength = (std::max)(1, (std::min)(3, g_LocalLevel.load()));
		Out.Received = Now();
		// Far land has no collision loaded, so the trace mostly misses: the bolt then ends a little below the camera's
		// height - the terrain in front of it hides the end, so it still reads as a strike to the ground.
		// One in five is a bolt between clouds instead.
		Out.Cloud = Rand01(S) < 0.2f;
		if (!Out.Cloud)
		{
			Out.End = Ground ? FVector(Hit.ImpactPoint.X, Hit.ImpactPoint.Y, Hit.ImpactPoint.Z) : FVector(X, Y, Cam.Z - 2500.0f);
			Out.Top = FVector(X + RandRange(S, -25000, 25000), Y + RandRange(S, -25000, 25000), Out.End.Z + RandRange(S, 90000, 130000));
		}
		else
		{
			Out.Top = FVector(X, Y, Cam.Z + 120000);
			Out.End = FVector(X + RandRange(S, -60000, 60000), Y + RandRange(S, -60000, 60000), Cam.Z + RandRange(S, 80000, 110000));
		}
		return true;
	}

	void Reset(UWorld* World)
	{
		// The old world's components went with it - never touch them.
		g_World = World; g_Owner = {}; g_Built = false; g_Failed = false; g_Fog = {}; g_FlashAt = -1;
		g_FogApplied = false; g_NextLocal = 0; g_Lines = 0;
		ForgetAssets();
		for (Bolt& B : g_Pool) B = Bolt{};
		g_Gen.fetch_add(1);   // its pending thunder is dropped
		std::lock_guard<std::mutex> Lock(g_Mx);
		g_Pending.clear();
	}
}

namespace WorldStorm
{
	SkyFrame::SkyFrame(UWorld* InWorld) : World(InWorld)
	{
		if (World && World == g_World) RestoreFlash();
	}

	SkyFrame::~SkyFrame()
	{
		// Still finish a pulse after the last bolt disappears, including Weather's early-return paths.
		if (World && World == g_World) AnimateFlash(Now());
	}

	void OnLine(const std::string& Line)
	{
		if (g_LocalLevel.load() > 0) return; // local preview replaces incoming storms on this screen
		// RVSPEC|L|match|id|tx,ty,tz|gx,gy,gz|seed|strength|g/c
		std::vector<std::string> F;
		size_t At = 0;
		for (;;)
		{
			const size_t Bar = Line.find('|', At);
			F.push_back(Line.substr(At, Bar == std::string::npos ? std::string::npos : Bar - At));
			if (Bar == std::string::npos || F.size() > 12) break;
			At = Bar + 1;
		}
		// RVSPEC, L, match, id, top, end, seed, strength, kind = 9 fields (it said 10: every server strike was dropped).
		if (F.size() < 9 || F[0] != "RVSPEC" || F[1] != "L") return;
		Strike K;
		K.Id = (uint32_t)strtoul(F[3].c_str(), nullptr, 10);
		if (sscanf_s(F[4].c_str(), "%f,%f,%f", &K.Top.X, &K.Top.Y, &K.Top.Z) != 3) return;
		if (sscanf_s(F[5].c_str(), "%f,%f,%f", &K.End.X, &K.End.Y, &K.End.Z) != 3) return;
		K.Seed = (uint32_t)strtoul(F[6].c_str(), nullptr, 10);
		K.Strength = std::clamp(atoi(F[7].c_str()), 1, 3);
		K.Cloud = F[8] == "c";
		// Inside the island, with a bolt between 50 m and 6 km long - anything else is not a strike.
		const float Span = Len(Sub(K.Top, K.End));
		if (!K.Id || !Finite(K.Top) || !Finite(K.End) || std::fabs(K.Top.X) > 2.0e6f || std::fabs(K.Top.Y) > 2.0e6f ||
			std::fabs(K.End.X) > 2.0e6f || std::fabs(K.End.Y) > 2.0e6f || Span < 5000.0f || Span > 600000.0f) return;
		K.Received = Now();
		std::lock_guard<std::mutex> Lock(g_Mx);
		if (g_LocalLevel.load() > 0) return;
		if (F[2] != g_Match) { g_Match = F[2]; g_Seen.clear(); }
		if (!g_Seen.insert(K.Id).second) return;   // shown once
		if (g_Seen.size() > 512) g_Seen.clear();
		if ((int)g_Pending.size() >= kPendingMax) g_Pending.pop_front();
		g_Pending.push_back(K);
	}

	void SetLocalTest(int Intensity)
	{
		// 4 = the test bolt: one straight ahead every 6 s, held on 4 s - is a bolt drawn at all?
		const int Was = g_LocalLevel.exchange(std::clamp(Intensity, 0, 4));
		g_LocalChanged.store(true);
		if (Was != g_LocalLevel.load())
			RVLog::Line("Storm", Intensity == 4 ? std::string("local test: a test bolt 300 m in front, held 4 s, every 6 s")
				: Intensity > 0 ? "local test: thunderstorm on this screen only (intensity " + std::to_string(Intensity) + ")"
				: std::string("local test: thunderstorm off"));
	}

	void Tick(UWorld* World, APlayerController* Player, double /*Seconds*/)
	{
		if (!World || !Player || !Player->PlayerCameraManager) return;
		if (World != g_World) Reset(World);
		const double T = Now();
		const int Local = g_LocalLevel.load();
		if (g_LocalChanged.exchange(false))
		{
			g_NextLocal = 0;
			std::lock_guard<std::mutex> Lock(g_Mx);
			g_Pending.clear(); // no queued strikes from the previous preview/server mode
		}
		bool Any;
		{
			std::lock_guard<std::mutex> Lock(g_Mx);
			while (!g_Pending.empty() && T - g_Pending.front().Received > kExpireSec) g_Pending.pop_front();   // too late now
			Any = !g_Pending.empty();
		}
		bool Running = false;
		for (const Bolt& B : g_Pool) Running |= B.Busy;
		if (!Any && !Running && Local <= 0) return;
		if (g_Failed) return;

		// The bolts need an actor of their own that is shown in game. The camera manager first used is HIDDEN in
		// game, and so was every mesh on it (local test 2026-11-05: every strike drawn, none seen). The 3D rain
		// spawns its own actor the same way (WorldPrecipitation::Build).
		if (!g_Built || !g_Owner.Get())
		{
			ForgetAssets();
			for (Bolt& B : g_Pool) B = Bolt{};
			UGameplayStatics* Gs = UObject::FindObject<UGameplayStatics>();
			AActor* Owner = Gs ? Gs->BeginDeferredActorSpawnFromClass(World, AActor::StaticClass(), Identity(),
				ESpawnActorCollisionHandlingMethod::AlwaysSpawn, nullptr) : nullptr;
			if (Owner) Owner = Gs->FinishSpawningActor(Owner, Identity());
			if (!Owner) { RVLog::Line("Storm", "lightning off: could not make its actor"); g_Failed = true; return; }
			Owner->SetActorEnableCollision(false);
			Owner->SetActorHiddenInGame(false);
			g_Owner.Set(Owner);
			g_Built = Build(Owner);
			if (!g_Built) { g_Failed = true; return; }
		}
		const FVector Cam = Player->PlayerCameraManager->GetCameraLocation();
		const float Yaw = Player->PlayerCameraManager->GetCameraRotation().Yaw;

		if (Local == 4 && T >= g_NextLocal)
		{
			// The test bolt: 300 m along where the camera looks, from 250 m up down to below the camera's feet.
			g_NextLocal = T + 6.0;
			const float Y = Yaw * 3.14159265f / 180.0f;
			const FVector Ahead(Cam.X + std::cos(Y) * 30000.0f, Cam.Y + std::sin(Y) * 30000.0f, Cam.Z);
			Strike K;
			K.Id = 0x80000000u | ++g_LocalId; K.Seed = Next(g_LocalSeed); K.Strength = 3; K.Received = T; K.Hold = 4.0;
			K.Top = FVector(Ahead.X, Ahead.Y, Cam.Z + 25000.0f);
			K.End = FVector(Ahead.X + 3000.0f, Ahead.Y, Cam.Z - 1500.0f);
			std::lock_guard<std::mutex> Lock(g_Mx); g_Pending.push_back(K);
		}
		else if (Local > 0 && Local < 4 && T >= g_NextLocal)
		{
			static const float kGap[4][2] = { { 0, 0 }, { 35, 60 }, { 20, 35 }, { 12, 20 } };
			g_NextLocal = T + RandRange(g_LocalSeed, kGap[Local][0], kGap[Local][1]);
			Strike K;
			if (LocalStrike(World, Player, Cam, Yaw, K)) { std::lock_guard<std::mutex> Lock(g_Mx); g_Pending.push_back(K); }
		}
		for (;;)
		{
			Strike K;
			{
				std::lock_guard<std::mutex> Lock(g_Mx);
				if (g_Pending.empty()) break;
				bool Free = false;
				for (const Bolt& B : g_Pool) Free |= !B.Busy;
				if (!Free) break;
				K = g_Pending.front(); g_Pending.pop_front();
			}
			Show(K, Cam, Yaw, T, World);
		}
		Animate(T);
	}
}
