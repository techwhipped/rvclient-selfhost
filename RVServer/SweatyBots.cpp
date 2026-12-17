// SweatyBots: better Battle Royale bots. See SweatyBots.h for the contract with dllmain.cpp.
//
// Three rules shape everything in this file:
//  1. Cheap. No walk of the object table by name and no first call of an SDK function thunk
//     on the game thread in a match (each of those is a full table walk that builds a string
//     per object). Everything we call is resolved by our own sliced resolver.
//  2. A bot never dies to anything we do. Every move of a bot goes through one teleport that
//     checks the ground under the destination and turns fall damage off first.
//  3. One owner of a bot's movement input per frame. Each bot has exactly one state, and only
//     that state's rule may add input or press a button.

#include "pch.h"
#include "SweatyBots.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>
#include <unordered_map>
#include <algorithm>

using namespace CG;

// The kit's globals (dllmain.cpp).
extern uintptr_t GameBase;
extern ASheikGameModeBR* SheikGameMode;
extern ASheikGameStateBR* SheikGameState;
extern UKismetSystemLibrary* KismetSystemLibrary;

namespace SweatyBots
{

// ---------------------------------------------------------------------------------------------
// Config. Keys are matched whole (trimmed), so one key is never mistaken for another that
// starts the same way.
// ---------------------------------------------------------------------------------------------
namespace Cfg
{
	bool Enabled = true;
	int NavJobsBuild = 4;       // tile build jobs until the ring's mesh is first built (the barge countdown), then NavJobs
	int NavJobs = 2;            // tile build jobs; the engine's own value. A large value hitches a 2-core host
	bool NavGeom = true;        // give the map's static meshes the NavCollision the cook left out, so buildings are walk mesh
	bool NavNoWater = true;     // no walk mesh below the water line (a nav modifier of the engine's Null area)
	bool NavLinks = true;       // drop links off roofs and tower tops (found on the built mesh, kept in SweatyBotsLinks.txt)
	bool NavGeomInstanced = true;  // instanced mesh components too (cliffs, rock rows); false leaves them terrain-only
	int NavGeomBudgetUs = 1000; // its time a frame during the barge countdown, microseconds
	int RingNavMaxM = 350;      // the ring's mesh disc is the first ring plus 15 m, at most this many metres
	bool OwnInvoker = true;     // a bot outside the ring's disc builds mesh around itself
	bool Climb = true;          // the climb switches, the climb drive and the climb entry
	int ClimbPatienceSec = 20;  // a climbing bot counts as trapped (and lets go) only after this long without progress
	bool ClimbStopPath = false; // stop a climbing bot's path following (off: with buildings in the mesh it is not needed, and the stop left the tree's move task with no move)
	bool ClimbTrace = false;    // log the first climbs of a match every quarter second (diagnostics)
	bool Errands = true;        // a bot with nothing to do climbs to the rare boxes on a roof near it, and up after its fight
	bool Rotation = true;       // walk to the next ring before the storm catches the bot outside it
	int ErrandMax = 6;          // at most this many bots on an errand at once
	bool Safety = true;         // water guard and water rescue (the lobby deck rule always applies)
	bool Rescue = true;         // a stuck bot, or one long outside the ring, is moved (never rung out)
	bool LaunchAim = true;      // the cannon throws each bot at a loot place inside the ring
	int MaxPerPlace = 3;        // most bots sent to one loot place (0 = no cap)
	bool Fight = true;          // hunt once ready, and keep a fight going (players and bots)
	int FightMoves = 2;         // ready to fight with this many special moves equipped
	int FightWhenFewLeft = 6;   // or when this few characters are left in the match
	int FightDrinks = 2;        // least drinks a bot may need (each rise of its modified max health, stamina or attack)
	int FightDrinksMax = 10;    // and the most; each bot takes a random number in this range
	int FightDrinkWaitSec = 240;// or, with the moves but not the drinks, hunt anyway this long after landing
	int ChaseLoseM = 150;       // a fight ends when the other is this far away for 8 s
	int ChaseRangeM = 0;        // farthest a ready bot chases a target (metres, 0 = no limit)
	int ChaserPenaltyM = 150;   // score distance a human gains for each bot already chasing them
	int CloseBotM = 50;         // a bot this close competes with the best-scoring human
	bool Probe = true;          // evidence lines for checking the bots against the goals (cheap)
	int ReportSec = 120;        // the periodic report (timing + probe lines) every this many seconds; was 30 (2026-12-14: ~25 lines a time)
	bool MeshCheck = false;     // TEST RIG: once the ring's mesh is built, log mesh columns at fixed points and ledge-top coverage
	int MeshMapX = 0, MeshMapY = 0;   // TEST RIG: mesh map centre (uu), with MeshMapM
	int MeshMapM = 0;           // TEST RIG: mesh map half-size in metres (0 = off)
	int DodgeChance = 20;       // percent: after a blocked or missed attack, roll away in a random direction
	int RunSpeed = 800;         // the floor for every bot, every state: the game's run speed
	bool Bouncers = true;       // use springboards: up to high places, across the water, after a target, for an elbow drop
	bool BounceUnstick = true;  // push a bot off a pad it keeps landing back on without moving
	bool BounceTest = false;    // TEST RIG ONLY: bounce errands as often as they can start (no chance gate, no cooldown)
	bool PadProbe = false;      // TEST RIG ONLY: every 20 s put an idle bot just above a tilted springboard and log the throw
	bool TestMatch = false;     // TEST RIG ONLY: the server's own pawn stands in for a player, so a match runs with nobody connected

	struct Key { const char* name; bool* b; int* i; int lo, hi; };
	static const Key kKeys[] = {
		{ "SweatyBots", &Enabled, nullptr, 0, 0 },
		{ "SweatyBotsNavJobs", nullptr, &NavJobs, 1, 64 },
		{ "SweatyBotsNavJobsBuild", nullptr, &NavJobsBuild, 1, 64 },
		{ "SweatyBotsRingNavMaxM", nullptr, &RingNavMaxM, 50, 1000 },
		{ "SweatyBotsNavGeom", &NavGeom, nullptr, 0, 0 },
		{ "SweatyBotsNavGeomBudgetUs", nullptr, &NavGeomBudgetUs, 100, 20000 },
		{ "SweatyBotsNavGeomInstanced", &NavGeomInstanced, nullptr, 0, 0 },
		{ "SweatyBotsNavLinks", &NavLinks, nullptr, 0, 0 },
		{ "SweatyBotsNavNoWater", &NavNoWater, nullptr, 0, 0 },
		{ "SweatyBotsOwnInvoker", &OwnInvoker, nullptr, 0, 0 },
		{ "SweatyBotsClimb", &Climb, nullptr, 0, 0 },
		{ "SweatyBotsClimbPatienceSec", nullptr, &ClimbPatienceSec, 0, 600 },
		{ "SweatyBotsClimbStopPath", &ClimbStopPath, nullptr, 0, 0 },
		{ "SweatyBotsClimbTrace", &ClimbTrace, nullptr, 0, 0 },
		{ "SweatyBotsErrands", &Errands, nullptr, 0, 0 },
		{ "SweatyBotsRotation", &Rotation, nullptr, 0, 0 },
		{ "SweatyBotsErrandMax", nullptr, &ErrandMax, 0, 40 },
		{ "SweatyBotsSafety", &Safety, nullptr, 0, 0 },
		{ "SweatyBotsRescue", &Rescue, nullptr, 0, 0 },
		{ "SweatyBotsLaunchAim", &LaunchAim, nullptr, 0, 0 },
		{ "SweatyBotsMaxPerPlace", nullptr, &MaxPerPlace, 0, 64 },
		{ "SweatyBotsFight", &Fight, nullptr, 0, 0 },
		{ "SweatyBotsFightMoves", nullptr, &FightMoves, 0, 4 },
		{ "SweatyBotsFightWhenFewLeft", nullptr, &FightWhenFewLeft, 0, 100 },
		{ "SweatyBotsFightDrinks", nullptr, &FightDrinks, 0, 20 },
		{ "SweatyBotsFightDrinksMax", nullptr, &FightDrinksMax, 0, 20 },
		{ "SweatyBotsFightDrinkWaitSec", nullptr, &FightDrinkWaitSec, 0, 3600 },
		{ "SweatyBotsChaseLoseM", nullptr, &ChaseLoseM, 10, 5000 },
		{ "SweatyBotsChaseRangeM", nullptr, &ChaseRangeM, 0, 5000 },
		{ "SweatyBotsChaserPenaltyM", nullptr, &ChaserPenaltyM, 0, 5000 },
		{ "SweatyBotsCloseBotM", nullptr, &CloseBotM, 0, 500 },
		{ "SweatyBotsTestMatch", &TestMatch, nullptr, 0, 0 },
		{ "SweatyBotsProbe", &Probe, nullptr, 0, 0 },
		{ "SweatyBotsReportSec", nullptr, &ReportSec, 10, 3600 },
		{ "SweatyBotsMeshCheck", &MeshCheck, nullptr, 0, 0 },
		{ "SweatyBotsMeshMapX", nullptr, &MeshMapX, -200000, 200000 },
		{ "SweatyBotsMeshMapY", nullptr, &MeshMapY, -200000, 200000 },
		{ "SweatyBotsMeshMapM", nullptr, &MeshMapM, 0, 500 },
		{ "SweatyBotsDodgeChance", nullptr, &DodgeChance, 0, 100 },
		{ "SweatyBotsRunSpeed", nullptr, &RunSpeed, 100, 2000 },
		{ "SweatyBotsBouncers", &Bouncers, nullptr, 0, 0 },
		{ "SweatyBotsBounceUnstick", &BounceUnstick, nullptr, 0, 0 },
		{ "SweatyBotsBounceTest", &BounceTest, nullptr, 0, 0 },
		{ "SweatyBotsPadProbe", &PadProbe, nullptr, 0, 0 },
	};

	static bool ParseBool(const char* v)
	{
		return _strnicmp(v, "true", 4) == 0 || _strnicmp(v, "on", 2) == 0 || v[0] == '1';
	}
}

bool ConfigLine(const char* line)
{
	if (!line) return false;
	while (*line == ' ' || *line == '\t') line++;
	const char* eq = strchr(line, '=');
	if (!eq) return false;
	size_t klen = (size_t)(eq - line);
	while (klen && (line[klen - 1] == ' ' || line[klen - 1] == '\t')) klen--;
	const char* v = eq + 1;
	while (*v == ' ' || *v == '\t') v++;
	for (const Cfg::Key& k : Cfg::kKeys)
	{
		if (strlen(k.name) != klen || _strnicmp(line, k.name, klen) != 0) continue;
		if (k.b) *k.b = Cfg::ParseBool(v);
		if (k.i)
		{
			char* end = nullptr;
			const long n = strtol(v, &end, 10);
			if (end != v && n >= k.lo && n <= k.hi) *k.i = (int)n;
		}
		return true;
	}
	return false;
}

bool Enabled() { return Cfg::Enabled; }
// TestMatch is the rig's "nobody is connected, let the host pawn stand in" flag. It is
// independent of Enabled so a test match can run with the plain kit bots.
bool TestMatch() { return Cfg::TestMatch; }

// ---------------------------------------------------------------------------------------------
// Log and the report line.
// ---------------------------------------------------------------------------------------------
static void Logf(const char* fmt, ...)
{
	char buf[600];
	int n = _snprintf_s(buf, sizeof(buf), _TRUNCATE, "[SWEATYBOTS] ");
	va_list ap;
	va_start(ap, fmt);
	_vsnprintf_s(buf + n, sizeof(buf) - n, _TRUNCATE, fmt, ap);
	va_end(ap);
	Host::Log(buf);
}

static double NowMs()
{
	static LARGE_INTEGER f = {};
	if (!f.QuadPart) QueryPerformanceFrequency(&f);
	LARGE_INTEGER c; QueryPerformanceCounter(&c);
	return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

// One random stream for the module, seeded once from the clock and the module's own address.
// rand() was never seeded, so a restart replayed the same choices in the same order. Every draw
// shifts the stream for the next user.
static uint32_t g_Rand = 0;
static uint32_t Rand32()
{
	if (!g_Rand)
	{
		g_Rand = (uint32_t)GetTickCount64() ^ (uint32_t)(uintptr_t)&g_Rand;
		if (!g_Rand) g_Rand = 0x9E3779B9u;
	}
	g_Rand ^= g_Rand << 13;
	g_Rand ^= g_Rand >> 17;
	g_Rand ^= g_Rand << 5;
	return g_Rand;
}

static void ReportLines();

namespace Report
{
	static double s_TickMsSum = 0, s_TickMsMax = 0;
	// The slowest single step in the window, by name, so a long frame says where it came from.
	static const char* s_SlowName = "";
	static double s_SlowMs = 0;
	static void Step(const char* name, double ms) { if (ms > s_SlowMs) { s_SlowMs = ms; s_SlowName = name; } }
	static int s_Ticks = 0;
	static ULONGLONG s_Next = 0;

	static void Frame(double ms)
	{
		s_TickMsSum += ms; s_Ticks++;
		if (ms > s_TickMsMax) s_TickMsMax = ms;
	}

	static void Maybe(ULONGLONG now)
	{
		const ULONGLONG every = (ULONGLONG)Cfg::ReportSec * 1000;
		if (!s_Next) { s_Next = now + every; return; }
		if (now < s_Next) return;
		s_Next = now + every;
		Logf("%d s: our time %.3f ms a frame on average, %.2f ms at most (%d frames); slowest step %s %.2f ms",
			Cfg::ReportSec, s_Ticks ? s_TickMsSum / s_Ticks : 0.0, s_TickMsMax, s_Ticks, s_SlowName[0] ? s_SlowName : "-", s_SlowMs);
		s_SlowMs = 0; s_SlowName = "";
		ReportLines();
		s_TickMsSum = s_TickMsMax = 0; s_Ticks = 0;
	}
}

// ---------------------------------------------------------------------------------------------
// Mem: the SEH leaves. A fault in the game's code during one of our calls costs that one call,
// never the pass. No C++ objects in here (MSVC forbids __try next to object unwinding).
// ---------------------------------------------------------------------------------------------
namespace Mem
{
	static int g_FlagsOff = 0;   // UFunction::FunctionFlags, verified at runtime (0 = unknown)
	static int g_FuncOff = 0;    // UFunction::Func, verified at runtime (0 = unknown)

	// A function only on an object of its own class (or a subclass): a wrong pairing would run
	// native code with the wrong object under it.
	static bool Call(UObject* obj, UFunction* fn, void* parms)
	{
		if (!obj || !fn) return false;
		__try
		{
			const UStruct* c = obj->Class;
			while (c && c != (const UStruct*)fn->Outer) c = c->SuperField;
			if (!c) return false;
			obj->ProcessEvent(fn, parms); return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	// A server RPC run here rather than sent: FUNC_Net is cleared for the call and put back.
	static bool CallLocal(UObject* obj, UFunction* fn, void* parms)
	{
		if (!obj || !fn || !g_FlagsOff) return false;
		uint32_t* flags = (uint32_t*)((char*)fn + g_FlagsOff);
		uint32_t old = 0;
		__try
		{
			old = *flags;
			*flags = old & ~0x40u;   // FUNC_Net
			obj->ProcessEvent(fn, parms);
			*flags = old;
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			if (old) *flags = old;
			return false;
		}
	}

	static bool Read(const void* src, void* dst, size_t n)
	{
		__try { memcpy(dst, src, n); return true; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	static bool Write(void* dst, const void* src, size_t n)
	{
		__try { memcpy(dst, src, n); return true; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	// A plain (non-bitfield) value at base + off, or a bool given as byte offset + mask.
	template<class T> static bool Get(const void* base, int off, T* out)
	{
		return base && off > 0 && Read((const char*)base + off, out, sizeof(T));
	}
	static bool GetBit(const void* base, int off, uint8_t mask, bool* out)
	{
		uint8_t b = 0;
		if (!Get(base, off, &b)) return false;
		*out = (b & mask) != 0;
		return true;
	}
	static bool SetBit(void* base, int off, uint8_t mask, bool on)
	{
		uint8_t b = 0;
		if (!Get(base, off, &b)) return false;
		b = on ? (uint8_t)(b | mask) : (uint8_t)(b & ~mask);
		return Write((char*)base + off, &b, 1);
	}
}

// Is this object still the one the global object table holds at its index, and not on its way
// out? O(1), no scan.
static bool IsLive(const UObject* o)
{
	if (!o) return false;
	FUObjectItem* item = UObject::GetGlobalObjects().GetItemByIndex(o->InternalIndex);
	if (!item || item->Object != o || item->IsPendingKill() || item->IsUnreachable()) return false;
	return true;
}
static bool IsLiveActor(const AActor* a)
{
	return IsLive(a) && !a->bActorIsBeingDestroyed;
}

// An FName against a literal, with no allocation: the name pool entry is compared in place.
static bool NameIs(const FName& n, const char* s, size_t len)
{
	if (n.Number != 0 || !FName::GNames) return false;
	FNameEntry* e = FName::GNames->GetById(n.ComparisonIndex);
	if (!e || e->Header.bIsWide || (size_t)e->Header.Len != len) return false;
	return memcmp(e->AnsiName, s, len) == 0;
}
static bool NameIs(const FName& n, const char* s) { return NameIs(n, s, strlen(s)); }

// ---------------------------------------------------------------------------------------------
// Res: every class, function and field the module uses, found by our own walk of the object
// table. The walk is sliced to a time budget per frame and compares names in the name pool,
// so it allocates nothing and can never become a long frame. Functions come from their class's
// own Children chain, fields from its ChildProperties chain (with the SDK's offset as the
// fallback and a log line when the two disagree).
// ---------------------------------------------------------------------------------------------
namespace Match { static int Flow(); }

namespace Res
{
	enum C : int
	{
		cSheikAICharacterController, cSheikAIController, cSheikAIDeadController, cBotControllerBP,
		cSheikCharacter, cIGCharacter, cIGCharMove, cCharMove, cMoveComp, cNavMoveComp, cPawn, cActor,
		cController, cAIController, cPlayerController, cBlackboard, cNavSystem, cNavBounds,
		cNavInvokerActor, cAIManager, cStaticInteractable, cBTDTargetClimbing, cSheikGameInstance,
		cSheikSavedSettings, cBrain, cCharacter, cNavPath, cSpring, cSpringMesh, cSceneComponent, cLedgeBox,
		cStaticMeshComp, cNavCollision, cGameplayStatics, cPrimitive, cKismetSystem, cInstancedMesh, cNavLinkProxy, cNavAreaFall, cBttMoveItem, cNavModifier, cNavAreaNull, cRecastNavMesh,
		cWaterKill, cWaterCollision, ClassCount
	};
	static const char* const kClass[ClassCount] = {
		"SheikAICharacterController", "SheikAIController", "SheikAIDeadController", "SheikCharacterAIController_BP_C",
		"SheikCharacter", "IGCharacter", "IGCharacterMovementComponent", "CharacterMovementComponent",
		"MovementComponent", "NavMovementComponent", "Pawn", "Actor",
		"Controller", "AIController", "PlayerController", "BlackboardComponent", "NavigationSystemV1", "NavMeshBoundsVolume",
		"SheikNavInvokerActorBase", "SheikAIManager", "IGStaticInteractableActor", "BTD_TargetActorClimbing_C", "SheikGameInstance",
		"SheikSavedSettings", "BrainComponent", "Character", "NavigationPath", "SheikSpringboardComponent",
		"SheikSpringboardStaticMeshComp", "SceneComponent", "IGLedgeUpBoxComponent",
		"StaticMeshComponent", "NavCollision", "GameplayStatics", "PrimitiveComponent", "KismetSystemLibrary", "InstancedStaticMeshComponent", "NavLinkProxy", "SheikAINavArea_Fall", "BTT_MoveToTargetItem_C", "NavModifierComponent", "NavArea_Null", "RecastNavMesh",
		"BP_WaterKillPlane_C", "SheikWaterCollisionComponent",
	};
	static UClass* g_Class[ClassCount];

	enum F : int
	{
		fPressInputEvent, fTryClaimCharacter, fToggleFallDamage, fEnableClimbChecks, fServerSetAutoClimb,
		fCheckClimbable, fCanProcessClimbInput, fAddMovementInput, fTeleportTo, fSetActorLocation,
		fStopMovement, fGetMoveStatus, fBBSetObject, fBBGetObject, fBBSetBool, fNavRegisterInvoker,
		fNavUnregisterInvoker, fNavSetJobs, fNavBoundsUpdated, fNavProject, fInvokerShape, fInvokerRadius,
		fInvokerRegister, fRequestLaunchTarget, fMoveToLocation, fStopLogic, fRestartLogic, fModStat, fJump, fFindPath, fPathIsPartial, fPathLength,
		fClaimInteractable, fStartInteraction, fReleaseInteractable, fAttackResult, fAttackResultBP, fInputDirection, fCompLocation, fCompRotation, fPressBlock, fReleaseBlock,
		fSpawnObject, fIsNavBuilding, fBBGetBool, fGetCollisionEnabled, fSetCollisionEnabled, fCompBounds, fBBGetVector, fReportTrapped, fSetTrapped, fDeferredSpawn, fFinishSpawn, fInPostShrinkRing, fMoveMontage, fCurMontage, fRootMotion, fCurAccel, fAddComponentByClass, fFinishAddComponent, fNavRaycast,
		fGetPassiveEnded, FnCount
	};
	struct FnReq { C cls; const char* name; };
	static const FnReq kFn[FnCount] = {
		{ cSheikAICharacterController, "PressInputEvent" },
		{ cSheikAICharacterController, "TryClaimCharacter" },
		{ cSheikAICharacterController, "ToggleFallDamageEnabled" },
		{ cSheikAIController, "EnableClimbSurfaceChecks" },
		{ cSheikCharacter, "ServerSetAutoClimb" },
		{ cIGCharacter, "CheckForClimbableSurface" },
		{ cIGCharMove, "CanProcessClimbingInput" },
		{ cPawn, "AddMovementInput" },
		{ cActor, "K2_TeleportTo" },
		{ cActor, "K2_SetActorLocation" },
		{ cController, "StopMovement" },
		{ cAIController, "GetMoveStatus" },
		{ cBlackboard, "SetValueAsObject" },
		{ cBlackboard, "GetValueAsObject" },
		{ cBlackboard, "SetValueAsBool" },
		{ cNavSystem, "RegisterNavigationInvoker" },
		{ cNavSystem, "UnregisterNavigationInvoker" },
		{ cNavSystem, "SetMaxSimultaneousTileGenerationJobsCount" },
		{ cNavSystem, "OnNavigationBoundsUpdated" },
		{ cNavSystem, "K2_ProjectPointToNavigation" },
		{ cNavInvokerActor, "UpdateGenerationShape" },
		{ cNavInvokerActor, "UpdateGenerationRadius" },
		{ cNavInvokerActor, "RegisterInvoker" },
		{ cAIManager, "RequestLaunchTarget" },
		{ cAIController, "MoveToLocation" },
		{ cBrain, "StopLogic" },
		{ cBrain, "RestartLogic" },
		{ cIGCharacter, "GetModifiedStatValue" },
		{ cCharacter, "Jump" },
		{ cNavSystem, "FindPathToLocationSynchronously" },
		{ cNavPath, "IsPartial" },
		{ cNavPath, "GetPathLength" },
		{ cSheikAICharacterController, "TryClaimInteractable" },
		{ cSheikAICharacterController, "StartObjectInteraction" },
		{ cSheikAICharacterController, "ReleaseInteractable" },
		{ cSheikAICharacterController, "BPOnAttackResultDetermined" },
		{ cBotControllerBP, "BPOnAttackResultDetermined" },   // the blueprint's override, which is what the event calls
		{ cSheikAICharacterController, "RecordInputDirectionWorld" },
		{ cSceneComponent, "K2_GetComponentLocation" },
		{ cSceneComponent, "K2_GetComponentRotation" },
		{ cSheikAICharacterController, "PressBlock" },
		{ cSheikAICharacterController, "ReleaseBlock" },
		{ cGameplayStatics, "SpawnObject" },
		{ cNavSystem, "IsNavigationBeingBuilt" },
		{ cBlackboard, "GetValueAsBool" },
		{ cPrimitive, "GetCollisionEnabled" },
		{ cPrimitive, "SetCollisionEnabled" },
		{ cKismetSystem, "GetComponentBounds" },
		{ cBlackboard, "GetValueAsVector" },
		{ cAIManager, "ReportTrapped" },
		{ cBotControllerBP, "SetTrapped" },
		{ cGameplayStatics, "BeginDeferredActorSpawnFromClass" },
		{ cGameplayStatics, "FinishSpawningActor" },
		{ cAIManager, "IsActorInPostShrinkRing" },
		{ cIGCharacter, "GetCurrentMoveMontage" },
		{ cCharacter, "GetCurrentMontage" },
		{ cCharacter, "IsPlayingRootMotion" },
		{ cCharMove, "GetCurrentAcceleration" },
		{ cActor, "AddComponentByClass" },
		{ cActor, "FinishAddComponent" },
		{ cNavSystem, "NavigationRaycast" },
		{ cBotControllerBP, "GetInitialPassivePhaseEnded" },
	};
	static UFunction* g_Fn[FnCount];

	enum P : int
	{
		pMovementMode, pCustomMovementMode, pVelocity, pMaxWalkSpeed, pClimbNormal, pClimbMaxSpeed, pUseAccelForPaths,
		pNumSpecialMoves, pTargetActorKey, pIsCombatTargetKey, pTargetItemKey, pTrappedClimbing, pSavedSettings, pAutoClimbInAir,
		pClimbingEscapesCombat, pTrappedKey, pTargetLocationKey, PropCount
	};
	struct PropReq { C cls; const char* name; int sdkOff; uint8_t sdkMask; };
	static const PropReq kProp[PropCount] = {
		{ cCharMove, "MovementMode", 0x168, 0 },
		{ cCharMove, "CustomMovementMode", 0x169, 0 },
		{ cMoveComp, "Velocity", 0xC4, 0 },
		{ cCharMove, "MaxWalkSpeed", 0, 0 },
		{ cIGCharMove, "ClimbSurfaceNormal", 0x19EC, 0 },
		{ cIGCharMove, "ClimbingMaxSpeed", 0x1088, 0 },
		{ cNavMoveComp, "bUseAccelerationForPaths", 0x124, 0x02 },
		{ cBotControllerBP, "NumSpecialMovesEquipped", 0x8D4, 0 },
		{ cBotControllerBP, "TargetActorName", 0x578, 0 },
		{ cBotControllerBP, "IsCombatTargetName", 0x558, 0 },
		{ cBotControllerBP, "TargetItemName", 0x580, 0 },
		{ cBotControllerBP, "TrappedMinDuration_Climbing", 0x87C, 0 },
		{ cSheikGameInstance, "SheikSavedSettings", 0xC60, 0 },
		{ cSheikSavedSettings, "bPerformAutoClimbInAir", 0x1DA, 0xFF },
		{ cBTDTargetClimbing, "ClimbingEscapesCombat", 0xF0, 0xFF },
		{ cBotControllerBP, "TrappedName", 0x5A0, 0 },
		{ cBotControllerBP, "TargetLocationName", 0x588, 0 },
	};
	struct Prop { int off; uint8_t mask; };   // mask: a bool's bit (0xFF for a whole-byte bool), 0 otherwise
	static Prop g_Prop[PropCount];

	static bool g_Ready = false;         // classes, functions and fields resolved
	static int g_ClassLaps = 0;
	static int32_t g_Cursor = 0;
	static UClass* g_MetaClass = nullptr;
	static UClass* g_MetaBP = nullptr;
	static ULONGLONG g_NextLap = 0;
	static double g_LapMs = 0;
	static int g_LapFrames = 0;

	static UClass* Cls(C c) { return g_Class[c]; }
	static UFunction* Fn(F f) { return g_Fn[f]; }
	static int Off(P p) { return g_Prop[p].off; }
	static uint8_t Mask(P p) { return g_Prop[p].mask; }

	static bool IsA(const UObject* o, C c)
	{
		const UClass* want = g_Class[c];
		if (!o || !want) return false;
		for (const UStruct* s = o->Class; s; s = s->SuperField)
			if (s == want) return true;
		return false;
	}

	static size_t g_ImageSize = 0;
	static bool InGameImage(uintptr_t p)
	{
		if (!g_ImageSize && GameBase)
		{
			const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)GameBase;
			const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)(GameBase + dos->e_lfanew);
			g_ImageSize = nt->OptionalHeader.SizeOfImage;
		}
		return GameBase && p >= GameBase && p < GameBase + g_ImageSize;
	}

	static bool g_NavCdoDone = false;
	static void SetNavCdoBits(UObject* o)
	{
		if (g_NavCdoDone || !o || !(o->Flags & 0x10)) return;   // RF_ClassDefaultObject
		Mem::SetBit(o, 0x68, 0x01, true);   // bAutoCreateNavigationData
		Mem::SetBit(o, 0x68, 0x02, true);   // bSpawnNavDataInNavBoundsLevel
		Mem::SetBit(o, 0x68, 0x08, false);  // bShouldDiscardSubLevelNavData
		Mem::SetBit(o, 0x69, 0x02, true);   // invokers only
		g_NavCdoDone = true;
		Logf("navigation: nav system CDO set to create nav data in nav bounds levels");
	}

	// One slot of the class lap.
	static void ClassSlot(UObject* o)
	{
		UClass* c = o->Class;
		if (!c) return;
		// The navigation system's class default may be seen in the first lap,
		// before the continuity travel creates the next world's system.
		if (!g_NavCdoDone && g_Class[cNavSystem] && c == (UClass*)g_Class[cNavSystem])
			SetNavCdoBits(o);
		if (c != g_MetaClass && (!g_MetaBP || c != g_MetaBP))
		{
			if (g_MetaBP || c->Class != g_MetaClass || !NameIs(c->Name, "BlueprintGeneratedClass")) return;
			g_MetaBP = c;
		}
		const FNameEntry* e = FName::GNames ? FName::GNames->GetById(o->Name.ComparisonIndex) : nullptr;
		if (!e || e->Header.bIsWide || o->Name.Number != 0) return;
		const size_t len = e->Header.Len;
		for (int i = 0; i < ClassCount; i++)
			if (!g_Class[i] && strlen(kClass[i]) == len && memcmp(e->AnsiName, kClass[i], len) == 0)
			{
				g_Class[i] = (UClass*)o;
				return;
			}
	}

	static UFunction* FindFunction(UClass* cls, const char* name)
	{
		for (UField* f = cls ? cls->Children : nullptr; f; f = f->Next)
			if (NameIs(f->Name, name)) return (UFunction*)f;
		return nullptr;
	}

	// The engine's FField / FProperty layout (UE 4.26): Next +0x20, NamePrivate +0x28,
	// Offset_Internal +0x4C; FBoolProperty adds ByteOffset +0x79 and FieldMask +0x7B.
	static bool FindProperty(UClass* cls, const char* name, int* off, uint8_t* mask, bool isBool)
	{
		const char* f = cls ? *(const char* const*)((const char*)cls + 0x50) : nullptr;   // UStruct::ChildProperties
		for (int guard = 0; f && guard < 4096; guard++)
		{
			FName n;
			if (!Mem::Get(f, 0x28, &n)) return false;
			if (NameIs(n, name))
			{
				int32_t o = 0;
				if (!Mem::Get(f, 0x4C, &o)) return false;
				*off = o;
				if (isBool)
				{
					uint8_t byteOff = 0, fieldMask = 0;
					if (!Mem::Get(f, 0x79, &byteOff) || !Mem::Get(f, 0x7B, &fieldMask)) return false;
					*off = o + byteOff;
					*mask = fieldMask;
				}
				return true;
			}
			const char* next = nullptr;
			if (!Mem::Get(f, 0x20, &next)) return false;
			f = next;
		}
		return false;
	}

	static void ResolveMembers()
	{
		int fns = 0, props = 0, fromSdk = 0;
		for (int i = 0; i < FnCount; i++)
			if ((g_Fn[i] = FindFunction(g_Class[kFn[i].cls], kFn[i].name))) fns++;
			else Logf("resolver: function %s.%s not found", kClass[kFn[i].cls], kFn[i].name);

		// The reader is trusted only if it agrees with the SDK on a field the SDK is known to have
		// right; otherwise every field keeps its SDK offset.
		int vOff = 0; uint8_t vMask = 0;
		const bool readerOk = FindProperty(g_Class[cMoveComp], "Velocity", &vOff, &vMask, false) && vOff == 0xC4;
		for (int i = 0; i < PropCount; i++)
		{
			const PropReq& r = kProp[i];
			int off = 0; uint8_t mask = 0;
			const bool isBool = r.sdkMask != 0;
			if (readerOk && FindProperty(g_Class[r.cls], r.name, &off, &mask, isBool))
			{
				if (off != r.sdkOff || mask != r.sdkMask)
					Logf("resolver: %s.%s is at 0x%X mask 0x%02X at runtime, the SDK says 0x%X mask 0x%02X - using the runtime value",
						kClass[r.cls], r.name, off, mask, r.sdkOff, r.sdkMask);
				g_Prop[i] = { off, mask };
				props++;
			}
			else
			{
				g_Prop[i] = { r.sdkOff, r.sdkMask };
				fromSdk++;
			}
		}

		// UFunction::FunctionFlags and ::Func sit 0x10 later than the SDK's dump says. Pick the
		// offsets that make two known functions look right rather than trusting either number.
		UFunction* native = g_Fn[fRequestLaunchTarget];
		UFunction* rpc = g_Fn[fServerSetAutoClimb];
		if (native && rpc)
		{
			for (int off : { 0xB0, 0xA0 })
			{
				uint32_t a = 0, b = 0;
				if (Mem::Get(native, off, &a) && Mem::Get(rpc, off, &b) &&
					(a & 0x400) && !(a & 0x40) && (b & 0x40) && (b & 0x200000))   // FUNC_Native; FUNC_Net + FUNC_NetServer
				{
					Mem::g_FlagsOff = off;
					break;
				}
			}
			for (int off : { 0xD8, 0xC8 })
			{
				uintptr_t p = 0;
				if (Mem::Get(native, off, &p) && InGameImage(p)) { Mem::g_FuncOff = off; break; }
			}
		}
		Logf("resolver: %d of %d classes, %d of %d functions, %d of %d fields read from the game (%d from the SDK, reader %s); "
			"UFunction flags at 0x%X, native entry at 0x%X; lap took %.1f ms over %d frames",
			ClassCount - [] { int m = 0; for (UClass* c : g_Class) m += c == nullptr; return m; }(), ClassCount,
			fns, FnCount, props, PropCount, fromSdk, readerOk ? "agrees with the SDK" : "NOT trusted",
			Mem::g_FlagsOff, Mem::g_FuncOff, g_LapMs, g_LapFrames);
	}

	// Called once a frame until everything is resolved. Spends at most budgetMs.
	static void Step(ULONGLONG now, double budgetMs)
	{
		// Set the navigation defaults before the continuity travel creates the
		// next world's navigation system. The class lap can finish later.
		if (!g_NavCdoDone)
		{
			UClass* navCls = UObject::FindObject<UClass>("Class NavigationSystem.NavigationSystemV1");
			if (navCls)
			{
				std::vector<UObject*> navs;
				UObject::FindObjectsOfClass(navCls, navs);
				for (UObject* o : navs)
				{
					SetNavCdoBits(o);
					if (g_NavCdoDone) break;
				}
			}
		}
		if (g_Ready || now < g_NextLap) return;
		TUObjectArray& objs = UObject::GetGlobalObjects();
		if (!g_MetaClass)
		{
			// Any object's class's class is UClass itself.
			for (int32_t i = 0; i < objs.Count() && !g_MetaClass; i++)
				if (UObject* o = objs.GetByIndex(i))
					if (o->Class && o->Class->Class && NameIs(o->Class->Class->Name, "Class"))
						g_MetaClass = o->Class->Class;
			if (!g_MetaClass) return;
		}
		const double t0 = NowMs();
		const int32_t count = objs.Count();
		while (g_Cursor < count)
		{
			const int32_t end = (std::min)(count, g_Cursor + 256);
			for (; g_Cursor < end; g_Cursor++)
				if (UObject* o = objs.GetByIndex(g_Cursor)) ClassSlot(o);
			if (NowMs() - t0 >= budgetMs) break;
		}
		g_LapMs += NowMs() - t0;
		g_LapFrames++;
		if (g_Cursor < count) return;

		// Lap done.
		g_ClassLaps++;
		int missing = 0;
		for (int i = 0; i < ClassCount; i++)
			if (!g_Class[i]) { missing++; Logf("resolver: class %s not found (lap %d)", kClass[i], g_ClassLaps); }
		if (missing && g_ClassLaps < 3)
		{
			// A blueprint class can load later than the map; look again in 20 s.
			g_Cursor = 0; g_NextLap = now + 20000; g_LapMs = 0; g_LapFrames = 0;
			return;
		}
		ResolveMembers();
		// The continuity travel creates a fresh navigation system for the next
		// world. Put the nav data creation flags on the class default now, so the
		// new system creates and registers a Recast in its navigation bounds
		// level the way a normal map start has one.
		{
			UClass* rc = Cls(cRecastNavMesh);
			if (rc)
			{
				std::vector<UObject*> rcs;
				UObject::FindObjectsOfClass(rc, rcs);
				for (UObject* o : rcs)
				{
					if (!o || !(o->Flags & 0x10)) continue;   // RF_ClassDefaultObject
					Mem::SetBit(o, 0x2A8, 0x04, false);   // bAutoDestroyWhenNoNavigation
					Mem::SetBit(o, 0x2A8, 0x08, true);    // bCanBeMainNavData
					Logf("navigation: Recast class defaults allow a main nav data spawn");
					break;
				}
			}
		}
		if (!g_NavCdoDone)
		{
			UClass* navCls = Cls(cNavSystem);
			if (navCls)
			{
				std::vector<UObject*> navs;
				UObject::FindObjectsOfClass(navCls, navs);
				for (UObject* o : navs)
				{
					SetNavCdoBits(o);
					if (g_NavCdoDone) break;
				}
			}
		}
		g_Ready = true;
	}

	// The per-world lap: the instances the module needs from the loaded map. Same budget rule.
	struct PropRec { FVector loc; UClass* cls; AActor* actor; };
	static std::vector<PropRec> g_Props;          // placed interactable props (loot), not attached to anything
	static std::vector<UObject*> g_Volumes;       // navigation bounds volumes
	static std::vector<UObject*> g_Decorators;    // BTD_TargetActorClimbing nodes (and the class default)
	static std::vector<UObject*> g_Springs;       // springboard components (both kinds)
	static std::vector<UObject*> g_LedgeBoxes;    // ledge-up boxes: the authored tops of ledges a character can mantle onto
	static std::vector<UObject*> g_MeshComps;     // static mesh components in the world (buildings, roads, rocks, props)
	static std::vector<UObject*> g_KillPlanes;    // BP_WaterKillPlane actors: where the water kills
	static UObject* g_StaticsCdo = nullptr;       // GameplayStatics' class default (its static functions are called on it)
	static UWorld* g_InstWorld = nullptr;
	static bool g_InstDone = false;
	static int32_t g_InstCursor = 0;
	static std::unordered_map<UClass*, uint8_t> g_Kind;   // class -> what it is to us (memo, IsA once per class)
	enum : uint8_t { kKindNone = 0, kKindProp = 1, kKindVolume = 2, kKindDecorator = 4, kKindSpring = 8, kKindLedge = 16, kKindMesh = 32, kKindStatics = 64, kKindKill = 128 };

	static uint8_t KindOf(UClass* c)
	{
		auto it = g_Kind.find(c);
		if (it != g_Kind.end()) return it->second;
		uint8_t k = kKindNone;
		for (const UStruct* s = c; s; s = s->SuperField)
		{
			if (s == g_Class[cStaticInteractable]) { k = kKindProp; break; }
			if (s == g_Class[cNavBounds]) { k = kKindVolume; break; }
			if (s == g_Class[cBTDTargetClimbing]) { k = kKindDecorator; break; }
			if (s == g_Class[cSpring] || s == g_Class[cSpringMesh]) { k = kKindSpring; break; }
			if (s == g_Class[cLedgeBox]) { k = kKindLedge; break; }
			if (s == g_Class[cStaticMeshComp]) { k = kKindMesh; break; }
			if (s == g_Class[cWaterKill]) { k = kKindKill; break; }
			if (s == g_Class[cGameplayStatics]) { k = kKindStatics; break; }
		}
		g_Kind.emplace(c, k);
		return k;
	}

	static void InstanceSlot(UObject* o)
	{
		UClass* c = o->Class;
		if (!c) return;
		const uint8_t k = KindOf(c);
		if (k == kKindNone) return;
		const bool cdo = (o->Flags & 0x10) != 0;   // RF_ClassDefaultObject
		if (k == kKindDecorator) { g_Decorators.push_back(o); return; }
		if (k == kKindSpring)
		{
			if (!cdo && IsLive(o))
			{
				g_Springs.push_back(o);
				if (IsA(o, cStaticMeshComp)) g_MeshComps.push_back(o);   // a car springboard is a car to walk round or on
			}
			return;
		}
		if (k == kKindLedge) { if (!cdo && IsLive(o)) g_LedgeBoxes.push_back(o); return; }
		if (k == kKindKill) { if (!cdo && IsLiveActor((AActor*)o)) g_KillPlanes.push_back(o); return; }
		if (k == kKindMesh) { if (!cdo && IsLive(o)) g_MeshComps.push_back(o); return; }
		if (k == kKindStatics) { if (cdo) g_StaticsCdo = o; return; }
		if (cdo || !IsLiveActor((AActor*)o)) return;
		if (k == kKindVolume) { g_Volumes.push_back(o); return; }
		const USceneComponent* root = ((AActor*)o)->RootComponent;
		if (!root || root->AttachParent) return;   // attached props move with what holds them
		g_Props.push_back({ root->RelativeLocation, c, (AActor*)o });
	}

	static void InstanceStep(UWorld* world, double budgetMs)
	{
		if (!g_Ready) return;
		if (world != g_InstWorld)
		{
			g_InstWorld = world;
			g_InstDone = false; g_InstCursor = 0;
			g_Props.clear(); g_Volumes.clear(); g_Decorators.clear(); g_Springs.clear(); g_LedgeBoxes.clear(); g_MeshComps.clear(); g_StaticsCdo = nullptr; g_Kind.clear();
		}
		// Wait for the map: the kit holds the flow at WaitingForPlayers until its sub-levels are in.
		if (g_InstDone || Match::Flow() < (int)EGameFlowState::EGFS_WaitingForPlayers) return;
		TUObjectArray& objs = UObject::GetGlobalObjects();
		const double t0 = NowMs();
		const int32_t count = objs.Count();
		while (g_InstCursor < count)
		{
			const int32_t end = (std::min)(count, g_InstCursor + 256);
			for (; g_InstCursor < end; g_InstCursor++)
				if (UObject* o = objs.GetByIndex(g_InstCursor)) InstanceSlot(o);
			if (NowMs() - t0 >= budgetMs) break;
		}
		if (g_InstCursor < count) return;
		g_InstDone = true;
		g_Kind.clear();
		Logf("map: %d loot props, %d navigation bounds volume(s), %d climbing-target decorator node(s), %d springboard(s), %d ledge-up box(es), %d static mesh component(s)",
			(int)g_Props.size(), (int)g_Volumes.size(), (int)g_Decorators.size(), (int)g_Springs.size(), (int)g_LedgeBoxes.size(), (int)g_MeshComps.size());
	}
}

// ---------------------------------------------------------------------------------------------
// Match: flow state, the ring, and the map's numbers every rule shares.
// ---------------------------------------------------------------------------------------------
namespace Match
{
	// Measured on this map (BOTS-REBUILD-BRIEF.md section 2).
	// The sea's surface is Z -1200 and its kill planes are at -1400. Ground on the island runs down
	// to about Z 0 and beaches lower still, so land is ground clearly above the surface (2 m: a bot
	// walking at Z -1016 in the river's shallows died); a trace over the sea passes through the
	// water and ends on the sea floor, below it.
	static const float kLandMinZ = -1000.0f;    // a ground hit below this is the sea floor or the shallows
	static const float kBotWaterZ = -1000.0f;   // a bot below this, not on its feet, is going into the sea

	static int Flow()
	{
		if (!IsLive(SheikGameMode)) return -1;
		return (int)SheikGameMode->GameFlowState;
	}

	// The match proper: after the launch has started. Before this, every bot belongs on the barge.
	static bool Live()
	{
		const int f = Flow();
		return f == (int)EGameFlowState::EGFS_MatchInProgress || f == (int)EGameFlowState::EGFS_WaitingToEnd;
	}

	// The ring a bot should be inside now: the one the storm is closing to, else the kit's choice.
	static bool Ring(FVector* centre, float* radius)
	{
		if (IsLive(SheikGameState))
		{
			const FSheikRingState& t = SheikGameState->TargetRingState;
			if (t.RingRadius > 1.0f && (fabsf(t.RingCenter.X) > 1.0f || fabsf(t.RingCenter.Y) > 1.0f))
			{
				*centre = t.RingCenter; *radius = t.RingRadius;
				return true;
			}
		}
		float x, y, z, r;
		if (!Host::RingChoice(&x, &y, &z, &r) || r <= 1.0f) return false;
		*centre = FVector(x, y, z); *radius = r;
		return true;
	}

	// The ring that is safe now, as the game reports it in LastRingState. Used only to check the
	// game's per-character flag against the geometry: the flag is the truth for every decision.
	static bool CurrentRing(FVector* centre, float* radius)
	{
		if (IsLive(SheikGameState))
		{
			const FSheikRingState& l = SheikGameState->LastRingState;
			if (l.RingRadius > 1.0f && (fabsf(l.RingCenter.X) > 1.0f || fabsf(l.RingCenter.Y) > 1.0f))
			{
				*centre = l.RingCenter; *radius = l.RingRadius;
				return true;
			}
		}
		return false;
	}

	// The first ring, which the kit chooses at the first join (so it is known during the countdown).
	static bool FirstRing(FVector* centre, float* radius)
	{
		float x, y, z, r;
		if (!Host::RingChoice(&x, &y, &z, &r) || r <= 1.0f) return false;
		*centre = FVector(x, y, z); *radius = r;
		return true;
	}

	static float Dist2D(const FVector& a, const FVector& b)
	{
		const float dx = a.X - b.X, dy = a.Y - b.Y;
		return sqrtf(dx * dx + dy * dy);
	}
	static float Dist3D(const FVector& a, const FVector& b)
	{
		const float dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
		return sqrtf(dx * dx + dy * dy + dz * dz);
	}
}

// The deck point: before the launch it is the only place a bot may be put back to.
static FVector g_Deck;
static bool g_HasDeck = false;

// ---------------------------------------------------------------------------------------------
// Bots: the per-bot record and its one state.
//
// Every frame each bot is observed (a handful of field reads) and given exactly one state.
// Only the rule that owns that state may add movement input or press a button. Slower duties
// (traces, goals, rescues) run on a visit, about four times a second per bot.
// ---------------------------------------------------------------------------------------------
enum class State : uint8_t { None, Lobby, Flight, Free, Falling, Climbing, Mantling, Grabbing, Retreat, Errand, Count };
static const char* const kStateName[(int)State::Count] = {
	"none", "lobby", "flight", "free", "falling", "climbing", "mantling", "grabbing", "retreat", "errand" };

// EMovementMode, and the game's custom sub-modes.
enum : uint8_t { kModeWalking = 1, kModeNavWalking = 2, kModeFalling = 3, kModeSwimming = 4, kModeCustom = 6 };
enum : uint8_t { kCustomClimbing = 4, kCustomCannonFlight = 10, kCustomCannonHold = 11 };

#define SB_MARK(b, what) do { (b).lastAct = (what); (b).lastActAt = GetTickCount64(); } while (0)
struct Bot
{
	AActor* pawn = nullptr;
	AController* ctrl = nullptr;            // the bot's ASheikAICharacterController
	UObject* move = nullptr;                // its UIGCharacterMovementComponent
	State state = State::None;
	uint8_t mode = 0, custom = 0;
	FVector loc, vel;
	ULONGLONG seenAt = 0, nextVisit = 0, stateSince = 0;
	bool landed = false;                    // has stood on the island since the launch
	bool launched = false;                  // has been in the cannon's flight
	ULONGLONG landedAt = 0;
	bool invoker = false;                   // registered as a navigation invoker of its own
	bool dead = false;                      // its death has been recorded
	bool climbReady = false;                // the climb switches are on for this bot
	uint8_t climbTries = 0;                 // attempts at them so far, and when to try again
	ULONGLONG climbNextTry = 0;

	// Climbing (owned by Climb::Drive).
	ULONGLONG lastOnWall = 0, climbAt = 0;
	FVector face;                           // the last good climb surface normal (points away from the wall)
	float climbStartZ = 0.0f, windowZ = 0.0f;
	ULONGLONG windowAt = 0, sideUntil = 0;
	int sideTries = 0, sideMoves = 0;
	bool climbGaveUp = false;
	ULONGLONG gaveUpAt = 0;                 // when the side moves were exhausted (it then lets go in a few seconds)
	ULONGLONG shortcutUntil = 0, shortcutAt = 0;   // a hop at what is between it and its target (Shortcut)
	FVector shortcutDir;
	bool shortcutJumped = false;
	FVector noClimb;                        // a wall it could not get onto, left alone for a while
	ULONGLONG noClimbUntil = 0;
	bool climbPending = false;              // left the wall in the air: judged when the feet are down
	bool takeoverHeld = false;              // a player is taking this body over: left alone (Host::TakeoverHeld)

	// The climb entry (owned by Climb::Entry / Grabbing).
	ULONGLONG pressedAt = 0, grabUntil = 0;
	FVector grabNormal;

	// Safety (owned by Safety; Retreat state).
	FVector lastLand, retreatDir;
	bool hasLand = false, fallDamageOff = false;
	ULONGLONG fallDamageOffAt = 0;
	ULONGLONG retreatUntil = 0, movedAt = 0, hitAt = 0, waterCheckAt = 0, seaSaveAt = 0, downedAt = 0, guardWindowAt = 0;
	int guardStops = 0;                     // water guard stops in the current 30 s
	float lastHealth = -1.0f;
	FVector flightSpot;                     // never on the island yet: where it has sat still since flightAt (Safety::StuckFlight)
	ULONGLONG flightAt = 0;
	bool flightMoved = false, flightRemoved = false;
	FVector wallSpot;                       // on a wall: where it has hung still since wallAt (Safety::StuckOnWall)
	ULONGLONG wallAt = 0, wallReleasedAt = 0;
	FVector wallLetGoSpot;                  // where it last let go of a wall, and how many times in a row there
	int wallLetGos = 0;
	FVector huntSpot;                       // last-team hunt: where it has stood since huntSpotAt (Fight::LastTeam)
	ULONGLONG huntSpotAt = 0;

	// Fight.
	AActor* engaged = nullptr;              // the character this bot is fighting
	ULONGLONG engagedAt = 0, farSince = 0, readyAt = 0, nextWrite = 0;
	float chaseLowZ = 0.0f, chaseHighZ = 0.0f;
	bool ready = false, wantUp = false;
	int passiveEnded = -1;                  // the game's opening loot phase, cached: -1 unknown, 0 not over, 1 over
	ULONGLONG passiveAt = 0;
	float chaseBest = 0.0f;                 // the closest it has come to its target, and when
	ULONGLONG chaseBestAt = 0, chasePathAt = 0;   // the last navigation path issued around an obstacle
	FVector chaseAlt;                       // the closest reachable point near a target with no path
	bool hasChaseAlt = false;
	ULONGLONG chaseAltAt = 0, chaseCheckAt = 0;   // when the alt was found, and the last reachability check
	ULONGLONG dodgeAt = 0;                  // a dodge roll is due then (after a blocked or missed attack)

	// Bouncing (measured by Bouncer::Watch).
	int bouncePad = -1;
	FVector bounceFrom;
	ULONGLONG bounceAt = 0;
	float bounceVz = 0.0f, bounceVxy = 0.0f, prevVz = 0.0f, prevVxy = 0.0f;
	FVector bounceDirXY;
	// The bounce unstick (Bouncer::Unstick): a bot that keeps going up and coming back down
	// without getting anywhere, and the push that answers it.
	ULONGLONG driftAt = 0;                  // since when it has been going up without getting anywhere (0 = no stretch open)
	FVector driftFrom;                      // where it was when that stretch opened
	int driftRises = 0;                     // upward launches in the stretch
	bool pushing = false;                   // the unstick owns this frame's movement input
	FVector pushDir;                        // the direction it is being held in
	ULONGLONG pushAt = 0;                   // since when
	FVector pushFrom;                       // where it was when the push began
	float statHp = 0.0f, statSt = 0.0f, statAtk = 0.0f;   // modified stats, for counting drinks
	int drinks = 0, statReads = 0;
	int needDrinks = -1;                    // this bot's own drink requirement, drawn when it first appears

	// The rare box at the top it was given to open.
	AActor* crate = nullptr;
	ULONGLONG crateAt = 0;
	bool wantTopLoot = false;               // just came up: look for a rare box near it on the next visit

	// Probe (evidence only, steers nothing).
	struct Loot { int items, moves, perk; float maxHp, maxSt; } loot = {};
	bool lootRead = false;
	int lootGains = 0;
	float topZ = 0.0f;
	ULONGLONG topAt = 0, idleSince = 0, blockSince = 0;
	bool idleLogged = false;
	bool trapped = false;                   // the tree's Trapped key, last visit
	struct Sample { uint16_t speed, accel; uint8_t status, state, mode, montage; float x, y, z, vx, vy, ax, ay; } hist[12] = {};   // the last 3 s of visits (probe)
	uint8_t histAt = 0;
	ULONGLONG frozenAt = 0, frozenLogged = 0;  // the probe: since when it has been frozen in place
	const char* lastAct = nullptr;          // the last thing this module did to the bot (for the probe)
	ULONGLONG lastActAt = 0;

	// Errand (owned by Errand; Errand state).
	uint8_t errand = 0;                     // 0 none, 1 loot on a roof, 2 up after its fight, 3 back into the ring, 4 open the rare box, 5-7 springboards, 8 next-ring rotation
	uint8_t errandPhase = 0;                // 0 walking there on the mesh, 1 pushing at the wall
	int errandPlace = -1, errandClimbs = 0;
	FVector errandDest;                     // the goal (the roof place, the target, the ring centre)
	FVector errandFoot, errandWallN;        // the foot of the wall that leads up, and that wall's normal
	bool errandHasWall = false;
	FVector waypoint;                       // the ledge this stage of a tall climb is going for
	bool hasWaypoint = false;
	bool resting = false;                   // holding block on a ledge to get stamina back
	ULONGLONG restAt = 0;
	int errandPad = -1;                     // the springboard a bounce errand uses
	FVector bounceDir;                      // which way to run across it
	bool airborne = false, airDodged = false, elbowDone = false;
	ULONGLONG padJumpAt = 0;                // when it jumped onto the springboard (a pad throws what lands on it)
	int padTries = 0;
	FVector prevTargetLoc;                  // the fight's target, last visit (to see it bounce)
	ULONGLONG prevTargetAt = 0;
	ULONGLONG errandAt = 0, phaseAt = 0, errandEnd = 0, wantUpSince = 0, slowSince = 0;
	bool brainStopped = false;              // this errand stopped the tree's logic and must restart it

	// Rescue.
	FVector anchor;
	ULONGLONG anchorAt = 0, outsideSince = 0, outOfRingSince = 0;
	int rescues = 0;
	int safetyMoves = 0;                    // teleports by the safety rules after the launch (any reason)
	bool idleRemoved = false;
};

namespace Bots
{
	static std::unordered_map<AActor*, Bot> g_Bots;
	static UWorld* g_World = nullptr;

	struct Player { AActor* pawn; FVector loc; };
	static std::vector<Player> g_Players;   // real, connected, alive players
	static int g_Alive = 0;                 // characters still in the match, players and bots
	static ULONGLONG g_NextRoster = 0;

	static bool OnFeet(uint8_t mode) { return mode == kModeWalking || mode == kModeNavWalking; }

	static FVector PawnLoc(const AActor* pawn)
	{
		const USceneComponent* root = pawn->RootComponent;
		return root ? root->RelativeLocation : FVector();
	}

	static void Forget(Bot& b);   // a bot leaves the roster (dead or gone)
	static void OnDied(Bot& b, ULONGLONG now);

	// The roster: which characters are bots, which are real players. Four times a second, from
	// the game state's player list (forty entries, no scan).
	static void Roster(ULONGLONG now)
	{
		if (now < g_NextRoster) return;
		g_NextRoster = now + 250;
		g_Players.clear();
		g_Alive = 0;
		if (!IsLive(SheikGameState)) return;
		TArray<APlayerState*>& arr = SheikGameState->PlayerArray;
		for (int32_t i = 0; i < arr.Count(); i++)
		{
			APlayerState* ps = arr[i];
			if (!IsLiveActor(ps)) continue;
			AActor* pawn = ps->PawnPrivate;
			if (!IsLiveActor(pawn) || !Res::IsA(pawn, Res::cSheikCharacter)) continue;
			AIGCharacter* ch = (AIGCharacter*)pawn;
			if (ch->bIsDead) continue;   // the frame read records the death and the roster drops it
			AController* c = ((APawn*)pawn)->Controller;
			if (!IsLive(c)) continue;
			g_Alive++;
			if (Res::IsA(c, Res::cSheikAICharacterController))
			{
				Bot& b = g_Bots[pawn];
				if (!b.pawn)
				{
					b.pawn = pawn; b.stateSince = now;
					// Each bot takes its own drink requirement, so the lobby does not switch
					// from looting to hunting as one crowd.
					int lo = Cfg::FightDrinks, hi = Cfg::FightDrinksMax;
					if (lo < 0) lo = 0;
					if (hi < lo) hi = lo;
					b.needDrinks = lo + (int)(Rand32() % (uint32_t)(hi - lo + 1));
				}
				b.ctrl = c;
				b.move = ((ACharacter*)pawn)->CharacterMovement;
				b.seenAt = now;
			}
			else if (Res::IsA(c, Res::cPlayerController) && ((APlayerController*)c)->NetConnection)
				g_Players.push_back({ pawn, PawnLoc(pawn) });
		}
		for (auto it = g_Bots.begin(); it != g_Bots.end(); )
		{
			if (now - it->second.seenAt <= 2000 && IsLiveActor(it->first)) { ++it; continue; }
			if (!it->second.dead) { it->second.dead = true; OnDied(it->second, now); }
			Forget(it->second);
			it = g_Bots.erase(it);
		}
	}

	// The cheap per-frame read. False if the bot is dead or gone (its death is recorded once).
	static bool Observe(Bot& b, ULONGLONG now)
	{
		if (b.dead) return false;
		if (!IsLiveActor(b.pawn) || !IsLive(b.move) || ((AIGCharacter*)b.pawn)->bIsDead)
		{
			b.dead = true;
			OnDied(b, now);
			return false;
		}
		Mem::Get(b.move, Res::Off(Res::pMovementMode), &b.mode);
		Mem::Get(b.move, Res::Off(Res::pCustomMovementMode), &b.custom);
		Mem::Get(b.move, Res::Off(Res::pVelocity), &b.vel);
		b.loc = PawnLoc(b.pawn);
		return true;
	}

	static void OnStateChange(Bot& b, State from, State to, ULONGLONG now);
	static void OnLanded(Bot& b);   // the first time a bot stands on the island after the launch

	static State Classify(Bot& b, bool live, ULONGLONG now)
	{
		if (!live) return State::Lobby;
		if (b.mode == kModeCustom && b.custom == kCustomClimbing) return State::Climbing;
		if (b.mode == kModeCustom && (b.custom == kCustomCannonFlight || b.custom == kCustomCannonHold)) { b.launched = true; return State::Flight; }
		// The ledge-up at the top of a wall is a custom mode of its own (6): still the climb.
		if (b.mode == kModeCustom && (b.state == State::Climbing || b.state == State::Mantling)) return State::Mantling;
		if (OnFeet(b.mode))
		{
			if (!b.landed) { b.landed = true; b.landedAt = now; OnLanded(b); }
			if (now < b.retreatUntil) return State::Retreat;
			if (now < b.grabUntil) return State::Grabbing;
			if (b.errand) return State::Errand;
			return State::Free;
		}
		if (b.mode == kModeFalling)
		{
			// Over the top of a wall: the climb mode ends before the feet are on the roof. A bot
			// that is dropping is falling, not mantling.
			const bool fromWall = b.state == State::Climbing || b.state == State::Mantling;
			if (fromWall && now - b.lastOnWall < 2500 && b.vel.Z > -300.0f) return State::Mantling;
			return b.landed ? State::Falling : State::Flight;
		}
		return State::Free;
	}


	static void SetState(Bot& b, State s, ULONGLONG now)
	{
		if (b.state == s) return;
		const State from = b.state;
		b.state = s;
		b.stateSince = now;
		OnStateChange(b, from, s, now);
	}

	// Movement input for this frame. Only the rule that owns the bot's state calls this.
	static void Input(Bot& b, const FVector& dir)
	{
		APawn_AddMovementInput_Params p{};
		p.WorldDirection = dir; p.ScaleValue = 1.0f; p.bForce = true;
		Mem::Call(b.pawn, Res::Fn(Res::fAddMovementInput), &p);
	}

	// The run speed is the floor for every bot, every state. The game's tree may set a walk
	// speed for aiming or a path task; this puts the bot back to the run speed every frame.
	static void SetRunSpeed(Bot& b)
	{
		const int off = Res::Off(Res::pMaxWalkSpeed);
		if (!off || !b.move || !IsLive(b.move)) return;
		float v = (float)Cfg::RunSpeed;
		Mem::Write((char*)b.move + off, &v, sizeof(v));
	}

	// A real player inside the current circle, and the bot itself inside it. The fight visit
	// uses this to outrank the ready gate; the errand drive uses it to drop a loot or roam.
	static bool HumanInCircle(const Bot& b)
	{
		// The game's own safe-now ring flag for both sides. The next-ring geometry in
		// Match::Ring can call a safe bot outside; this cannot.
		if (!((const AIGCharacter*)b.pawn)->bWithinRing) return false;
		for (const Player& p : g_Players)
			if (p.pawn && ((const AIGCharacter*)p.pawn)->bWithinRing) return true;
		return false;
	}

	static int CountIn(State s)
	{
		int n = 0;
		for (auto& kv : g_Bots) n += kv.second.state == s;
		return n;
	}
}

// ---------------------------------------------------------------------------------------------
// Nav: the walk mesh, built the way the shipped game builds it.
//
// The client cook left runtime navigation off and nobody registering the invokers the whole
// design depends on (the shipped DefaultEngine.ini asks for Dynamic generation, only around
// invokers). This turns generation on, announces the bounds volume, puts the AI manager's own
// ring invoker on the match ring (one disc that settles, so it costs nothing once built), and
// gives a bot its own invoker only while it is outside that disc: a moving invoker dirties new
// tiles for as long as it moves, so thirty of them are thirty permanent tile builders.
// ---------------------------------------------------------------------------------------------
namespace Nav
{
	static UWorld* g_World = nullptr;
	static UObject* g_Sys = nullptr;
	static bool g_SysDone = false, g_RingDone = false;
	static FVector g_RingAt;
	static float g_RingR = 0.0f;
	static ULONGLONG g_NextInvokerOp = 0;
	static int g_Invokers = 0;
	static int g_RingMissingLogs = 0;
	static size_t g_GeomNext = 0;
	static UObject* g_SharedNavCol = nullptr;   // the one empty NavCollision every asset is given
	static bool g_LinksReady = false;           // the saved links for the ring are placed (NavLinks)
	static ULONGLONG g_LinksAllAt = 0;          // when all of this match's links were placed (or 0)
	static bool g_NoWater = false;              // the Null-area modifier below the water line is placed
	static bool g_GeomDone = false;
	static int g_GeomAssets = 0, g_GeomWoken = 0, g_GeomNoMesh = 0, g_GeomFail = 0, g_GeomNoCollision = 0, g_GeomOutside = 0, g_GeomInstanced = 0;
	static double g_GeomSlowMs = 0.0;
	static UObject* g_GeomSlow = nullptr;     // the mesh asset of the slowest single wake
	static UObject* g_GeomSlowComp = nullptr;
	static std::unordered_map<UClass*, std::pair<double, int>> g_GeomCost;   // time spent per component class (the report's top five)
	static double g_GeomMs = 0.0, g_GeomPeakMs = 0.0;
	static ULONGLONG g_GeomStartAt = 0;
	static ULONGLONG g_RingAt0 = 0;
	static bool g_RingBuilt = false, g_RingSeenBuilding = false;
	static ULONGLONG g_RingIdleSince = 0;

	static UObject* g_SpawnedRecast = nullptr;

	static void Reset(UWorld* w)
	{
		g_World = w; g_Sys = nullptr; g_SpawnedRecast = nullptr;
		g_SysDone = g_RingDone = false;
		g_RingR = 0.0f; g_Invokers = 0; g_RingMissingLogs = 0;
		g_GeomNext = 0; g_GeomDone = false; g_SharedNavCol = nullptr; g_LinksReady = false; g_LinksAllAt = 0; g_NoWater = false; g_GeomAssets = g_GeomWoken = g_GeomNoMesh = g_GeomFail = g_GeomNoCollision = g_GeomOutside = g_GeomInstanced = 0; g_GeomCost.clear(); g_GeomSlowMs = 0.0; g_GeomSlow = g_GeomSlowComp = nullptr;
		g_GeomMs = g_GeomPeakMs = 0.0; g_GeomStartAt = 0; g_RingAt0 = 0; g_RingBuilt = false; g_RingSeenBuilding = false; g_RingIdleSince = 0;
	}

	// The engine's allocator (GMalloc, its Malloc in the vtable's third slot), for arrays the
	// engine will own and free.
	static void* EngineAlloc(size_t n)
	{
		void** gm = GameBase ? *(void***)(GameBase + 0x56d33e0) : nullptr;
		if (!gm || !*gm) return nullptr;
		typedef void* (__fastcall* MallocFn)(void*, size_t, uint32_t);
		MallocFn m = *(MallocFn*)((char*)*gm + 0x10);
		return m ? m(gm, n, 16) : nullptr;
	}

	// The continuity world is the barge persistent level; the island's authored Recast nav
	// data is in the island persistent level, so this world has none. Give it one: the Recast
	// class defaults carry the game's cell and agent settings.
	static UObject* MakeRecast(UWorld* world)
	{
		if (IsLiveActor((AActor*)g_SpawnedRecast)) return g_SpawnedRecast;
		static ULONGLONG s_LastFailLog = 0;
		auto fail = [&](const char* why) -> UObject*
		{
			const ULONGLONG n = GetTickCount64();
			if (n - s_LastFailLog >= 5000)
			{
				s_LastFailLog = n;
				Logf("navigation: Recast spawn: %s", why);
			}
			return nullptr;
		};
		UClass* cls = Res::Cls(Res::cRecastNavMesh);
		if (!cls) return fail("the RecastNavMesh class is missing");
		if (!Res::g_StaticsCdo) return fail("the GameplayStatics CDO is missing");
		// Reuse an authored Recast only when it belongs to this world. The
		// object table also holds the previous match's actor during the travel;
		// registering that one leaves the nav system pointer null and crashes.
		// Keep any live authored Recast as the settings reference: the class
		// defaults are not the map's agent and step settings.
		UObject* ref = nullptr;
		{
			std::vector<UObject*> found;
			UObject::FindObjectsOfClass(cls, found);
			for (UObject* r : found)
			{
				if (!IsLiveActor((AActor*)r)) continue;
				if (!ref) ref = r;
				UObject* outer = r->Outer;
				UWorld* ow = nullptr;
				if (outer && IsLive(outer) && outer->IsA(ULevel::StaticClass()))
					Mem::Get(outer, 0xB8, &ow);
				if (ow != world) continue;
				g_SpawnedRecast = r;
				Logf("navigation: found this world's Recast nav data actor");
				return g_SpawnedRecast;
			}
		}
		FTransform t;
		memset(&t, 0, sizeof(t));
		t.Rotation.W = 1.0f;
		t.Scale3D = FVector(1.0f, 1.0f, 1.0f);
		UGameplayStatics_BeginDeferredActorSpawnFromClass_Params sp{};
		sp.WorldContextObject = (UObject*)world;
		sp.ActorClass = cls;
		sp.SpawnTransform = t;
		sp.CollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		if (!Mem::Call(Res::g_StaticsCdo, Res::Fn(Res::fDeferredSpawn), &sp) || !IsLiveActor(sp.ReturnValue))
			return fail("BeginDeferredActorSpawnFromClass made no Recast actor");
		// Give the spawned actor the map Recast's agent config and build settings
		// before it is finished; the class defaults alone are not the map's.
		if (IsLive(ref))
		{
			unsigned char cfg[0x78] = {};
			if (Mem::Read((char*)ref + 0x230, cfg, sizeof(cfg)))
				Mem::Write((char*)sp.ReturnValue + 0x230, cfg, sizeof(cfg));
			float set[6] = {};
			if (Mem::Read((char*)ref + 0x43C, set, sizeof(set)))
				Mem::Write((char*)sp.ReturnValue + 0x43C, set, sizeof(set));
			int32_t pool = 0;
			if (Mem::Get(ref, 0x434, &pool)) Mem::Write((char*)sp.ReturnValue + 0x434, &pool, sizeof(pool));
			float tile = 0.0f;
			if (Mem::Get(ref, 0x438, &tile)) Mem::Write((char*)sp.ReturnValue + 0x438, &tile, sizeof(tile));
		}
		UGameplayStatics_FinishSpawningActor_Params fp{};
		fp.Actor = sp.ReturnValue;
		fp.SpawnTransform = sp.SpawnTransform;
		Mem::Call(Res::g_StaticsCdo, Res::Fn(Res::fFinishSpawn), &fp);
		if (!IsLiveActor(sp.ReturnValue))
			return fail("FinishSpawningActor left no Recast actor");
		// The map Recast uses agent radius 35 cm and step height 70 cm. The
		// class defaults are 34 and 35; the map values are what the normal
		// Solos start logs and what the bots were tuned against.
		{
			const float agentRadius = 35.0f, stepHeight = 70.0f;
			Mem::Write((char*)sp.ReturnValue + 0x444, &agentRadius, sizeof(agentRadius));
			Mem::Write((char*)sp.ReturnValue + 0x450, &stepHeight, sizeof(stepHeight));
		}
		g_SpawnedRecast = sp.ReturnValue;
		Logf("navigation: spawned a Recast nav data actor in this world");
		return g_SpawnedRecast;
	}

	static bool RegisterRecast(UObject* sys, UObject* recast)
	{
		if (!IsLive(sys) || !IsLiveActor((AActor*)recast)) return false;
		UObject** main = (UObject**)((char*)sys + 0x28);
		if (!IsLive(*main) || !Res::IsA(*main, Res::cRecastNavMesh)) *main = recast;
		struct NavArr { void* data; int32_t count; int32_t max; };
		NavArr* ds = (NavArr*)((char*)sys + 0x90);
		if (!ds) return false;
		const int count = ds->count;
		if (count < 0 || count > 64) return false;
		for (int i = 0; i < count; i++)
			if (*(UObject**)((char*)ds->data + (size_t)i * 8) == recast) return true;
		if (!ds->data || count >= ds->max)
		{
			void* buf = EngineAlloc((size_t)(count + 1) * 8);
			if (!buf) return false;
			if (ds->data && count > 0) memcpy(buf, ds->data, (size_t)count * 8);
			ds->data = buf;
			ds->max = count + 1;
		}
		*(UObject**)((char*)ds->data + (size_t)count * 8) = recast;
		ds->count = count + 1;
		return true;
	}

	static void SetupSystem(UWorld* world)
	{
		const double t0 = NowMs();
		UObject* sys = (UObject*)world->NavigationSystem;
		if (!IsLive(sys) || !Res::IsA(sys, Res::cNavSystem)) return;
		g_Sys = sys;
		// UNavigationSystemV1: bSupportRebuilding on, bInitialBuildingLocked off (both +0x68),
		// bGenerateNavigationOnlyAroundNavigationInvokers on (+0x69). The nav data's
		// RuntimeGeneration (+0x2AC on ANavigationData) to Dynamic (2).
		Mem::SetBit(sys, 0x68, 0x20, true);
		Mem::SetBit(sys, 0x68, 0x40, false);
		Mem::SetBit(sys, 0x69, 0x02, true);
		// The match map in the continuity world is a set of streaming levels,
		// not the persistent level. Keep their nav data and let the nav system
		// create it in the navigation bounds level, as a normal map start does.
		Mem::SetBit(sys, 0x68, 0x01, true);   // bAutoCreateNavigationData
		Mem::SetBit(sys, 0x68, 0x02, true);   // bSpawnNavDataInNavBoundsLevel
		Mem::SetBit(sys, 0x68, 0x08, false);  // bShouldDiscardSubLevelNavData
		UObject* navData = nullptr;
		Mem::Get(sys, 0x28, &navData);
		uint8_t gen = 0;
		if (IsLive(navData)) { const uint8_t dyn = 2; Mem::Write((char*)navData + 0x2AC, &dyn, 1); Mem::Get(navData, 0x2AC, &gen); }
		// MainNavData can be the abstract data; the Recast instance that builds
		// the tiles is also registered in NavDataSet. Set the runtime generation
		// on every registered instance, and on the abstract one when present.
		bool recastSeen = IsLive(navData) && Res::IsA(navData, Res::cRecastNavMesh);
		uint8_t recastGen = recastSeen ? gen : 0;
		int navDataCount = 0, navDataSet = 0;
		{
			struct NavArr { void* data; int32_t count; int32_t max; };
			const NavArr* ds = (const NavArr*)((char*)sys + 0x90);
			if (ds->data && ds->count > 0 && ds->count < 64)
			{
				for (int i = 0; i < ds->count; i++)
				{
					UObject* nd = *(UObject**)((char*)ds->data + (size_t)i * 8);
					if (!IsLive(nd)) continue;
					navDataCount++;
					const uint8_t dyn = 2;
					Mem::Write((char*)nd + 0x2AC, &dyn, 1);
					uint8_t g = 0;
					Mem::Get(nd, 0x2AC, &g);
					if (g == 2) navDataSet++;
					if (Res::IsA(nd, Res::cRecastNavMesh))
					{
						recastSeen = true;
						recastGen = g;
					}
				}
			}
			UObject* abstractData = nullptr;
			if (Mem::Get(sys, 0x30, &abstractData) && IsLive(abstractData))
			{
				navDataCount++;
				const uint8_t dyn = 2;
				Mem::Write((char*)abstractData + 0x2AC, &dyn, 1);
				uint8_t g = 0;
				Mem::Get(abstractData, 0x2AC, &g);
				if (g == 2) navDataSet++;
			}
		}
		if (!recastSeen)
		{
			UObject* made = MakeRecast(world);
			if (made && RegisterRecast(sys, made))
			{
				navData = made;
				const uint8_t dyn = 2;
				uint8_t g = 0;
				Mem::Write((char*)made + 0x2AC, &dyn, 1);
				Mem::Get(made, 0x2AC, &g);
				gen = g;
				recastGen = g;
				recastSeen = true;
				navDataCount++;
				if (g == 2) navDataSet++;
				Logf("navigation: registered the spawned Recast nav data actor (generation %d)", g);
			}
		}
		if (!IsLive(navData) && !recastSeen)
		{
			std::vector<UObject*> found;
			UObject::FindObjectsOfClass(Res::Cls(Res::cRecastNavMesh), found);
			for (UObject* r : found)
			{
				if (!IsLiveActor((AActor*)r)) continue;
				auto nm = [](UObject* o) -> const char* {
					static char b[96]; b[0] = 0;
					const FNameEntry* e = (o && FName::GNames) ? FName::GNames->GetById(o->Name.ComparisonIndex) : nullptr;
					if (e && !e->Header.bIsWide) { const size_t l = (std::min)((size_t)e->Header.Len, sizeof(b) - 1); memcpy(b, e->AnsiName, l); b[l] = 0; }
					return b;
				};
				UObject* lvl = r->Outer;
				UObject* pkg = lvl ? lvl->Outer : nullptr;
				Logf("navigation: Recast candidate at %p level=%s package=%s", (void*)r, nm(lvl), nm(pkg));
			}
		}
		if (IsLive(navData))
		{
			{
				auto nm = [](UObject* o) -> const char* {
					static char b[96]; b[0] = 0;
					const FNameEntry* e = (o && FName::GNames) ? FName::GNames->GetById(o->Name.ComparisonIndex) : nullptr;
					if (e && !e->Header.bIsWide) { const size_t l = (std::min)((size_t)e->Header.Len, sizeof(b) - 1); memcpy(b, e->AnsiName, l); b[l] = 0; }
					return b;
				};
				UObject* lvl = navData->Outer;
				UObject* pkg = lvl ? lvl->Outer : nullptr;
				Logf("navigation: main nav data level=%s package=%s", nm(lvl), nm(pkg));
			}
			// ARecastNavMesh's build settings (CellSize +0x43C ... AgentMaxStepHeight +0x450).
			float v[6] = {};
			Mem::Read((char*)navData + 0x43C, v, sizeof(v));
			Logf("navigation: the mesh is built with cells %.0f x %.0f cm, an agent %.0f cm round and %.0f cm tall, slopes up to %.0f deg, steps up to %.0f cm",
				v[0], v[1], v[2], v[3], v[4], v[5]);
		}
		// The engine is given the larger of the two settings (the barge countdown may use NavJobsBuild);
		// the line below prints that same value, so raising SweatyBotsNavJobsBuild shows up at start-up
		// instead of the two lines disagreeing.
		const int jobs = (std::max)(Cfg::NavJobs, Cfg::NavJobsBuild);
		UNavigationSystemV1_SetMaxSimultaneousTileGenerationJobsCount_Params jp{ jobs };
		Mem::Call(sys, Res::Fn(Res::fNavSetJobs), &jp);
		int volumes = 0;
		for (UObject* v : Res::g_Volumes)
		{
			UNavigationSystemV1_OnNavigationBoundsUpdated_Params bp{ (ANavMeshBoundsVolume*)v };
			if (IsLive(v) && Mem::Call(sys, Res::Fn(Res::fNavBoundsUpdated), &bp)) volumes++;
		}
		bool rebuild = false, locked = true, invokersOnly = false;
		Mem::GetBit(sys, 0x68, 0x20, &rebuild);
		Mem::GetBit(sys, 0x68, 0x40, &locked);
		Mem::GetBit(sys, 0x69, 0x02, &invokersOnly);
		// A cold start can run this before the match map's Recast nav data has
		// registered; the abstract nav data is not the builder. Wait for the
		// Recast instead of marking the setup done on the wrong instance.
		if (!recastSeen)
		{
			static ULONGLONG s_WaitLog = 0;
			const ULONGLONG now = GetTickCount64();
			if (now - s_WaitLog >= 5000)
			{
				s_WaitLog = now;
				Logf("navigation: waiting for the match map's Recast nav data (%d instance(s) so far)", navDataCount);
			}
			return;
		}
		if (recastGen) gen = recastGen;
		Logf("navigation: generation %d (2 = Dynamic) on %d of %d instance(s), rebuilding %d, build locked %d, invokers only %d, %d tile job(s), %d bounds volume(s) announced (%.1f ms)",
			gen, navDataSet, navDataCount, rebuild, locked, invokersOnly, jobs, volumes, NowMs() - t0);
		g_SysDone = true;
	}

	// The map's buildings, roads, rocks and props as walk mesh. The engine takes a static mesh
	// into the navigation build only when its asset carries a NavCollision
	// (UStaticMeshComponent::IsNavigationRelevant), and this client cook ships every one null, so
	// until now only the terrain was mesh. During the barge countdown, before the ring's mesh is
	// built, each mesh asset in use is given an empty NavCollision through the engine's own object
	// factory (one per asset, shared by all its instances); the builder then gathers the asset's
	// own collision, as a full cook would have. Each component is then woken through its own
	// collision-profile path, which re-evaluates its navigation relevance and enters it in the
	// navigation octree. Sliced to a time budget; the ring's invoker waits until it is done.

	// Wakes a component's navigation relevance: its collision off and straight back on in the same
	// frame (no physics step between), which runs the engine's settings-changed path both times; the
	// second time the component counts for navigation and enters the octree. The responses are
	// untouched (a profile re-set to the same name is a no-op, and a different profile would
	// overwrite a component's custom responses).
	// UActorComponent::bCanEverAffectNavigation (0x8A, bit 3).
	static bool AffectsNav(UObject* c) { bool on = false; Mem::GetBit(c, 0x8A, 0x08, &on); return on; }

	static bool Wake(UObject* c)
	{
		UPrimitiveComponent_GetCollisionEnabled_Params gp{};
		if (!Mem::Call(c, Res::Fn(Res::fGetCollisionEnabled), &gp)) return false;
		if (gp.ReturnValue == ECollisionEnabled::NoCollision) return false;   // never counts for navigation
		UPrimitiveComponent_SetCollisionEnabled_Params off{ ECollisionEnabled::NoCollision }, on{ gp.ReturnValue };
		return Mem::Call(c, Res::Fn(Res::fSetCollisionEnabled), &off) && Mem::Call(c, Res::Fn(Res::fSetCollisionEnabled), &on);
	}


	static bool GeomStep()
	{
		if (g_GeomDone) return false;
		if (!Cfg::NavGeom || !Res::g_StaticsCdo || !Res::Cls(Res::cNavCollision))
		{
			g_GeomDone = true;
			Logf("navigation geometry: off (%s)", !Cfg::NavGeom ? "SweatyBotsNavGeom=false" : "the object factory or the NavCollision class was not found");
			return false;
		}
		// Only the ring's part of the map: the mesh is built there (the ring's invoker), and the
		// ring is known from the first join, before the barge leaves.
		FVector rc; float rr;
		if (!Match::FirstRing(&rc, &rr)) return false;
		const float reach = (std::min)(rr + 1500.0f, Cfg::RingNavMaxM * 100.0f) + 5000.0f;
		if (!g_GeomStartAt) g_GeomStartAt = GetTickCount64();
		const double t0 = NowMs(), budget = Cfg::NavGeomBudgetUs / 1000.0;
		const std::vector<UObject*>& comps = Res::g_MeshComps;
		for (; g_GeomNext < comps.size() && NowMs() - t0 < budget; g_GeomNext++)
		{
			UObject* c = comps[g_GeomNext];
			if (!IsLive(c)) continue;
			if (!Cfg::NavGeomInstanced && Res::IsA(c, Res::cInstancedMesh)) { g_GeomInstanced++; continue; }
			// Its bounds against the ring's part (a big component, cliffs or instanced meshes, can have
			// its origin far outside while its parts are inside).
			UKismetSystemLibrary_GetComponentBounds_Params bp{}; bp.Component = (USceneComponent*)c;
			if (!Mem::Call((UObject*)KismetSystemLibrary, Res::Fn(Res::fCompBounds), &bp) || Match::Dist2D(bp.Origin, rc) - bp.SphereRadius > reach)
			{ g_GeomOutside++; continue; }
			const double c0 = NowMs();
			UObject* sm = nullptr;
			if (!Mem::Get(c, 0x498, &sm) || !IsLive(sm)) { g_GeomNoMesh++; continue; }   // UStaticMeshComponent::StaticMesh
			UObject* nc = nullptr;
			Mem::Get(sm, 0x148, &nc);                                                    // UStaticMesh::NavCollision
			if (!nc)
			{
				// One empty NavCollision serves every asset: the engine only asks that one is there
				// (and that it has no convex geometry, so the asset's own collision is gathered).
				// A single object, not one per asset: creating thousands of objects during the
				// lobby races the kit's ServerThread over the engine's object tables.
				if (!g_SharedNavCol)
				{
					UGameplayStatics_SpawnObject_Params sp{};
					sp.ObjectClass = Res::Cls(Res::cNavCollision); sp.Outer = sm;
					if (!Mem::Call(Res::g_StaticsCdo, Res::Fn(Res::fSpawnObject), &sp) || !IsLive(sp.ReturnValue)) { g_GeomFail++; continue; }
					g_SharedNavCol = sp.ReturnValue;
				}
				nc = g_SharedNavCol;
				if (!Mem::Write((char*)sm + 0x148, &nc, 8)) { g_GeomFail++; continue; }
				g_GeomAssets++;
			}
			if (Wake(c)) g_GeomWoken++; else g_GeomNoCollision++;
			const double cms = NowMs() - c0;
			auto& cost = g_GeomCost[c->Class];
			cost.first += cms; cost.second++;
			if (cms > g_GeomSlowMs) { g_GeomSlowMs = cms; g_GeomSlow = sm; g_GeomSlowComp = c; }
		}
		const double ms = NowMs() - t0;
		g_GeomMs += ms;
		if (ms > g_GeomPeakMs) g_GeomPeakMs = ms;
		if (g_GeomNext < comps.size()) return true;
		g_GeomDone = true;
		{
			std::vector<std::pair<double, std::pair<UClass*, int>>> top;
			for (auto& kv : g_GeomCost) top.push_back({ kv.second.first, { kv.first, kv.second.second } });
			std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
			char buf[480]; int n = 0;
			for (size_t i = 0; i < top.size() && i < 5; i++)
			{
				const FNameEntry* e = FName::GNames->GetById(top[i].second.first->Name.ComparisonIndex);
				char nm[64] = "?";
				if (e && !e->Header.bIsWide) { const size_t l = (std::min)((size_t)e->Header.Len, sizeof(nm) - 1); memcpy(nm, e->AnsiName, l); nm[l] = 0; }
				n += _snprintf_s(buf + n, sizeof(buf) - n, _TRUNCATE, "%s%s %d in %.0f ms", i ? ", " : "", nm, top[i].second.second, top[i].first);
			}
			Logf("navigation geometry: time by component class, the costliest first: %s", n ? buf : "-");
			char sn[80] = "?", on[80] = "?";
			auto nameOf = [](UObject* o, char* out, size_t len) {
				const FNameEntry* e = o ? FName::GNames->GetById(o->Name.ComparisonIndex) : nullptr;
				if (e && !e->Header.bIsWide) { const size_t l = (std::min)((size_t)e->Header.Len, len - 1); memcpy(out, e->AnsiName, l); out[l] = 0; }
			};
			nameOf(g_GeomSlow, sn, sizeof(sn));
			nameOf(IsLive(g_GeomSlowComp) ? g_GeomSlowComp->Outer : nullptr, on, sizeof(on));
			Logf("navigation geometry: the slowest single wake was %.2f ms, a component of %s with mesh %s", g_GeomSlowMs, on, sn);
		}
		Logf("navigation geometry: %d mesh asset(s) given a NavCollision, %d component(s) woken, %d with no collision, %d outside the ring's part, %d instanced left out, %d without a mesh, %d failed; %.1f s, %.0f ms of our time, %.2f ms at most in a frame",
			g_GeomAssets, g_GeomWoken, g_GeomNoCollision, g_GeomOutside, g_GeomInstanced, g_GeomNoMesh, g_GeomFail, (GetTickCount64() - g_GeomStartAt) / 1000.0, g_GeomMs, g_GeomPeakMs);
		return true;
	}

	// Whether the game's move tasks can place a character here: their own projection, with their
	// own box (50, 50, 500) round the character (BTT_MoveTo*.AgentDefaultQueryExtent). A bot
	// that fails it is marked trapped by its tree.
	static bool GameOnMesh(const FVector& at)
	{
		if (!g_Sys) return false;
		UNavigationSystemV1_K2_ProjectPointToNavigation_Params p{};
		p.WorldContextObject = (UObject*)g_World; p.Point = at; p.QueryExtent = FVector(50.0f, 50.0f, 500.0f);
		return Mem::Call(g_Sys, Res::Fn(Res::fNavProject), &p) && p.ReturnValue;
	}

	// How long the ring's mesh takes to build once its invoker is placed.
	// After the ring's build: frames in which the engine is rebuilding tiles (each rebuild throws away
	// the paths that cross them), counted for the probe.
	static int g_RebuildFrames = 0, g_Frames = 0;
	static void WatchRingBuild()
	{
		if (g_RingBuilt && g_Sys)
		{
			// The counter this feeds is read and reset once per 30 s, so it is sampled 10 times a
			// second rather than once a frame: this was the one per-frame engine call in the module
			// that drives no bot.
			static ULONGLONG s_Next = 0;
			const ULONGLONG t = GetTickCount64();
			if (t < s_Next) return;
			s_Next = t + 100;
			UNavigationSystemV1_IsNavigationBeingBuilt_Params np{ (UObject*)g_World };
			g_Frames++;
			if (Mem::Call(g_Sys, Res::Fn(Res::fIsNavBuilding), &np) && np.ReturnValue) g_RebuildFrames++;
			return;
		}
		if (!g_RingDone || g_RingBuilt || !g_Sys) return;
		UNavigationSystemV1_IsNavigationBeingBuilt_Params np{ (UObject*)g_World };
		if (!Mem::Call(g_Sys, Res::Fn(Res::fIsNavBuilding), &np)) return;
		const ULONGLONG now = GetTickCount64();
		// Done = no build running for 3 s, at least 10 s after the invoker (the engine reports
		// short builds of its own as the woken components settle).
		if (np.ReturnValue) { g_RingSeenBuilding = true; g_RingIdleSince = 0; return; }
		if (!g_RingIdleSince) g_RingIdleSince = now;
		if (now - g_RingIdleSince < 3000 || now - g_RingAt0 < 10000) return;
		if (!g_RingSeenBuilding && now - g_RingAt0 < 30000) return;   // not started yet
		g_RingBuilt = true;
		UNavigationSystemV1_SetMaxSimultaneousTileGenerationJobsCount_Params jp{ Cfg::NavJobs };
		Mem::Call(g_Sys, Res::Fn(Res::fNavSetJobs), &jp);
		Logf("navigation: the ring's mesh finished building %.1f s after its invoker was placed (flow state %d, %d tile job(s) for it, %d from now)",
			(GetTickCount64() - g_RingAt0) / 1000.0, Match::Flow(), (std::max)(Cfg::NavJobs, Cfg::NavJobsBuild), Cfg::NavJobs);
	}

	static void PlaceRingInvoker()
	{
		FVector centre; float radius;
		if (!Match::FirstRing(&centre, &radius) || !IsLive(SheikGameMode)) return;
		USheikAIManager* mgr = SheikGameMode->AIManager;
		ASheikNavInvokerActorBase* inv = IsLive(mgr) ? mgr->RingNavInvoker : nullptr;
		if (!IsLiveActor(inv))
		{
			if (g_RingMissingLogs++ == 0) Logf("navigation: the AI manager has no ring invoker yet - waiting");
			return;
		}
		const double t0 = NowMs();
		const float r = (std::min)(radius + 1500.0f, Cfg::RingNavMaxM * 100.0f);
		AActor_K2_SetActorLocation_Params lp{};
		lp.NewLocation = centre; lp.bSweep = false; lp.bTeleport = true;
		ASheikNavInvokerActorBase_UpdateGenerationShape_Params sp{ EInvokerShape::Circle };
		ASheikNavInvokerActorBase_UpdateGenerationRadius_Params rp{ r };
		const bool ok = Mem::Call(inv, Res::Fn(Res::fSetActorLocation), &lp)
			&& Mem::Call(inv, Res::Fn(Res::fInvokerShape), &sp)
			&& Mem::Call(inv, Res::Fn(Res::fInvokerRadius), &rp)
			&& Mem::Call(inv, Res::Fn(Res::fInvokerRegister), nullptr);
		g_RingAt = centre; g_RingR = r; g_RingDone = true; g_RingAt0 = GetTickCount64();
		Logf("navigation: ring invoker on the match ring at (%.0f, %.0f), radius %.0f m (ring %.0f m), at flow state %d%s (%.1f ms)",
			centre.X, centre.Y, r / 100.0f, radius / 100.0f, Match::Flow(), ok ? "" : " - a call FAILED", NowMs() - t0);
	}

	// A path on the walk mesh from one point to another: true only if it reaches the end (not a
	// partial path); its length in *length. Each call makes a path object the engine collects later,
	// so this is for rare decisions (an errand's start), never per frame.
	static int g_LastPathPoints = -1;   // for the trace: -1 no path object, else its point count
	static bool g_LastPathPartial = false;
	static FVector g_LastPathNext;      // the path's second point (the way it leaves from the start)
	static FVector g_LastPath[4];       // its first points (the probe)
	static bool PathTo(const FVector& from, const FVector& to, AActor* agent, float* length)
	{
		g_LastPathPoints = -1; g_LastPathPartial = false;
		if (!g_Sys) return false;
		UNavigationSystemV1_FindPathToLocationSynchronously_Params p{};
		p.WorldContextObject = (UObject*)g_World; p.PathStart = from; p.PathEnd = to; p.PathfindingContext = agent;
		if (!Mem::Call(g_Sys, Res::Fn(Res::fFindPath), &p) || !IsLive((UObject*)p.ReturnValue)) return false;
		UObject* path = (UObject*)p.ReturnValue;
		g_LastPathPoints = ((UNavigationPath*)path)->PathPoints.Count();
		if (g_LastPathPoints >= 2) g_LastPathNext = ((UNavigationPath*)path)->PathPoints[1];
		for (int i = 0; i < 4 && i < g_LastPathPoints; i++) g_LastPath[i] = ((UNavigationPath*)path)->PathPoints[i];
		UNavigationPath_IsPartial_Params ip{};
		UNavigationPath_GetPathLength_Params lp{};
		if (!Mem::Call(path, Res::Fn(Res::fPathIsPartial), &ip)) return false;
		g_LastPathPartial = ip.ReturnValue;
		if (ip.ReturnValue || g_LastPathPoints < 2) return false;
		if (!Mem::Call(path, Res::Fn(Res::fPathLength), &lp)) return false;
		*length = lp.ReturnValue;
		return true;
	}

	// The nearest point of the walk mesh to a place, if there is mesh near it.
	static bool Project(const FVector& at, FVector* out)
	{
		if (!g_Sys) return false;
		UNavigationSystemV1_K2_ProjectPointToNavigation_Params p{};
		p.WorldContextObject = (UObject*)g_World;
		p.Point = at;
		p.QueryExtent = FVector(500.0f, 500.0f, 800.0f);
		if (!Mem::Call(g_Sys, Res::Fn(Res::fNavProject), &p) || !p.ReturnValue) return false;
		*out = p.ProjectedLocation;
		return true;
	}

	// True when it did its one-time work this frame (one heavy step per frame, see TickInner).
	static bool Step(UWorld* world)
	{
		if (world != g_World) Reset(world);
		if (!g_SysDone && Res::g_InstDone) { SetupSystem(world); return g_SysDone; }
		if (g_SysDone && !g_GeomDone) return GeomStep();
		if (g_SysDone && !g_LinksReady) return false;   // NavLinks places the saved links first
		if (g_SysDone && !g_RingDone) { PlaceRingInvoker(); return g_RingDone; }
		WatchRingBuild();
		return false;
	}

	// On a visit: a bot outside the ring's disc gets its own invoker (with the component's own
	// shipped radii, 30 m and 50 m), and gives it up again well inside. At most four changes a
	// second, because each one dirties tiles.
	static void Visit(Bot& b, bool live, ULONGLONG now)
	{
		if (!Cfg::OwnInvoker || !g_SysDone || !g_Sys || !live || !b.landed || now < g_NextInvokerOp) return;
		const float d = g_RingDone ? Match::Dist2D(b.loc, g_RingAt) : 1.0e9f;
		if (!b.invoker && d > g_RingR + 3000.0f)
		{
			UNavigationSystemV1_RegisterNavigationInvoker_Params p{ b.pawn, 3000.0f, 5000.0f };
			if (Mem::Call(g_Sys, Res::Fn(Res::fNavRegisterInvoker), &p)) { b.invoker = true; g_Invokers++; }
			g_NextInvokerOp = now + 250;
		}
		else if (b.invoker && d < g_RingR + 1000.0f)
		{
			UNavigationSystemV1_UnregisterNavigationInvoker_Params p{ b.pawn };
			if (Mem::Call(g_Sys, Res::Fn(Res::fNavUnregisterInvoker), &p)) { b.invoker = false; g_Invokers--; }
			g_NextInvokerOp = now + 250;
		}
	}
}

// ---------------------------------------------------------------------------------------------
// Climb: the switches. The retail dedicated server turned these on; the client build we run
// has no caller for any of them, and without them no bot climbs, on the ground or in the air.
// ---------------------------------------------------------------------------------------------
namespace Errand { static void ClimbTopped(Bot& b, ULONGLONG now); }
namespace TopLoot { static uint8_t CrateState(AActor* a); }

namespace Climb
{
	static UWorld* g_World = nullptr;
	static bool g_CvarDone = false;
	static ULONGLONG g_NextSettings = 0;
	static int g_Switched = 0, g_SwitchFailed = 0;
	static bool g_PatienceLogged = false;

	static void Step(UWorld* world, ULONGLONG now)
	{
		if (!Cfg::Climb) return;
		if (world != g_World) { g_World = world; g_CvarDone = false; g_NextSettings = 0; g_Switched = g_SwitchFailed = 0; }
		if (!g_CvarDone && KismetSystemLibrary)
		{
			// The character's own gate on looking for a climbable surface at an angle it cannot walk
			// up. Its help text says the default is 0 and nothing the game ships sets it.
			KismetSystemLibrary->ExecuteConsoleCommand(world, FString(L"igs.ClimbingSurfaceChecks 1"), nullptr);
			g_CvarDone = true;
			Logf("climbing: igs.ClimbingSurfaceChecks 1");
		}
		// USheikSavedSettings::bPerformAutoClimbInAir, which the auto climb in the air reads. It
		// stays off on a server even after ServerSetAutoClimb, and a player's own client can write
		// its preference over it, so it is checked again every 30 s.
		if (now >= g_NextSettings)
		{
			g_NextSettings = now + 30000;
			UObject* gi = (UObject*)world->OwningGameInstance;
			UObject* ss = nullptr;
			if (IsLive(gi) && Res::IsA(gi, Res::cSheikGameInstance) && Mem::Get(gi, Res::Off(Res::pSavedSettings), &ss) && IsLive(ss))
			{
				bool was = false, now2 = false;
				Mem::GetBit(ss, Res::Off(Res::pAutoClimbInAir), Res::Mask(Res::pAutoClimbInAir), &was);
				if (!was)
				{
					Mem::SetBit(ss, Res::Off(Res::pAutoClimbInAir), Res::Mask(Res::pAutoClimbInAir), true);
					Mem::GetBit(ss, Res::Off(Res::pAutoClimbInAir), Res::Mask(Res::pAutoClimbInAir), &now2);
					Logf("climbing: auto climb in the air was off in the saved settings - set, reads back %d", now2);
				}
			}
		}
	}

	// Once per bot: the controller's surface checks, the character's auto climb (a server RPC,
	// run here with FUNC_Net cleared), and the movement component's bUseAccelerationForPaths,
	// which the auto climb compares against.
	static void Visit(Bot& b)
	{
		if (!Cfg::Climb || b.climbReady) return;
		// A failure used to latch the bot for the whole match: one attempt per bot ever, so a bot whose
		// first call came back empty lost its climbs in silence, with no name on the line and no retry.
		// All three calls are made (the && chain used to skip the rest after the first failure, leaving
		// a bot with some of the three settings on), the failure names the bot and which call it was,
		// and it is tried again a few seconds later.
		const ULONGLONG now = GetTickCount64();
		if (b.climbNextTry && now < b.climbNextTry) return;
		ASheikAIController_EnableClimbSurfaceChecks_Params cp{ true };
		ASheikCharacter_ServerSetAutoClimb_Params ap{ true };
		const bool ok1 = Mem::Call(b.ctrl, Res::Fn(Res::fEnableClimbChecks), &cp);
		const bool ok2 = Mem::CallLocal(b.pawn, Res::Fn(Res::fServerSetAutoClimb), &ap);
		const bool ok3 = Mem::SetBit(b.move, Res::Off(Res::pUseAccelForPaths), Res::Mask(Res::pUseAccelForPaths), true);
		const bool ok = ok1 && ok2 && ok3;
		// The game's own stuck test lets go of a climbing bot after TrappedMinDuration_Climbing
		// (0.2 s as shipped) without progress toward its path, and the trapped branch then presses
		// climb again, which lets go. On a wall the path does not lead up, so that fired on almost
		// every climb in the first rig matches (0.5-1.5 m and down, at full stamina). The climb
		// drive works round what blocks it, so the game's patience is raised.
		float patience = 0.0f;
		const int pOff = Res::Off(Res::pTrappedClimbing);
		if (Mem::Get(b.ctrl, pOff, &patience) && !g_PatienceLogged) { g_PatienceLogged = true; Logf("climbing: the shipped climbing patience is %.2f s, set to %d s", patience, Cfg::ClimbPatienceSec); }
		const float want = (float)Cfg::ClimbPatienceSec;
		if (Cfg::ClimbPatienceSec > 0) Mem::Write((char*)b.ctrl + pOff, &want, sizeof(want));
		if (ok)
		{
			b.climbReady = true;
			g_Switched++;
			return;
		}
		g_SwitchFailed++;
		b.climbTries++;
		if (b.climbTries >= 5)
		{
			b.climbReady = true;   // five tries is enough: it is left without them for this match
			if (g_SwitchFailed <= 20) Logf("climbing: the climb switches FAILED on bot %d five times - it will not climb this match", b.pawn->InternalIndex);
			return;
		}
		b.climbNextTry = now + 3000;
		if (g_SwitchFailed <= 20)
			Logf("climbing: the climb switches FAILED on bot %d (call 1/2/3: %d/%d/%d, try %d) - trying again in 3 s",
				b.pawn->InternalIndex, ok1 ? 1 : 0, ok2 ? 1 : 0, ok3 ? 1 : 0, b.climbTries);
	}

	// The climb itself. Owner's rule: climb whenever possible, and nothing interrupts a climb
	// until the bot's feet are on a surface at the top. A climbing bot holds up at full speed; a
	// bot that stops gaining height works sideways and diagonally round what is above it (a
	// ledge that juts out), and one that still cannot get on stops being driven, so the game's
	// own stuck-climbing handling decides (it lets go and looks for another way).
	static const float kClimbSpeed = 550.0f;   // ClimbingMaxSpeed, read at runtime on the rig
	static const ULONGLONG kWindowMs = 2000;
	static const int kSideTries = 6;

	static int g_Starts = 0, g_Tops = 0, g_LetGo = 0, g_SideMoves = 0, g_GaveUp = 0, g_Released = 0;
	static int g_Presses = 0, g_Converted = 0, g_TopsAfterSide = 0;
	static float g_TopBest = 0.0f;
	static int g_TopLogs = 0;
	static ULONGLONG g_TopLogWindow = 0;

	// State changes, from SetState.
	static void OnEnter(Bot& b, State from, State to, ULONGLONG now)
	{
		if (to == State::Climbing && from != State::Climbing && from != State::Mantling)
		{
			g_Starts++;
			if (b.pressedAt && now - b.pressedAt < 1500) g_Converted++;
			b.climbAt = now; b.climbStartZ = b.loc.Z;
			b.windowAt = now; b.windowZ = b.loc.Z;
			b.sideTries = 0; b.sideMoves = 0; b.sideUntil = 0; b.climbGaveUp = false;
			b.gaveUpAt = 0;
			// The wall the press was made at, so the drive presses into it from the first frame (the
			// game's climb condition wants acceleration into the surface). Cleared when the press is
			// not recent: an auto climb in the air, or a bounce that ended against a wall.
			b.face = (b.pressedAt && now - b.pressedAt < 1500 && b.grabNormal.X * b.grabNormal.X + b.grabNormal.Y * b.grabNormal.Y > 0.01f)
				? b.grabNormal : FVector();
		}
		const bool wasWall = from == State::Climbing || from == State::Mantling;
		const bool nowWall = to == State::Climbing || to == State::Mantling;
		const bool onFeet = to == State::Free || to == State::Errand || to == State::Grabbing || to == State::Retreat;
		if (nowWall) { b.climbPending = false; return; }
		// A climb is judged when the feet are next down: the climb dash and the ledge-up throw a bot
		// up over the edge, and it lands on the roof a moment later. Higher than it started is a top.
		if (wasWall && !onFeet) { b.climbPending = true; return; }
		if (!wasWall && !(b.climbPending && onFeet)) return;
		b.climbPending = false;
		const float gained = b.loc.Z - b.climbStartZ;
		if (gained > 200.0f)
		{
			g_Tops++;
			if (b.sideMoves) g_TopsAfterSide++;
			if (gained > g_TopBest) g_TopBest = gained;
			if (gained > 2000.0f) { b.topZ = b.loc.Z; b.topAt = now; }
			if (gained > 1500.0f) b.wantTopLoot = true;
			if (now - g_TopLogWindow > 60000) { g_TopLogWindow = now; g_TopLogs = 0; }
			if (g_TopLogs++ < 10)
				Logf("climb top: a bot's feet are down at (%.0f, %.0f, %.0f) after %.1f m of wall in %.1f s, %d side move(s)",
					b.loc.X, b.loc.Y, b.loc.Z, gained / 100.0f, (now - b.climbAt) / 1000.0, b.sideMoves);
			Errand::ClimbTopped(b, now);
		}
		else
		{
			g_LetGo++;
			if (now - g_TopLogWindow > 60000) { g_TopLogWindow = now; g_TopLogs = 0; }
			if (g_TopLogs++ < 10)
				Logf("climb ended without a top: feet down %.1f m from where it started, %.1f s on the wall, %d side move(s)%s, stamina %.0f",
					gained / 100.0f, (b.lastOnWall - b.climbAt) / 1000.0, b.sideMoves, b.climbGaveUp ? ", gave up" : "",
					((AIGCharacter*)b.pawn)->Stamina);
		}
	}

	// The entry, on a visit. A climb is taken whenever the game offers one: the character can take
	// the climb input and there is a climbable surface in front of it. That is the whole test, and
	// the game's own surface check is the gate: a bot has to be facing the surface, so a wall it is
	// only walking past does not press, while one it walks, runs or is knocked into it climbs at
	// once, at any speed, standing or moving, on an errand or not. It holds in the air too (Falling:
	// a jump, a fall, a bounce): the game's own grab in the air is switched on, and where the button
	// is offered but the grab has not happened by itself, this presses it. The cannon's flight is
	// left alone (the launch is aimed at a loot place). The press is the game's own climb button
	// (the one the shipped trapped branch and path handler make) and it leans into the wall for a
	// moment, which the climb condition needs (acceleration into the surface). The press toggles,
	// so it is never made at a bot that is on a wall or was on one in the last second, and a wall
	// it had to let go of is left alone for a while.
	static void Entry(Bot& b, ULONGLONG now)
	{
		const bool air = b.state == State::Falling;
		if (!Cfg::Climb || (b.state != State::Free && !air) || !b.climbReady) return;
		if (now - b.pressedAt < 1500 || now - b.lastOnWall < 1000) return;
		// A wall it just had to let go of is left alone for a while, so it does not climb it again
		// at once and loop.
		if (now < b.noClimbUntil && Match::Dist3D(b.loc, b.noClimb) < 500.0f) return;

		UIGCharacterMovementComponent_CanProcessClimbingInput_Params cp{};
		if (!Mem::Call(b.move, Res::Fn(Res::fCanProcessClimbInput), &cp) || !cp.ReturnValue) return;
		AIGCharacter_CheckForClimbableSurface_Params hp{};
		if (!Mem::Call(b.pawn, Res::Fn(Res::fCheckClimbable), &hp) || !hp.ReturnValue.bBlockingHit) return;

		ASheikAICharacterController_PressInputEvent_Params pp{};
		pp.InputEventTrack = EMoveTrack::MoveTrack4; pp.TimeToPress = 0.1f;
		if (!Mem::Call(b.ctrl, Res::Fn(Res::fPressInputEvent), &pp)) return;
		b.pressedAt = now;
		b.grabUntil = now + 300;
		b.grabNormal = FVector(hp.ReturnValue.ImpactNormal.X, hp.ReturnValue.ImpactNormal.Y, 0.0f);
		SB_MARK(b, "a climb press at a wall");
		g_Presses++;
	}

	// On a visit, for a climbing bot: its path following keeps steering toward the next point of
	// a path that runs along the ground, which pulls it away from the wall, so it is stopped for
	// the climb. And the climb trace, for the first climbs of a match.
	static int g_TraceLines = 0, g_PathStops = 0;
	static void ClimbVisit(Bot& b, ULONGLONG now)
	{
		if (b.state != State::Climbing && b.state != State::Mantling) return;
		AAIController_GetMoveStatus_Params ms{};
		const bool moving = Mem::Call(b.ctrl, Res::Fn(Res::fGetMoveStatus), &ms) && ms.ReturnValue == EPathFollowingStatus::Moving;
		if (Cfg::ClimbStopPath && moving && Mem::Call(b.ctrl, Res::Fn(Res::fStopMovement), nullptr)) { g_PathStops++; SB_MARK(b, "its path stopped on a wall"); }
		if (Cfg::ClimbTrace && g_TraceLines < 400)
		{
			g_TraceLines++;
			Logf("climb trace: bot %d at %.1f s, (%.0f, %.0f, %.0f), up %.0f, %s mode %d/%d, path %s, face (%.2f, %.2f), stamina %.0f%s",
				b.pawn->InternalIndex, (now - b.climbAt) / 1000.0, b.loc.X, b.loc.Y, b.loc.Z, b.vel.Z, kStateName[(int)b.state], b.mode, b.custom,
				moving ? "moving" : "idle", b.face.X, b.face.Y, ((AIGCharacter*)b.pawn)->Stamina, now < b.sideUntil ? ", going sideways" : "");
		}
	}

	// Every frame, for a bot in the Grabbing state: lean into the wall it was pressed at.
	static void Lean(Bot& b)
	{
		const FVector& n = b.grabNormal;
		if (n.X * n.X + n.Y * n.Y > 0.01f) Bots::Input(b, FVector(-n.X, -n.Y, 0.0f));
	}

	// The ground straight below, for a bot about to let go of a wall: land it can walk away from.
	static bool LandBelow(const FVector& at, FVector* ground)
	{
		if (!KismetSystemLibrary) return false;
		FHitResult hit;
		TArray<AActor*> ignore;
		if (!KismetSystemLibrary->LineTraceSingle((UObject*)Bots::g_World, FVector(at.X, at.Y, at.Z - 100.0f), FVector(at.X, at.Y, at.Z - 2300.0f),
			ETraceTypeQuery::TraceTypeQuery1, false, ignore, EDrawDebugTrace::None, &hit, true, FLinearColor(1, 0, 0, 1), FLinearColor(0, 1, 0, 1), 0.0f)) return false;
		if (!hit.bBlockingHit || hit.ImpactPoint.Z <= Match::kLandMinZ) return false;
		*ground = hit.ImpactPoint;
		return true;
	}

	// Every frame, for a bot in the Climbing or Mantling state, and only for those.
	static void Drive(Bot& b, ULONGLONG now)
	{
		if (!Cfg::Climb) return;
		if (b.state == State::Climbing)
		{
			b.lastOnWall = now;
			FVector n;
			if (Mem::Get(b.move, Res::Off(Res::pClimbNormal), &n) && n.X * n.X + n.Y * n.Y > 0.01f)
				b.face = n;   // live during the climb, gone in the frames after it: keep the last good one
			if (b.climbGaveUp)
			{
				// Nothing worked on this wall: the side moves are exhausted and there is no way on from
				// here. Holding on costs stamina and the game can leave the bot hanging for minutes, so
				// after a short grace it lets go on purpose. Only when the whole climb gained almost
				// nothing (a slow but real climb is left alone) and there is land below within a drop it
				// walks away from, with fall damage off for the fall, the way a rescue does. The climb
				// button toggles, so a press releases it.
				if (!b.gaveUpAt) b.gaveUpAt = now;
				if (now - b.gaveUpAt > 3000 && b.loc.Z - b.climbStartZ < 150.0f)
				{
					FVector g;
					if (LandBelow(b.loc, &g) && b.loc.Z - g.Z < 2000.0f)
					{
						ASheikAICharacterController_ToggleFallDamageEnabled_Params fp{ false };
						Mem::Call(b.ctrl, Res::Fn(Res::fToggleFallDamage), &fp);
						b.fallDamageOff = true; b.fallDamageOffAt = now;
						ASheikAICharacterController_PressInputEvent_Params pp{};
						pp.InputEventTrack = EMoveTrack::MoveTrack4; pp.TimeToPress = 0.1f;
						if (Mem::Call(b.ctrl, Res::Fn(Res::fPressInputEvent), &pp))
						{
							b.noClimb = b.loc; b.noClimbUntil = now + 30000;
							b.gaveUpAt = 0;
							SB_MARK(b, "let go of a wall it could not get onto");
							g_Released++;
						}
					}
				}
				return;
			}

			// Progress means at least half of climb speed. "Any movement" is wrong: a bot crawling
			// at 1 m/s against 5.5 never looks blocked and never tries the way round.
			if (now >= b.sideUntil && now - b.windowAt >= kWindowMs)
			{
				const float gained = b.loc.Z - b.windowZ;
				if (gained >= 0.5f * kClimbSpeed * (kWindowMs / 1000.0f))
					b.sideTries = 0;   // climbing well again: the next overhang gets every try
				else if (b.sideTries < kSideTries)
				{
					// Alternate left and right, each run longer than the last, so the second run
					// crosses back past the start and searches the other side further out.
					const ULONGLONG len = 1200ULL * (ULONGLONG)(1 + b.sideTries);
					b.sideUntil = now + len;
					b.sideTries++; b.sideMoves++; g_SideMoves++;
				}
				else
				{
					b.climbGaveUp = true; g_GaveUp++;
					return;
				}
				b.windowAt = now; b.windowZ = b.loc.Z;
			}

			const FVector f = b.face;
			if (now < b.sideUntil)
			{
				// Along the wall (the normal turned a quarter in the floor plane), and up as well,
				// so a bot under a ledge goes diagonally round it.
				const float side = (b.sideTries % 2) ? 1.0f : -1.0f;
				Bots::Input(b, FVector(-f.Y * side - f.X * 0.2f, f.X * side - f.Y * 0.2f, 0.6f));
			}
			else if (b.hasWaypoint)
			{
				// Toward this stage's ledge as well as up: the part of the way to it that runs along
				// the wall, a third of the input at most.
				const FVector t(-f.Y, f.X, 0.0f);
				const float along = (b.waypoint.X - b.loc.X) * t.X + (b.waypoint.Y - b.loc.Y) * t.Y;
				const float side = along > 150.0f ? 0.35f : along < -150.0f ? -0.35f : 0.0f;
				Bots::Input(b, FVector(t.X * side - f.X * 0.2f, t.Y * side - f.Y * 0.2f, 1.0f));
			}
			else
				Bots::Input(b, FVector(-f.X * 0.2f, -f.Y * 0.2f, 1.0f));   // full up, only enough into the wall to stay on it
			return;
		}
		if (b.state == State::Mantling && b.mode == kModeFalling)
		{
			// Over the top in the air: on toward the wall's face and a little up until the feet are
			// down. The game's own ledge-up (a custom mode) needs nothing from us.
			const FVector f = b.face;
			if (f.X * f.X + f.Y * f.Y > 0.01f) Bots::Input(b, FVector(-f.X, -f.Y, 0.3f));
		}
	}
}

// ---------------------------------------------------------------------------------------------
// Water: where the water kills. The map's BP_WaterKillPlane actors (twelve of them, a scaled plane
// each, lying at z -1400 with a collider that forces a fall on it) are the only thing that kills in
// the sea: the world's own KillZ is -2500 and the ocean surface is -1200. Their line is read once at
// map start, so every rule below uses the game's own lethal line instead of a guessed depth. Water
// whose bed is above the line is safe, keeps its walk mesh, and bots may wade and path through it.
// ---------------------------------------------------------------------------------------------
namespace Water
{
	// A kill plane is a scaled engine plane (a kilometre across) lying flat at z -1400, with the
	// collider that forces a fall on it: a body that reaches the plane dies at once. So the model
	// is a line, not a box, and what matters is how far below the ocean surface (-1200) it sits.
	static bool g_Read = false;
	static bool g_Known = false;
	static float g_PlaneZ = -1400.0f;    // the line a body must not reach (and where the walk mesh stops)
	static int g_Count = 0;

	static bool Known() { return g_Known; }
	static float TopZ() { return g_PlaneZ; }

	// A part of a body at this point is touching the plane. up = how far above the plane the body
	// reaches: a bot on its feet stands on the ground, a swimming bot's feet are about 130 cm under
	// its middle.
	static bool Below(const FVector& p, float up) { return g_Known && p.Z <= g_PlaneZ + up; }
	// A bot standing on this ground point is in no danger from the water.
	static bool SafeGround(const FVector& g) { return g_Known ? !Below(g, 30.0f) : (g.Z > Match::kLandMinZ); }
	// A bot (its middle at this point) is going under far enough to reach the plane.
	static bool InDanger(const FVector& p) { return g_Known && Below(p, 130.0f); }

	// Once, after the object lap: where the kill planes are. Anything that is not below the land
	// line is not a water plane and is left out.
	static void Step()
	{
		if (g_Read || !Res::g_InstDone || !KismetSystemLibrary) return;
		if (!Res::Cls(Res::cWaterKill))
		{
			if (Res::g_Ready) { g_Read = true; Logf("water: the BP_WaterKillPlane class was not read from the game - the fixed water lines stay (mesh below -1050, land above -1000, sea rescue below -900)"); }
			return;
		}
		g_Read = true;
		float shallowest = -1.0e9f;
		int n = 0;
		for (UObject* o : Res::g_KillPlanes)
		{
			if (!IsLiveActor((AActor*)o)) continue;
			USceneComponent* root = ((AActor*)o)->RootComponent;
			if (!root) continue;
			const FVector at = root->RelativeLocation;
			if (at.Z > Match::kLandMinZ) continue;   // not under the water: not a kill plane
			if (n == 0 || at.Z > shallowest) shallowest = at.Z;
			n++;
			if (n <= 16)
				Logf("water: kill plane %d at (%.0f, %.0f, %.0f)", n, at.X, at.Y, at.Z);
		}
		// The water collider's own fields, from the first plane (kill on contact, the forced fall
		// that pulls a body down through the plane, and the shore bounce the shipped game has).
		char f[240] = "its components could not be read";
		if (!Res::g_KillPlanes.empty() && IsLiveActor((AActor*)Res::g_KillPlanes[0]))
		{
			USceneComponent* root = ((AActor*)Res::g_KillPlanes[0])->RootComponent;
			if (root && Res::IsA(root, Res::cWaterCollision))
			{
				uint8_t killOn = 0, bounce = 0; float arc = 0, shore = 0, minBounce = 0; FVector fall;
				Mem::Get(root, 0xB0, &killOn); Mem::Get(root, 0xB4, &fall); Mem::Get(root, 0xC8, &bounce);
				Mem::Get(root, 0xCC, &arc); Mem::Get(root, 0xD0, &shore); Mem::Get(root, 0xD4, &minBounce);
				_snprintf_s(f, sizeof(f), _TRUNCATE, "kill on contact %d, forced fall (%.0f, %.0f, %.0f), auto bounce to land %d arc %.0f shore offset %.0f min bounce %.0f",
					killOn ? 1 : 0, fall.X, fall.Y, fall.Z, bounce ? 1 : 0, arc, shore, minBounce);
			}
		}
		if (n)
		{
			g_Known = true; g_Count = n; g_PlaneZ = shallowest;
			Logf("water: %d kill plane(s), the shallowest at z %.0f: a body that reaches it dies, so water whose bed is above it is safe and keeps its walk mesh (the mesh stops at the same line); the collider: %s", n, g_PlaneZ, f);
		}
		else
			Logf("water: no kill plane found - the fixed water lines stay (mesh below -1050, land above -1000, sea rescue below -900)");
	}
}

// ---------------------------------------------------------------------------------------------
// Safety: no bot drowns because of where it was put or where it walked.
//
// The water kills on contact (kill planes at Z -1400, sea surface -1200): there is no second
// chance and nothing to learn from, so these rules act before contact. The only water death
// allowed is a bot a fighter has just knocked in; that is a real loss in a fight.
// ---------------------------------------------------------------------------------------------
namespace Safety
{
	static const float kSaveZ = -900.0f;   // a falling bot this low with no land under it is about to be in the sea
	static int g_Guards = 0, g_Saves = 0, g_DeckReturns = 0, g_Teleports = 0, g_Refused = 0;
	static int g_FlightMoved = 0, g_FlightRemoved = 0, g_WallReleased = 0, g_WallMoved = 0, g_IdleRemoved = 0;
	static int g_Logs = 0;
	static ULONGLONG g_LogWindow = 0;
	static FVector g_RingLand;
	static bool g_HasRingLand = false;
	static UWorld* g_World = nullptr;

	static bool Trace(const FVector& from, const FVector& to, FHitResult* hit)
	{
		if (!KismetSystemLibrary) return false;
		TArray<AActor*> ignore;
		return KismetSystemLibrary->LineTraceSingle((UObject*)Bots::g_World, from, to, ETraceTypeQuery::TraceTypeQuery1, false, ignore,
			EDrawDebugTrace::None, hit, true, FLinearColor(1, 0, 0, 1), FLinearColor(0, 1, 0, 1), 0.0f) && hit->bBlockingHit;
	}

	// The ground under a point, down to below the sea floor. False if nothing is there at all.
	static bool GroundUnder(const FVector& at, float above, FVector* ground)
	{
		FHitResult hit;
		if (!Trace(FVector(at.X, at.Y, at.Z + above), FVector(at.X, at.Y, -1500.0f), &hit)) return false;
		*ground = FVector(hit.ImpactPoint.X, hit.ImpactPoint.Y, hit.ImpactPoint.Z);
		return true;
	}

	static bool IsLand(const FVector& ground) { return ground.Z > Match::kLandMinZ; }

	static void Note(const char* fmt, ...)
	{
		const ULONGLONG now = GetTickCount64();
		if (now - g_LogWindow > 60000) { g_LogWindow = now; g_Logs = 0; }
		if (g_Logs++ >= 20) return;
		char buf[400];
		va_list ap; va_start(ap, fmt); _vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap); va_end(ap);
		Logf("%s", buf);
	}

	// The one way a bot is ever moved. The destination must have ground under it (land, or the
	// barge deck when deckOk), fall damage goes off first (the engine counts the whole drop from
	// where the bot was as one fall, so a rescue could kill the bot it saves), and the bot's
	// current move is stopped so its tree plans again from the new place.
	static bool Teleport(Bot& b, const FVector& dest, const char* why, bool deckOk, ULONGLONG now)
	{
		FVector ground;
		// Land, the deck, or (with the kill volumes read) water shallow enough not to reach them,
		// which is safe and walkable now.
		const bool ok = GroundUnder(dest, 300.0f, &ground) && fabsf(ground.Z - dest.Z) < 1000.0f
			&& (IsLand(ground) || (deckOk && ground.Z > Match::kBotWaterZ) || Water::SafeGround(ground));
		if (!ok)
		{
			g_Refused++;
			Note("teleport refused (%s): no land under (%.0f, %.0f, %.0f)", why, dest.X, dest.Y, dest.Z);
			return false;
		}
		// Land alone is not enough: a beach or a slope the walk mesh does not cover leaves the bot
		// standing with no path anywhere. The destination must be on the walk mesh (the barge deck
		// is the one exception, because it is not part of the island mesh).
		if (!deckOk)
		{
			FVector m;
			if (!Nav::Project(FVector(ground.X, ground.Y, ground.Z + 100.0f), &m)
				|| Match::Dist2D(m, ground) > 300.0f || fabsf(m.Z - ground.Z) > 200.0f)
			{
				g_Refused++;
				Note("teleport refused (%s): no walk mesh at (%.0f, %.0f, %.0f)", why, ground.X, ground.Y, ground.Z);
				return false;
			}
			ground = m;
		}
		ASheikAICharacterController_ToggleFallDamageEnabled_Params fp{ false };
		Mem::Call(b.ctrl, Res::Fn(Res::fToggleFallDamage), &fp);
		b.fallDamageOff = true;
		AActor_K2_TeleportTo_Params tp{};
		tp.DestRotation = b.pawn->RootComponent ? b.pawn->RootComponent->RelativeRotation : FRotator();
		// The engine refuses a spot something already fills (another bot, a prop): a few spots
		// round it, each with land under it, before giving up.
		static const float kNudge[][2] = { { 0, 0 }, { 250, 0 }, { -250, 0 }, { 0, 250 }, { 0, -250 } };
		bool placed = false;
		for (const auto& d : kNudge)
		{
			FVector g2 = ground;
			if (d[0] != 0 || d[1] != 0)
			{
				if (!GroundUnder(FVector(ground.X + d[0], ground.Y + d[1], ground.Z), 300.0f, &g2) || fabsf(g2.Z - ground.Z) > 300.0f) continue;
				if (!IsLand(g2) && !Water::SafeGround(g2)) continue;
			}
			tp.DestLocation = FVector(g2.X, g2.Y, g2.Z + 120.0f);
			if (Mem::Call(b.pawn, Res::Fn(Res::fTeleportTo), &tp) && tp.ReturnValue) { placed = true; ground = g2; break; }
		}
		if (!placed)
		{
			g_Refused++;
			Note("teleport (%s) was refused by the engine at (%.0f, %.0f, %.0f)", why, ground.X, ground.Y, ground.Z);
			return false;
		}
		Mem::Call(b.ctrl, Res::Fn(Res::fStopMovement), nullptr);
		// The tree's running move task would be left with no move (and mark the bot trapped): the
		// tree starts again from where the bot now is, as it does when an errand ends.
		if (!b.errand)
			if (UObject* br = (UObject*)((AAIController*)b.ctrl)->BrainComponent)
				if (IsLive(br)) Mem::Call(br, Res::Fn(Res::fRestartLogic), nullptr);
		SB_MARK(b, "moved (teleport)");
		b.movedAt = now;
		b.retreatUntil = 0; b.grabUntil = 0;
		g_Teleports++;
		if (!deckOk) b.safetyMoves++;   // the deck returns before the launch do not count
		Note("moved a bot (%s) from (%.0f, %.0f, %.0f) to (%.0f, %.0f, %.0f)", why, b.loc.X, b.loc.Y, b.loc.Z, ground.X, ground.Y, ground.Z + 120.0f);
		return true;
	}

	// Land near the ring centre, found once per match: the fallback destination for a bot with no
	// land of its own yet.
	static bool RingLand(FVector* out)
	{
		if (Bots::g_World != g_World) { g_World = Bots::g_World; g_HasRingLand = false; }
		if (g_HasRingLand) { *out = g_RingLand; return true; }
		FVector c; float r;
		if (!Match::FirstRing(&c, &r)) return false;
		for (int ring = 0; ring < 3 && !g_HasRingLand; ring++)
			for (int k = 0; k < (ring ? 8 : 1) && !g_HasRingLand; k++)
			{
				const float a = k * 0.785398f, d = r * 0.25f * ring;
				FVector g;
				if (GroundUnder(FVector(c.X + cosf(a) * d, c.Y + sinf(a) * d, 15000.0f), 0.0f, &g) && IsLand(g))
				{
					g_RingLand = g; g_HasRingLand = true;
				}
			}
		if (g_HasRingLand) *out = g_RingLand;
		return g_HasRingLand;
	}

	static bool InlandDestination(const Bot& b, FVector* out);   // Rescue's destination (defined with Rescue)
	static bool ClearOfPlayers(const FVector& at);                // 50 m from every player (defined with Rescue)
	static bool TryCrossing(Bot& b, ULONGLONG now);               // a crossing errand toward its goal (defined with Errand)

	// A bot that was just hit is in a fight; a fighter knocking it into the sea is a real loss.
	static bool Knocked(const Bot& b, ULONGLONG now) { return b.hitAt && now - b.hitAt < 4000; }

	// Every frame, any state: the last moment before the sea. A bot on its feet is on ground (the
	// water guard keeps it from walking in); a swimming bot is in water now; a falling bot low
	// down with no land under it is about to be.
	static void FrameCheck(Bot& b, bool live, ULONGLONG now)
	{
		if (!Cfg::Safety || !live || Bots::OnFeet(b.mode) || now - b.movedAt < 1000) return;
		const bool swimming = b.mode == kModeSwimming;
		if (!swimming && (b.loc.Z >= kSaveZ || b.vel.Z > 0.0f)) return;
		if (Knocked(b, now)) return;
		if (!swimming)
		{
			if (now - b.waterCheckAt < 100) return;   // one trace a tenth of a second at most
			b.waterCheckAt = now;
			FVector g;
			// Only water that reaches the kill plane is dangerous: a bot falling into the shallows
			// lands and walks out, and is left alone. Nothing under it at all, down at the water:
			// open sea with no kill plane under it, where the water holds a body up forever (live
			// a live server 2026-11-07: a bot by the barge at z -1248 for the whole match).
			const bool ground = GroundUnder(b.loc, 0.0f, &g);
			if (ground ? Water::SafeGround(g) : b.loc.Z > Match::kBotWaterZ) return;
		}
		else if (Water::Known())
		{
			// Swimming: danger only where the water reaches the plane, at the bot or under it.
			FVector g;
			if (!Water::InDanger(b.loc) && !(GroundUnder(b.loc, 0.0f, &g) && !Water::SafeGround(g))) return;
		}
		FVector dest;
		if (!b.landed && !b.launched && g_HasDeck) { if (Teleport(b, g_Deck, "fell off the barge", true, now)) g_DeckReturns++; return; }
		// Its last land, unless that put it back in the sea within the minute, or a player is
		// standing on it: then a destination chosen to keep clear of players.
		const bool again = b.seaSaveAt && now - b.seaSaveAt < 60000;
		if (b.hasLand && !again && ClearOfPlayers(b.lastLand)) dest = b.lastLand;
		else if (!InlandDestination(b, &dest)) return;
		if (Teleport(b, dest, swimming ? "in the water" : again ? "in the sea again, moved inland" : "about to land in the sea", false, now))
		{
			g_Saves++;
			b.seaSaveAt = now;
		}
	}

	// A bot that has never stood on the island and has not moved 3 m for 45 s of the match: in the
	// water past the kill planes, or caught somewhere in its cannon flight. No other rule here reaches
	// it (the stuck and storm rescues wait for it to land), the storm never takes it, and its team
	// stays in the match: live a live server 2026-11-07, one sat in the water by the barge for the
	// whole match, was the last enemy team, and won it over two players. It is moved inland once;
	// still stuck 30 s later (or with nowhere to go), it is removed.
	static void StuckFlight(Bot& b, ULONGLONG now)
	{
		if (!b.flightAt || Match::Dist3D(b.loc, b.flightSpot) > 300.0f) { b.flightSpot = b.loc; b.flightAt = now; return; }
		const ULONGLONG still = now - b.flightAt;
		if (!b.flightMoved)
		{
			if (still < 45000) return;
			b.flightMoved = true;
			FVector dest;
			if (InlandDestination(b, &dest) && Teleport(b, dest, "stuck since the launch", false, now)) { g_FlightMoved++; b.flightAt = 0; return; }
			b.flightAt = now;   // the removal gets its own wait
			return;
		}
		if (b.flightRemoved || still < 30000) return;
		b.flightRemoved = true;
		g_FlightRemoved++;
		Logf("removed a bot stuck since the launch at (%.0f, %.0f, %.0f), mode %d/%d - moving it inland did not get it onto the island",
			b.loc.X, b.loc.Y, b.loc.Z, (int)b.mode, (int)b.custom);
		Host::RemoveStuckBot(b.pawn);
	}

	// A bot hanging on a wall that has not moved 3 m in 20 s. The climb's own give-up lets go only
	// low on the wall with land close below, so a bot stuck higher up, or over a longer drop, hangs
	// on: in the storm it dies there, but at the end it is a team nobody can reach (live a live server
	// 2026-11-08: the last two bots "climbing" for minutes, the last player alone on the ground).
	// It lets go (the climb button toggles, fall damage off for the drop) and leaves that wall alone
	// for 30 s; still on a wall 8 s later, it is moved to land.
	static void StuckOnWall(Bot& b, ULONGLONG now)
	{
		if (b.state != State::Climbing && b.state != State::Mantling) { b.wallAt = 0; b.wallReleasedAt = 0; return; }
		if (!b.wallAt || Match::Dist3D(b.loc, b.wallSpot) > 300.0f) { b.wallSpot = b.loc; b.wallAt = now; return; }
		if (b.wallReleasedAt)
		{
			if (now - b.wallReleasedAt < 8000) return;
			FVector dest;
			if (InlandDestination(b, &dest) && Teleport(b, dest, "stuck on a wall", false, now))
			{
				g_WallMoved++;
				b.wallAt = 0; b.wallReleasedAt = 0;
			}
			else b.wallReleasedAt = now;   // nowhere to go yet: try again in 8 s
			return;
		}
		if (now - b.wallAt < 20000) return;
		// The same wall again and again: it lets go, waits out the 30 s, and climbs straight back up
		// (live a live server 2026-11-08: one bot let go of one wall ten times). The third time at the
		// same spot (within 10 m) it is moved to land instead.
		if (b.wallLetGos > 0 && Match::Dist3D(b.loc, b.wallLetGoSpot) <= 1000.0f) b.wallLetGos++;
		else { b.wallLetGos = 1; b.wallLetGoSpot = b.loc; }
		if (b.wallLetGos >= 3)
		{
			FVector dest;
			if (InlandDestination(b, &dest) && Teleport(b, dest, "back on the same wall a third time", false, now))
			{
				g_WallMoved++;
				b.wallAt = 0; b.wallReleasedAt = 0; b.wallLetGos = 0;
				return;
			}
			// Nowhere to go yet: let go as usual below, and try again the next time.
		}
		ASheikAICharacterController_ToggleFallDamageEnabled_Params fp{ false };
		Mem::Call(b.ctrl, Res::Fn(Res::fToggleFallDamage), &fp);
		b.fallDamageOff = true; b.fallDamageOffAt = now;
		ASheikAICharacterController_PressInputEvent_Params pp{};
		pp.InputEventTrack = EMoveTrack::MoveTrack4; pp.TimeToPress = 0.1f;
		Mem::Call(b.ctrl, Res::Fn(Res::fPressInputEvent), &pp);
		b.noClimb = b.loc; b.noClimbUntil = now + 30000;
		b.wallReleasedAt = now;
		g_WallReleased++;
		SB_MARK(b, "let go of a wall it hung on for 20 s");
		Note("a bot hung still on a wall for %.0f s at (%.0f, %.0f, %.0f), %s - it lets go",
			(now - b.wallAt) / 1000.0, b.loc.X, b.loc.Y, b.loc.Z, kStateName[(int)b.state]);
	}

	// A bot that has done nothing all match: on the island for 4 min, no loot, not hit since it
	// landed (or for 3 min), and moved by the safety rules 3 times or more. It cannot play, and it
	// can still win: a live match (2026-11-13), a bot took no loot, was
	// last hit 865 s before the end, was moved 7 times (stuck since the launch, the storm, "has not
	// moved 5 m in 45 s"), and stood inside the final circle when it closed; its team won over the
	// last two players. The last-team hunt never started: the other human team went out only 34 s
	// before the end, and the hunt waits 60 s. This one does not wait for the endgame.
	// A bot on a team with a player is left alone (a teammate is not ours to take away).
	static const ULONGLONG kIdleLandedMs = 240000, kIdleHitMs = 180000;
	static const int kIdleMoves = 3;
	static void IdleAllMatch(Bot& b, ULONGLONG now)
	{
		if (b.idleRemoved || !b.landedAt || now - b.landedAt < kIdleLandedMs) return;
		if (b.lootGains > 0 || b.safetyMoves < kIdleMoves) return;
		if (b.hitAt && b.hitAt >= b.landedAt && now - b.hitAt < kIdleHitMs) return;
		for (const Bots::Player& p : Bots::g_Players)
			if (Host::SameTeam(b.pawn, p.pawn)) return;
		b.idleRemoved = true;
		g_IdleRemoved++;
		Logf("removed a bot that did nothing all match at (%.0f, %.0f, %.0f): %.0f s on the island, 0 loot, moved %d time(s) by the safety rules, last hit %s",
			b.loc.X, b.loc.Y, b.loc.Z, (now - b.landedAt) / 1000.0, b.safetyMoves,
			b.hitAt && b.hitAt >= b.landedAt ? "after landing, over 3 min ago" : "never since landing");
		Host::RemoveStuckBot(b.pawn);
	}

	// On a visit.
	static void Visit(Bot& b, bool live, ULONGLONG now)
	{
		// Who was just hit (health went down since the last visit), or is down.
		if (((AIGCharacter*)b.pawn)->bIsDBNO) b.downedAt = now;
		const float hp = ((AIGCharacter*)b.pawn)->Health;
		if (b.lastHealth >= 0.0f && hp < b.lastHealth - 1.0f) b.hitAt = now;
		b.lastHealth = hp;

		// Before the launch the barge deck is the only place a bot belongs.
		if (!live)
		{
			if (b.loc.Z < Match::kBotWaterZ && g_HasDeck && now - b.movedAt > 1000 && Teleport(b, g_Deck, "in the water before the launch", true, now))
				g_DeckReturns++;
			return;
		}
		if (!b.landed) StuckFlight(b, now);
		else { StuckOnWall(b, now); IdleAllMatch(b, now); }

		if (Bots::OnFeet(b.mode))
		{
			// Where it can be put back safely. With the kill volumes read, wading in the shallows
			// counts (that water is safe now); before that, the old height test (the location is the
			// capsule's centre, about 1 m above the feet, so a bot in the shallows is not on land).
			const bool safeHere = Water::Known() ? !Water::InDanger(b.loc) : (b.loc.Z > Match::kLandMinZ + 250.0f);
			if (safeHere) { b.lastLand = b.loc; b.hasLand = true; }
			if (b.fallDamageOff && now - b.movedAt > 3000 && now - b.fallDamageOffAt > 3000 && b.errand != 3)
			{
				ASheikAICharacterController_ToggleFallDamageEnabled_Params fp{ true };
				if (Mem::Call(b.ctrl, Res::Fn(Res::fToggleFallDamage), &fp)) b.fallDamageOff = false;
			}
		}

		// The water guard: a walking bot looks at the ground 4 m along the way it is really
		// going. Water there, and it stops and backs off for half a second. This asks where the
		// bot is going, not which water bodies exist, so every water that kills is covered.
		if (!Cfg::Safety || b.state != State::Free) return;
		const float sp = sqrtf(b.vel.X * b.vel.X + b.vel.Y * b.vel.Y);
		if (sp < 150.0f) return;
		// With no walk mesh in the water (NavLinks' Null-area modifier), a bot following its path on
		// the mesh is never led into it, and a path over a deck or off an edge by a drop link (which
		// lands on land) looks like "water ahead" from the deck. The guard is for bots off their path.
		if (Nav::g_NoWater && Nav::GameOnMesh(b.loc))
		{
			AAIController_GetMoveStatus_Params ms{};
			if (Mem::Call(b.ctrl, Res::Fn(Res::fGetMoveStatus), &ms) && ms.ReturnValue == EPathFollowingStatus::Moving) return;
		}
		const FVector dir(b.vel.X / sp, b.vel.Y / sp, 0.0f);
		FVector ground;
		// The guard is for water that kills: a kill volume under the ground ahead, or nothing to
		// stand on at all. Shallow water above the volumes is safe and is not guarded.
		const bool safeAhead = GroundUnder(FVector(b.loc.X + dir.X * 400.0f, b.loc.Y + dir.Y * 400.0f, b.loc.Z), 200.0f, &ground) && Water::SafeGround(ground);
		if (safeAhead) return;
		Mem::Call(b.ctrl, Res::Fn(Res::fStopMovement), nullptr);
		b.retreatDir = FVector(-dir.X, -dir.Y, 0.0f);
		b.retreatUntil = now + 500;
		SB_MARK(b, "the water guard stopped it");
		g_Guards++;
		// Walking at the water again and again: it wants to be over there. A springboard that
		// crosses, if one lands nearer where it is going.
		if (now - b.guardWindowAt > 30000) { b.guardWindowAt = now; b.guardStops = 0; }
		if (++b.guardStops >= 3 && TryCrossing(b, now)) b.guardStops = 0;
	}
}

// ---------------------------------------------------------------------------------------------
// Launch: the cannon throws each bot at loot inside the ring.
//
// Bots fire the barge cannon through the shipped BTT_LaunchCannon, which asks the AI manager's
// native RequestLaunchTarget() where to go, aims with GetLaunchAngle and steers the free fall
// to that point. The function's native entry is wrapped: the original runs, then its answer is
// replaced with one of our loot places. The game's own launch and free fall do the rest, so no
// bot is ever teleported to get there.
//
// A place is a cluster of the map's placed interactable props inside the first ring, with the
// rare (gold) boxes weighted far above anything else. Height is part of the cell, so a tower top
// and the street under it are different places. Every place is checked to have land under it,
// and land 8 m around it, before any bot is sent; a place is only used if it is no farther from
// the barge than the game's own answer, so the throw can reach it.
// ---------------------------------------------------------------------------------------------
namespace Launch
{
	struct Place { FVector at; float score; int props, rare, sent; bool checked, ok; uint8_t reach; };   // reach: 0 not known, 1 a path to the ring's centre, 2 none
	static std::vector<Place> g_Places;
	static UWorld* g_World = nullptr;
	static bool g_Built = false, g_Hooked = false;
	static int s_Flow = -1;                   // last game-flow state, for the per-match sent reset
	static size_t g_CheckNext = 0;
	static int g_Calls = 0, g_Aimed = 0, g_KeptNative = 0, g_AimLogs = 0, g_Unreachable = 0;
	static int g_Landed = 0, g_LandedAtPlace = 0, g_LandedAtRare = 0, g_LandedHigh = 0;
	static float g_LandedMaxZ = -1.0e9f;

	typedef void (*NativeFn)(UObject* context, void* stack, void* result);
	static NativeFn g_Original = nullptr;

	// How much a prop class counts. Rare boxes are the gold loot players fight over.
	static float ClassWeight(UClass* c, bool* rare)
	{
		*rare = false;
		const FNameEntry* e = (c && FName::GNames) ? FName::GNames->GetById(c->Name.ComparisonIndex) : nullptr;
		if (!e || e->Header.bIsWide) return 0.2f;
		char name[128];
		const size_t len = (std::min)((size_t)e->Header.Len, sizeof(name) - 1);
		memcpy(name, e->AnsiName, len); name[len] = 0;
		if (strstr(name, "Rare") || strstr(name, "Gold")) { *rare = true; return 10.0f; }
		if (strstr(name, "Mid") || strstr(name, "Uncommon")) return 2.0f;
		if (strstr(name, "Box") || strstr(name, "Crate") || strstr(name, "Chest")) return 1.0f;
		return 0.2f;
	}

	// Once per map: which prop classes there are, so the weights can be checked against reality.
	static void LogPropClasses()
	{
		std::unordered_map<UClass*, int> counts;
		for (const Res::PropRec& p : Res::g_Props) counts[p.cls]++;
		std::vector<std::pair<int, UClass*>> sorted;
		for (auto& kv : counts) sorted.push_back({ kv.second, kv.first });
		std::sort(sorted.begin(), sorted.end(), [](auto& a, auto& b) { return a.first > b.first; });
		char buf[900]; int n = 0;
		for (size_t i = 0; i < sorted.size() && i < 30; i++)
		{
			const FNameEntry* e = FName::GNames->GetById(sorted[i].second->Name.ComparisonIndex);
			if (!e || e->Header.bIsWide) continue;
			bool rare; const float w = ClassWeight(sorted[i].second, &rare);
			n += _snprintf_s(buf + n, sizeof(buf) - n, _TRUNCATE, "%s%.*s %d (w %.1f)", i ? ", " : "",
				(int)e->Header.Len, e->AnsiName, sorted[i].first, w);
		}
		Logf("map: prop classes, most common first: %s", buf);
	}

	static bool Build()
	{
		FVector c; float r;
		if (g_Built || !Res::g_InstDone || !Match::FirstRing(&c, &r)) return false;
		g_Built = true;
		const double t0 = NowMs();
		LogPropClasses();
		struct Cell { double x = 0, y = 0, z = 0; float score = 0; int n = 0, rare = 0; };
		std::unordered_map<long long, Cell> cells;
		std::unordered_map<UClass*, std::pair<float, bool>> weights;
		for (const Res::PropRec& p : Res::g_Props)
		{
			if (Match::Dist2D(p.loc, c) > r * 0.95f) continue;
			auto wi = weights.find(p.cls);
			if (wi == weights.end()) { bool rare; const float w = ClassWeight(p.cls, &rare); wi = weights.emplace(p.cls, std::make_pair(w, rare)).first; }
			const long long ix = (long long)floorf(p.loc.X / 2000.0f), iy = (long long)floorf(p.loc.Y / 2000.0f), iz = (long long)floorf(p.loc.Z / 1000.0f);
			Cell& cell = cells[(ix & 0xFFFFF) | ((iy & 0xFFFFF) << 20) | ((iz & 0xFFFFF) << 40)];
			cell.x += p.loc.X; cell.y += p.loc.Y; cell.z += p.loc.Z; cell.n++;
			cell.score += wi->second.first; cell.rare += wi->second.second;
		}
		std::vector<Cell> list;
		for (auto& kv : cells) if (kv.second.score >= 1.0f) list.push_back(kv.second);
		std::sort(list.begin(), list.end(), [](const Cell& a, const Cell& b) { return a.score > b.score; });
		for (const Cell& cell : list)
		{
			const FVector at((float)(cell.x / cell.n), (float)(cell.y / cell.n), (float)(cell.z / cell.n));
			bool close = false;
			for (const Place& p : g_Places) close |= Match::Dist3D(p.at, at) < 4000.0f;
			if (close) continue;
			g_Places.push_back({ at, cell.score, cell.n, cell.rare, 0, false, false, 0 });
			if (g_Places.size() >= 40) break;
		}
		Logf("launch: %d candidate loot places in the first ring (%d props in it), checking each for land (%.1f ms)",
			(int)g_Places.size(), [&] { int n = 0; for (auto& kv : cells) n += kv.second.n; return n; }(), NowMs() - t0);
		return true;
	}

	// One place checked per frame: land under it, and land 12 m around it in eight directions, so
	// a platform standing in the sea is not a place.
	static void CheckSummary()
	{
		int ok = 0, high = 0, rare = 0;
		for (const Place& q : g_Places) if (q.ok) { ok++; high += q.at.Z > 2500.0f; rare += q.rare > 0; }
		Logf("launch: %d of %d places have land under and around them (%d high up, %d with rare boxes)", ok, (int)g_Places.size(), high, rare);
	}

	static void CheckOne()
	{
		if (g_CheckNext >= g_Places.size()) return;
		struct Last { ~Last() { if (g_CheckNext == g_Places.size()) CheckSummary(); } } last;
		Place& p = g_Places[g_CheckNext++];
		p.checked = true;
		FVector g;
		if (!Safety::GroundUnder(p.at, 300.0f, &g) || !Safety::IsLand(g) || fabsf(g.Z - p.at.Z) > 500.0f) return;
		for (int k = 0; k < 8; k++)
		{
			const float a = k * 0.785398f;
			FVector m;
			if (!Safety::GroundUnder(FVector(p.at.X + cosf(a) * 1200.0f, p.at.Y + sinf(a) * 1200.0f, p.at.Z), 300.0f, &m) || !Safety::IsLand(m)) return;
		}
		p.at = FVector(g.X, g.Y, g.Z + 100.0f);
		p.ok = true;
	}

	static int Ready()
	{
		int n = 0;
		for (const Place& p : g_Places) n += p.ok;
		return n;
	}

	// Inside the wrapped RequestLaunchTarget: swap the game's answer for a loot place.
	static void Aim(FVector* target)
	{
		g_Calls++;
		const FVector native = *target;
		if (!Cfg::Enabled || !Cfg::LaunchAim || !Ready() || !g_HasDeck) { g_KeptNative++; return; }
		const float reach = Match::Dist2D(native, g_Deck) + 10000.0f;
		FVector rc; float rr = 0.0f;
		const bool ring = Match::FirstRing(&rc, &rr);
		// One pass. This was a four-pass retry loop whose body ended in an unconditional break, so it
		// never retried anything. The single pass is the answer the code produces and the answer it
		// wants; the loop and its break only read as a retry to whoever looks for where a place gets
		// skipped. Each pass would have sent one more bot to a place, which is not what was wanted.
		int best = -1; float bestScore = 0.0f;
		int fallback = -1, fallbackSent = 0x7fffffff; float fallbackScore = -1.0f;
		const int cap = Cfg::MaxPerPlace;
		for (int i = 0; i < (int)g_Places.size(); i++)
		{
			const Place& p = g_Places[i];
			if (!p.ok || p.reach == 2 || Match::Dist2D(p.at, g_Deck) > reach) continue;
			// The ring closes round its own centre, so a place near the first ring's edge is soon
			// outside it, and a tower top there has no way down: those count less, and take two
			// bots at most.
			const float edge = ring ? Match::Dist2D(p.at, rc) / rr : 0.0f;
			if (edge > 0.8f && p.sent >= 2) continue;
			// A cap spreads the bots over more places. When every eligible place is at the cap,
			// use the least-filled one instead of falling back to the game's native target.
			if (cap > 0 && p.sent >= cap)
			{
				if (p.sent < fallbackSent || (p.sent == fallbackSent && p.score > fallbackScore))
				{
					fallback = i; fallbackSent = p.sent; fallbackScore = p.score;
				}
				continue;
			}
			const float sc = p.score * (1.0f - 0.5f * edge * edge) / (1.0f + 1.5f * p.sent);
			if (sc > bestScore) { bestScore = sc; best = i; }
		}
		if (best < 0 && fallback >= 0) best = fallback;
		if (best < 0) { g_KeptNative++; return; }
		Place& p = g_Places[best];
		p.sent++;
		*target = FVector(p.at.X + (float)((int)(Rand32() % 600) - 300), p.at.Y + (float)((int)(Rand32() % 600) - 300), p.at.Z);
		g_Aimed++;
		if (g_AimLogs++ < 5)
			Logf("launch: a bot aimed at place %d (%.0f, %.0f, %.0f), score %.1f, %d rare box(es), instead of the game's (%.0f, %.0f, %.0f)",
				best, p.at.X, p.at.Y, p.at.Z, p.score, p.rare, native.X, native.Y, native.Z);
	}

	static void AimGuarded(FVector* target)
	{
		__try { Aim(target); }
		__except (EXCEPTION_EXECUTE_HANDLER) {}
	}

	static void Thunk(UObject* context, void* stack, void* result)
	{
		g_Original(context, stack, result);
		if (result) AimGuarded((FVector*)result);
	}

	static void Hook()
	{
		if (g_Hooked || !Mem::g_FuncOff) return;
		UFunction* fn = Res::Fn(Res::fRequestLaunchTarget);
		if (!fn) return;
		g_Hooked = true;
		NativeFn orig = nullptr;
		if (!Mem::Get(fn, Mem::g_FuncOff, &orig) || !Res::InGameImage((uintptr_t)orig))
		{
			Logf("launch: RequestLaunchTarget's native entry does not look right - the launch is left as the game's");
			return;
		}
		g_Original = orig;
		NativeFn mine = &Thunk;
		if (Mem::Write((char*)fn + Mem::g_FuncOff, &mine, sizeof(mine)))
			Logf("launch: RequestLaunchTarget wrapped, bots will be thrown at loot places");
		Logf("launch: per-place cap %d (0 = no cap)", Cfg::MaxPerPlace);
	}

	// Whether a place is joined to the rest of the map by the walk mesh (with the drop links): a top
	// in the sea, reachable only by the cannon, would leave a bot with nowhere to go. It never
	// changes for a spot once its links are known, so it is found after this match's links are in (a
	// path from the place to the ring's centre, one place a frame) and kept in SweatyBotsPlaces.txt
	// by 10 m cell (the last line for a cell wins); places known to be cut off are not aimed at, and
	// are asked again each match.
	static std::unordered_map<long long, uint8_t> g_ReachKnown;
	static size_t g_ReachNext = 0;
	static char g_ReachPath[MAX_PATH] = {};
	static long long ReachKey(const FVector& p)
	{
		return ((long long)floorf(p.X / 1000.0f) & 0xFFFFF) | (((long long)floorf(p.Y / 1000.0f) & 0xFFFFF) << 20) | (((long long)floorf(p.Z / 1000.0f) & 0xFFFFF) << 40);
	}
	static const char* ReachPath()
	{
		if (!g_ReachPath[0])
		{
			GetModuleFileNameA(nullptr, g_ReachPath, MAX_PATH);
			if (char* sl = strrchr(g_ReachPath, '\\')) strcpy_s(sl + 1, MAX_PATH - (sl + 1 - g_ReachPath), "SweatyBotsPlaces.txt");
		}
		return g_ReachPath;
	}
	static void LoadReach()
	{
		g_ReachKnown.clear(); g_ReachNext = 0;
		FILE* f = nullptr;
		if (!fopen_s(&f, ReachPath(), "r") && f)
		{
			float x, y, z; int r;
			while (fscanf_s(f, " P %f %f %f %d", &x, &y, &z, &r) == 4) g_ReachKnown[ReachKey(FVector(x, y, z))] = (uint8_t)r;
			fclose(f);
		}
		int cut = 0;
		for (Place& p : g_Places)
		{
			auto it = g_ReachKnown.find(ReachKey(p.at));
			if (it != g_ReachKnown.end()) { p.reach = it->second; cut += p.reach == 2; }
		}
		Logf("launch: %d place(s) known from %s, %d of this ring's places cut off from the map (not aimed at)", (int)g_ReachKnown.size(), ReachPath(), cut);
	}
	static void ReachOne()
	{
		// After the links found on this match's mesh are in and the tiles they touch rebuilt: a
		// tower top is joined to the map only by its drop links.
		if (!Nav::g_LinksAllAt || GetTickCount64() - Nav::g_LinksAllAt < 10000 || g_ReachNext >= g_Places.size()) return;
		Place& p = g_Places[g_ReachNext++];
		if (!p.ok || p.reach == 1) return;   // a cut-off place is asked again: new links can join it
		FVector rc, centre; float rr;
		if (!Match::FirstRing(&rc, &rr)) return;
		{
			// The ring's centre can be over water (no mesh there): the nearest mesh within 40 m.
			UNavigationSystemV1_K2_ProjectPointToNavigation_Params pp{};
			pp.WorldContextObject = (UObject*)Nav::g_World; pp.Point = rc; pp.QueryExtent = FVector(4000.0f, 4000.0f, 4000.0f);
			if (!Mem::Call(Nav::g_Sys, Res::Fn(Res::fNavProject), &pp) || !pp.ReturnValue) return;
			centre = pp.ProjectedLocation;
		}
		float len = 0.0f;
		const uint8_t was = p.reach;
		p.reach = Nav::PathTo(p.at, centre, nullptr, &len) ? 1 : 2;
		if (p.reach == was) return;
		if (p.reach == 2) g_Unreachable++;
		g_ReachKnown[ReachKey(p.at)] = p.reach;
		FILE* f = nullptr;
		if (!fopen_s(&f, ReachPath(), "a") && f) { fprintf(f, "P %.0f %.0f %.0f %d\n", p.at.X, p.at.Y, p.at.Z, p.reach); fclose(f); }
		if (p.reach == 2) Logf("launch: place (%.0f, %.0f, %.0f) has no path to the ring's centre: cut off, not aimed at from now on", p.at.X, p.at.Y, p.at.Z);
	}

	static bool Step(UWorld* world, bool busy)
	{
		if (world != g_World)
		{
			g_World = world; g_Built = false; g_Places.clear(); g_CheckNext = 0;
			g_Calls = g_Aimed = g_KeptNative = g_AimLogs = g_Unreachable = 0;
			g_Landed = g_LandedAtPlace = g_LandedAtRare = g_LandedHigh = 0; g_LandedMaxZ = -1.0e9f;
		}
		if (!Cfg::LaunchAim) return false;
		// The sent counts are per match: a place capped in one match must be available in the
		// next. The place list itself survives while the map does.
		const int flow = Match::Flow();
		if (flow == (int)EGameFlowState::EGFS_WaitingToStart && s_Flow != flow)
			for (Place& p : g_Places) p.sent = 0;
		s_Flow = flow;
		Hook();
		if (busy) return false;
		if (Build()) { LoadReach(); return true; }
		CheckOne();
		ReachOne();
		return false;
	}

	// Nearest checked place to a point, or -1.
	static int Nearest(const FVector& at, float* dist)
	{
		int best = -1; float bd = 1.0e12f;
		for (int i = 0; i < (int)g_Places.size(); i++)
		{
			if (!g_Places[i].ok) continue;
			const float d = Match::Dist3D(g_Places[i].at, at);
			if (d < bd) { bd = d; best = i; }
		}
		*dist = bd;
		return best;
	}

	static void Landed(Bot& b)
	{
		g_Landed++;
		float d;
		const int at = Nearest(b.loc, &d);
		if (at >= 0)
			Logf("landing: a bot landed at (%.0f, %.0f, %.0f), %.0f m from loot place %d (Z %.0f, %d rare box(es))",
				b.loc.X, b.loc.Y, b.loc.Z, d / 100.0f, at, g_Places[at].at.Z, g_Places[at].rare);
		if (at >= 0 && d < 4000.0f) { g_LandedAtPlace++; if (g_Places[at].rare) g_LandedAtRare++; }
		if (b.loc.Z > 2500.0f) g_LandedHigh++;
		if (b.loc.Z > g_LandedMaxZ) g_LandedMaxZ = b.loc.Z;
	}
}

void Bots::OnLanded(Bot& b) { Launch::Landed(b); }

// ---------------------------------------------------------------------------------------------
// Fight: bots loot first, then go looking for fights, and a fight is hard to shake.
//
// The looting is the game's own (its trees walk a bot to a crate and break it) and needs nothing
// from us: the interactable slot is never claimed here, because the game has one and needs it.
// What is ours: the moment a bot is ready (two special moves equipped, or few left in the
// match), it is given the nearest real player as its target, or another bot when no player can
// be taken; and once a bot is fighting anyone it keeps that target up and down buildings until
// the other is really gone. The target goes where the trees read it, the blackboard's TargetActor
// with IsCombatTarget, after TryClaimCharacter so the AI manager's limit on bots per target holds.
// A target the tree picked itself is never overwritten; only an empty one is filled.
// ---------------------------------------------------------------------------------------------
namespace Fight { static bool IsCharacter(UObject* o); }

// ---------------------------------------------------------------------------------------------
// Shortcut: a chasing bot whose target is right there, on its own level, behind something low,
// jumps into it with the stick pointed at it instead of following its path the long way round a
// fence. The game's own climb press then follows on its own if the thing turns out to be
// climbable: the bot is moving into it, which is what the climb entry wants. One attempt, then
// control goes back to the tree, and a cooldown stops it trying the same fence over and over.
// ---------------------------------------------------------------------------------------------
namespace Shortcut
{
	static int g_Tries = 0, g_Through = 0, g_Logs = 0;

	// Is the straight line to the target blocked by something low? Armed on it, and asked again
	// when the attempt ends to say whether the hop got through.
	static bool Blocked(const Bot& b, const FVector& them)
	{
		FHitResult hit;
		if (!Safety::Trace(FVector(b.loc.X, b.loc.Y, b.loc.Z + 40.0f), FVector(them.X, them.Y, them.Z + 40.0f), &hit)) return false;
		UObject* c = (UObject*)hit.Component.Get();
		if (!IsLive(c) || !Res::IsA(c, Res::cStaticMeshComp)) return false;   // a character, or the ground: not this
		// How high it is: down onto its top, 20 cm in from the face the trace hit.
		const FVector back(b.loc.X - hit.ImpactPoint.X, b.loc.Y - hit.ImpactPoint.Y, 0.0f);
		const float bl = sqrtf(back.X * back.X + back.Y * back.Y);
		if (bl < 1.0f) return false;
		const FVector on(hit.ImpactPoint.X + back.X / bl * 20.0f, hit.ImpactPoint.Y + back.Y / bl * 20.0f, 0.0f);
		FHitResult top;
		if (!Safety::Trace(FVector(on.X, on.Y, b.loc.Z + 400.0f), FVector(on.X, on.Y, b.loc.Z - 100.0f), &top)) return false;
		const float above = top.ImpactPoint.Z - (b.loc.Z - 90.0f);   // the feet are about 90 cm under the middle
		return above > -100.0f && above < 250.0f;                    // in the way, and low enough to jump
	}

	// On a visit, from the fight: the target is close in plan, on the same level, and the straight
	// line to it is blocked by something low.
	static void Arm(Bot& b, bool live, ULONGLONG now)
	{
		if (!live || !Cfg::Fight || b.state != State::Free || !b.engaged || !Fight::IsCharacter(b.engaged)) return;
		if (b.shortcutUntil || now - b.shortcutAt < 5000 || !Bots::OnFeet(b.mode)) return;
		const FVector them = Bots::PawnLoc(b.engaged);
		const float plan = Match::Dist2D(them, b.loc);
		if (plan > 1500.0f || plan < 100.0f) return;
		const float dz = them.Z - b.loc.Z;
		if (dz > 300.0f || dz < -300.0f) return;   // the chase up a building is its own errand
		if (!Blocked(b, them)) return;

		FVector d(them.X - b.loc.X, them.Y - b.loc.Y, 0.0f);
		const float dl = sqrtf(d.X * d.X + d.Y * d.Y);
		if (dl < 1.0f) return;
		b.shortcutDir = FVector(d.X / dl, d.Y / dl, 0.0f);
		b.shortcutUntil = now + 1200;
		b.shortcutAt = now;
		b.shortcutJumped = false;
		Mem::Call(b.ctrl, Res::Fn(Res::fStopMovement), nullptr);   // the steering is ours for the attempt
		g_Tries++;
	}

	// Every frame for a Free bot: stick pointed at it, one jump, then hand the bot back.
	static bool Drive(Bot& b, ULONGLONG now)
	{
		if (!b.shortcutUntil) return false;
		if (now > b.shortcutUntil || b.state != State::Free || !Bots::OnFeet(b.mode))
		{
			if (b.engaged && Fight::IsCharacter(b.engaged) && !Blocked(b, Bots::PawnLoc(b.engaged))) g_Through++;
			if (g_Logs++ < 40)
				Logf("shortcut: a hop at what was between it and its target ended at (%.0f, %.0f, %.0f)", b.loc.X, b.loc.Y, b.loc.Z);
			b.shortcutUntil = 0;
			return false;
		}
		if (!b.shortcutJumped)
		{
			Mem::Call(b.pawn, Res::Fn(Res::fJump), nullptr);
			b.shortcutJumped = true;
		}
		Bots::Input(b, b.shortcutDir);
		return true;
	}
}

namespace Fight
{
	static int g_Hunts = 0, g_HuntsBot = 0, g_Reasserts = 0, g_Ended = 0, g_TallChases = 0, g_Readies = 0;
	static float g_TallestChase = 0.0f;
	static double g_ReadySecSum = 0.0;
	static UWorld* g_World = nullptr;
	static bool g_DecoratorsDone = false;

	static bool IsCharacter(UObject* o) { return o && IsLiveActor((AActor*)o) && Res::IsA(o, Res::cSheikCharacter) && !((AIGCharacter*)o)->bIsDead; }
	static bool IsHumanPlayer(const AActor* a)
	{
		if (!a) return false;
		for (const Bots::Player& p : Bots::g_Players) if (p.pawn == a) return true;
		return false;
	}

	static UObject* Board(const Bot& b)
	{
		UObject* bb = (UObject*)((AAIController*)b.ctrl)->Blackboard;
		return IsLive(bb) ? bb : nullptr;
	}

	static UObject* CurrentTarget(const Bot& b, UObject* bb)
	{
		UBlackboardComponent_GetValueAsObject_Params p{};
		if (!Mem::Get(b.ctrl, Res::Off(Res::pTargetActorKey), &p.KeyName)) return nullptr;
		if (!Mem::Call(bb, Res::Fn(Res::fBBGetObject), &p)) return nullptr;
		return p.ReturnValue;
	}

	static bool SetTarget(Bot& b, UObject* bb, AActor* who, bool mustClaim)
	{
		ASheikAICharacterController_TryClaimCharacter_Params cp{};
		cp.InCharacter = (ASheikCharacter*)who; cp.bForce = false;
		const bool claimed = Mem::Call(b.ctrl, Res::Fn(Res::fTryClaimCharacter), &cp) && cp.ReturnValue;
		if (mustClaim && !claimed) return false;
		UBlackboardComponent_SetValueAsObject_Params op{};
		UBlackboardComponent_SetValueAsBool_Params bp{};
		if (!Mem::Get(b.ctrl, Res::Off(Res::pTargetActorKey), &op.KeyName) || !Mem::Get(b.ctrl, Res::Off(Res::pIsCombatTargetKey), &bp.KeyName))
			return false;
		op.ObjectValue = who;
		bp.BoolValue = true;
		SB_MARK(b, "its target was set");
		return Mem::Call(bb, Res::Fn(Res::fBBSetObject), &op) && Mem::Call(bb, Res::Fn(Res::fBBSetBool), &bp);
	}

	static void Engage(Bot& b, AActor* who, ULONGLONG now)
	{
		b.engaged = who; b.engagedAt = now; b.farSince = 0;
		b.chaseLowZ = b.chaseHighZ = b.loc.Z;
		b.chaseBest = 0.0f; b.chaseBestAt = 0; b.chasePathAt = 0;
		b.hasChaseAlt = false; b.chaseAltAt = 0; b.chaseCheckAt = 0;
	}

	static void Disengage(Bot& b)
	{
		const float span = b.chaseHighZ - b.chaseLowZ;
		if (span > 1000.0f)
		{
			g_TallChases++;
			if (g_TallChases <= 20)
				Logf("fight: a chase over %.0f m of height (Z %.0f to %.0f) ended after %.0f s",
					span / 100.0f, b.chaseLowZ, b.chaseHighZ, (GetTickCount64() - b.engagedAt) / 1000.0);
		}
		if (span > g_TallestChase) g_TallestChase = span;
		b.engaged = nullptr;
		g_Ended++;
	}

	static float ModStat(const Bot& b, EIGModValueType t)
	{
		AIGCharacter_GetModifiedStatValue_Params p{};
		p.ValueType = t;
		return Mem::Call(b.pawn, Res::Fn(Res::fModStat), &p) ? p.ReturnValue : 0.0f;
	}

	// Drinks: each time the bot's modified max health, max stamina or attack power goes up.
	static void CountDrinks(Bot& b)
	{
		const float hp = ModStat(b, EIGModValueType::MaxHealth), st = ModStat(b, EIGModValueType::MaxStamina),
			atk = ModStat(b, EIGModValueType::AttackPower);
		if (b.statReads++ > 0 && (hp > b.statHp + 0.5f || st > b.statSt + 0.5f || atk > b.statAtk + 0.001f)) b.drinks++;
		b.statHp = hp; b.statSt = st; b.statAtk = atk;
	}

	static bool Ready(Bot& b, ULONGLONG now)
	{
		if (b.ready) return true;
		int moves = 0;
		Mem::Get(b.ctrl, Res::Off(Res::pNumSpecialMoves), &moves);
		const bool moved = Cfg::FightMoves > 0 && moves >= Cfg::FightMoves;
		const int need = b.needDrinks >= 0 ? b.needDrinks : Cfg::FightDrinks;
		const bool drank = b.drinks >= need || (b.landedAt && now - b.landedAt > (ULONGLONG)Cfg::FightDrinkWaitSec * 1000);
		const bool ready = (moved && drank) || (Bots::g_Alive > 0 && Bots::g_Alive <= Cfg::FightWhenFewLeft);
		if (ready)
		{
			b.ready = true; b.readyAt = now; g_Readies++;
			if (b.landedAt) g_ReadySecSum += (now - b.landedAt) / 1000.0;
		}
		return ready;
	}

	// The game's own opening loot phase. Its main tree gates the combat branch on this
	// function: for the first 30 s a bot watches, loots and does not fight. Asking the
	// controller is better than comparing a timer, because the game owns the start.
	static bool PassiveEnded(Bot& b, ULONGLONG now)
	{
		if (b.passiveEnded >= 0 && now - b.passiveAt < 1000) return b.passiveEnded != 0;
		b.passiveAt = now;
		bool ended = true;
		if (UFunction* f = Res::Fn(Res::fGetPassiveEnded))
		{
			ASheikCharacterAIController_BP_C_GetInitialPassivePhaseEnded_Params p{};
			if (Mem::Call(b.ctrl, f, &p)) ended = p.ReturnValue;
		}
		b.passiveEnded = ended ? 1 : 0;
		return ended;
	}

	// The game's own "inside the ring that is safe now" flag. The ring geometry in
	// Match::Ring is the ring the storm is closing to, which can refuse a fight that the
	// game itself allows. This flag is the one the characters, the storm and the tree use.
	static bool InRing(AActor* a)
	{
		return a && IsLiveActor(a) && ((AIGCharacter*)a)->bWithinRing;
	}

	// How many other bots are already chasing a human, counted once a second. A bot's own chase
	// is free: the bot that picked the human is not discouraged by itself.
	static std::unordered_map<AActor*, int> g_Chasers;
	static ULONGLONG g_ChasersAt = 0;
	static int Chasers(AActor* human, AActor* selfTarget, ULONGLONG now)
	{
		if (now - g_ChasersAt > 1000 || now < g_ChasersAt)
		{
			g_ChasersAt = now;
			g_Chasers.clear();
			for (auto& kv : Bots::g_Bots)
			{
				Bot& o = kv.second;
				if (!o.engaged || !IsCharacter(o.engaged)) continue;
				if (!InRing(kv.first) || !InRing(o.engaged)) continue;
				g_Chasers[o.engaged]++;
			}
		}
		auto it = g_Chasers.find(human);
		int n = it == g_Chasers.end() ? 0 : it->second;
		if (selfTarget && human == selfTarget) n = n > 0 ? n - 1 : 0;
		return n;
	}

	// The fight target. Every human gets a score: the distance, plus a penalty for each bot
	// already chasing them. The lowest-scoring human is the candidate. A bot within the close
	// range competes with that human, and the lower of the two wins. With no human in the ring,
	// the nearest bot at any distance. The ring, the chase range and the team filter apply.
	static AActor* PreferredTarget(const Bot& b, ULONGLONG now)
	{
		const float penalty = Cfg::ChaserPenaltyM > 0 ? (float)Cfg::ChaserPenaltyM * 100.0f : 0.0f;
		AActor* human = nullptr; float humanScore = 1.0e12f;
		for (const Bots::Player& p : Bots::g_Players)
		{
			if (!InRing(p.pawn) || Host::SameTeam(b.pawn, p.pawn)) continue;
			const float d = Match::Dist3D(p.loc, b.loc);
			if (Cfg::ChaseRangeM > 0 && d > Cfg::ChaseRangeM * 100.0f) continue;
			const float score = d + penalty * (float)Chasers(p.pawn, b.engaged, now);
			if (score < humanScore) { humanScore = score; human = p.pawn; }
		}
		AActor* bot = nullptr; float botD = 1.0e12f;
		for (auto& kv : Bots::g_Bots)
		{
			if (&kv.second == &b || !kv.second.landed || !InRing(kv.first)) continue;
			if (Host::SameTeam(b.pawn, kv.first)) continue;
			const float d = Match::Dist3D(kv.second.loc, b.loc);
			if (Cfg::ChaseRangeM > 0 && d > Cfg::ChaseRangeM * 100.0f) continue;
			if (d < botD) { botD = d; bot = kv.first; }
		}
		if (human)
		{
			if (bot && botD <= (float)Cfg::CloseBotM * 100.0f && botD < humanScore) return bot;
			return human;
		}
		return bot;
	}

	// The last human team against bots only. The last bots can stand off for minutes: the ready gate,
	// the ring flag (the game's safe-now flag said "outside" for two bots inside the ring) and the
	// chase rules each keep a bot from the fight, and the players wait for someone who never comes
	// (live a live server 2026-11-07: two players and two idle bots for three minutes, "0 bot(s) ready";
	// the players left and the match ended with no winner). Nobody of the other side within 15 m of
	// a player for 60 s: every enemy bot hunts the nearest player, past those rules. Still nobody
	// close 90 s after that: the bots cannot get there, and they are removed so the players win.
	//
	// "Close" alone was not enough: a bot can stand next to the players and never swing (live a live server
	// Duos 2026-11-08: the last bot stood within 50 m of the last two players for minutes, "0 bot(s)
	// ready", the hunt never started because it was "close", the players died to the ring and placed
	// 2nd). So the clock is a real fight: a bot near a player was hit, or a player lost health with a
	// bot right next to them. No fight for 60 s starts the hunt; a hunting bot that has not moved 5 m
	// in 30 s (and is not fighting) is removed; still no fight 90 s into the hunt removes them all.
	namespace LastTeam
	{
		static const ULONGLONG kQuietMs = 60000, kGiveUpMs = 90000, kHuntStuckMs = 30000;
		static const float kCloseCm = 1500.0f, kHitCm = 600.0f, kHuntMoveCm = 500.0f;
		static ULONGLONG g_CloseAt = 0, g_HuntAt = 0, g_NextCheck = 0;
		static bool g_Hunting = false, g_Removed = false;
		static std::unordered_map<AActor*, float> g_PlayerHealth;   // each player's health at the last check

		static void Reset() { g_CloseAt = 0; g_HuntAt = 0; g_Hunting = false; g_Removed = false; g_PlayerHealth.clear(); }

		// A bot not on the team of the players that are left (the one team the check found).
		static bool Enemy(const Bot& b)
		{
			return !Bots::g_Players.empty() && !Host::SameTeam(b.pawn, Bots::g_Players[0].pawn);
		}

		static void Tick(bool live, ULONGLONG now)
		{
			if (now < g_NextCheck) return;
			g_NextCheck = now + 1000;
			// The endgame only (the ready gate's own "few left" count): one player early in a Solos
			// match is also "the last human team", and must not have every bot sent at them.
			if (!Cfg::Fight || !live || Bots::g_Players.empty()
				|| Bots::g_Alive <= 0 || Bots::g_Alive > Cfg::FightWhenFewLeft) { Reset(); return; }
			AActor* first = Bots::g_Players[0].pawn;
			for (const Bots::Player& p : Bots::g_Players)
				if (p.pawn != first && !Host::SameTeam(p.pawn, first)) { Reset(); return; }   // two human teams: their fight
			// Which players lost health since the last check (a knocked player counts as hurt).
			std::vector<AActor*> hurt;
			for (const Bots::Player& p : Bots::g_Players)
			{
				if (!IsCharacter(p.pawn)) continue;
				const float hp = ((AIGCharacter*)p.pawn)->Health;
				auto it = g_PlayerHealth.find(p.pawn);
				if ((it != g_PlayerHealth.end() && hp < it->second - 1.0f) || ((AIGCharacter*)p.pawn)->bIsDBNO) hurt.push_back(p.pawn);
				g_PlayerHealth[p.pawn] = hp;
			}
			int enemies = 0;
			bool fight = false;
			for (auto& kv : Bots::g_Bots)
			{
				const Bot& b = kv.second;
				if (!IsCharacter(b.pawn) || !Enemy(b)) continue;
				enemies++;
				for (const Bots::Player& p : Bots::g_Players)
				{
					const float d = Match::Dist3D(b.loc, p.loc);
					if (d <= kCloseCm && b.hitAt && now - b.hitAt <= 1500) fight = true;            // the player hit it
					if (d <= kHitCm && std::find(hurt.begin(), hurt.end(), p.pawn) != hurt.end()) fight = true;   // it hit the player
				}
			}
			if (!enemies) { Reset(); return; }
			if (!g_CloseAt || fight) g_CloseAt = now;
			if (!g_Hunting && now - g_CloseAt >= kQuietMs)
			{
				g_Hunting = true; g_HuntAt = now;
				for (auto& kv : Bots::g_Bots) kv.second.huntSpotAt = 0;
				Logf("fight: the last team of %d player(s) has had no fight with a bot for %llu s - %d bot(s) now hunt them",
					(int)Bots::g_Players.size(), (now - g_CloseAt) / 1000, enemies);
			}
			// A hunting bot that does not move (and is not fighting) cannot get there: it goes.
			if (g_Hunting && !g_Removed && now - g_CloseAt >= kHuntStuckMs)
				for (auto& kv : Bots::g_Bots)
				{
					Bot& b = kv.second;
					if (!IsCharacter(b.pawn) || !Enemy(b)) continue;
					if (!b.huntSpotAt || Match::Dist3D(b.loc, b.huntSpot) > kHuntMoveCm) { b.huntSpot = b.loc; b.huntSpotAt = now; continue; }
					if (now - b.huntSpotAt < kHuntStuckMs || Host::TakeoverHeld(b.pawn)) continue;
					Logf("fight: a bot hunting the last team has not moved %.0f m in %llu s at (%.0f, %.0f, %.0f) - removed so the match can end",
						kHuntMoveCm / 100.0f, (now - b.huntSpotAt) / 1000, b.loc.X, b.loc.Y, b.loc.Z);
					b.huntSpotAt = 0;
					Host::RemoveStuckBot(b.pawn);
				}
			if (g_Hunting && !g_Removed && now - g_CloseAt >= kQuietMs + kGiveUpMs)
			{
				g_Removed = true;
				int n = 0;
				for (auto& kv : Bots::g_Bots)
					if (IsCharacter(kv.second.pawn) && Enemy(kv.second) && !Host::TakeoverHeld(kv.second.pawn))
					{ Host::RemoveStuckBot(kv.second.pawn); n++; }
				Logf("fight: the hunting bots had no fight with the last team in %llu s - removed %d bot(s) so the match can end",
					(now - g_HuntAt) / 1000, n);
			}
		}

		// The nearest player for a hunting bot, or null when the hunt is off for it.
		static AActor* Prey(const Bot& b)
		{
			if (!g_Hunting || !Enemy(b)) return nullptr;
			AActor* best = nullptr; float bestD = 1.0e12f;
			for (const Bots::Player& p : Bots::g_Players)
			{
				const float d = Match::Dist3D(p.loc, b.loc);
				if (d < bestD) { bestD = d; best = p.pawn; }
			}
			return best;
		}
	}

	static void Step(UWorld* world)
	{
		if (world != g_World) { g_World = world; g_DecoratorsDone = false; }
		if (!Cfg::Fight || g_DecoratorsDone || !Res::g_InstDone) return;
		// BTD_TargetActorClimbing ships with ClimbingEscapesCombat true: a target that goes up a
		// wall is dropped. Off, so a bot follows its target up.
		int n = 0;
		const uint8_t off = 0;
		for (UObject* d : Res::g_Decorators)
			if (IsLive(d) && Mem::Write((char*)d + Res::Off(Res::pClimbingEscapesCombat), &off, 1)) n++;
		g_DecoratorsDone = true;
		Logf("fight: a target that climbs stays a target (ClimbingEscapesCombat off on %d decorator node(s))", n);
	}

	static void Visit(Bot& b, bool live, ULONGLONG now)
	{
		b.wantUp = false;
		if (!Cfg::Fight || !live || !b.landed) return;
		if ((b.statReads & 3) == 0 || b.statReads < 4) CountDrinks(b); else b.statReads++;
		if (b.engaged)
		{
			if (b.loc.Z < b.chaseLowZ) b.chaseLowZ = b.loc.Z;
			if (b.loc.Z > b.chaseHighZ) b.chaseHighZ = b.loc.Z;
		}
		if (b.state != State::Free) return;   // never while on a wall or in the air
		// The opening phase is the game's loot phase. Do not choose or re-assert a fight
		// target during it; the main tree will not fight either. This is what keeps the
		// early game to looting instead of a bot walking at a player it cannot attack yet.
		if (!PassiveEnded(b, now)) return;
		UObject* bb = Board(b);
		if (!bb) return;
		UObject* cur = CurrentTarget(b, bb);

		// The last team hunt: straight at the nearest player, with no ready gate and no ring rule.
		if (AActor* prey = LastTeam::Prey(b))
		{
			const FVector at = Bots::PawnLoc(prey);
			b.wantUp = at.Z - b.loc.Z > 300.0f && Match::Dist2D(at, b.loc) < 2500.0f;   // up the building after them
			if (b.engaged == prey && cur == (UObject*)prey) return;
			if (SetTarget(b, bb, prey, false) && b.engaged != prey)
			{
				if (b.engaged) Disengage(b);
				Engage(b, prey, now);
				g_Hunts++;
			}
			return;
		}

		if (b.engaged)
		{
			if (!IsCharacter(b.engaged)) { Disengage(b); return; }
			if (Host::SameTeam(b.pawn, b.engaged)) { Disengage(b); return; }
			// The game's own ring flag, not the next ring's geometry: inside the ring that
			// is safe now is exactly where the fight is allowed. Outside it the ring return
			// and the storm rescue own the bot.
			if (!InRing(b.pawn) || !InRing(b.engaged)) { Disengage(b); return; }
			const FVector them = Bots::PawnLoc(b.engaged);
			// A bot within 50 m competes with the nearest human, whichever is closer wins; with
			// no bot that close, the nearest human at any distance. A closer target replaces
			// the current one, with a 2 m margin so two at the same distance do not switch
			// every visit.
			AActor* best = PreferredTarget(b, now);
			if (best && best != b.engaged)
			{
				const float bestD = Match::Dist3D(Bots::PawnLoc(best), b.loc);
				const float curD = Match::Dist3D(them, b.loc);
				if (bestD + 200.0f < curD && SetTarget(b, bb, best, false))
				{
					Engage(b, best, now);
					return;
				}
			}
			// A human target is chased anywhere inside the ring unless a chase range is set. A
			// bot target keeps the old chase-loss range, so a bot-vs-bot fight ends when the
			// other runs away. Past the chase range for 8 s, the bot lets go either way.
			const float d = Match::Dist3D(them, b.loc);
			const bool beyond = (Cfg::ChaseRangeM > 0 && d > Cfg::ChaseRangeM * 100.0f)
				|| (!IsHumanPlayer(b.engaged) && d > Cfg::ChaseLoseM * 100.0f);
			if (beyond)
			{
				if (!b.farSince) b.farSince = now;
				else if (now - b.farSince > 8000) { Disengage(b); return; }
			}
			else b.farSince = 0;
			// Up the building after it: a target above and near in plan.
			b.wantUp = them.Z - b.loc.Z > 300.0f && Match::Dist2D(them, b.loc) < 2500.0f;
			if (cur == (UObject*)b.engaged) return;
			if (IsCharacter(cur) && InRing((AActor*)cur) && !Host::SameTeam(b.pawn, (AActor*)cur))
			{ Engage(b, (AActor*)cur, now); return; }   // its tree moved on to someone else: follow that
			if (SetTarget(b, bb, b.engaged, false)) g_Reasserts++;
			b.nextWrite = now + 1000;
			return;
		}

		if (IsCharacter(cur) && InRing((AActor*)cur) && !Host::SameTeam(b.pawn, (AActor*)cur))
		{ Engage(b, (AActor*)cur, now); return; }   // a fight its tree started inside the ring
		if (!InRing(b.pawn)) return;   // the ring return owns the bot
		// Loot first. The bot's own ready gate must be over before it takes a fight target.
		// The gate is the looting condition: two special moves and two drinks, or the
		// endgame count. Only then does it hunt.
		if (!Ready(b, now)) return;
		// A bot within 50 m competes with the nearest human, whichever is closer wins; with
		// no bot that close, the nearest human at any distance. With no human, the nearest
		// bot. The target is set even when another bot already has it, so several bots can
		// join one fight. This runs on every 250 ms visit, not once a second.
		AActor* pick = PreferredTarget(b, now);
		if (pick && SetTarget(b, bb, pick, false))
		{
			Engage(b, pick, now);
			if (IsHumanPlayer(pick)) g_Hunts++; else g_HuntsBot++;
		}
	}

	// The closest point on the walk mesh to a target that the bot has a complete path to. Eight
	// bearings are tried at 6, 15 and 30 m, nearest first, so a player inside a building, across a
	// gap or on a ledge the bot cannot reach still gives the bot somewhere useful to go.
	static bool ReachableNear(Bot& b, const FVector& target, FVector* out)
	{
		static const float kRing[] = { 600.0f, 1500.0f, 3000.0f };
		for (float rad : kRing)
		{
			float bestD = 1.0e12f;
			bool have = false;
			FVector best;
			for (int k = 0; k < 8; k++)
			{
				const float a = (float)k * 0.7853982f;
				const FVector at(target.X + cosf(a) * rad, target.Y + sinf(a) * rad, target.Z + 200.0f);
				FVector proj;
				if (!Nav::Project(at, &proj)) continue;
				const float d = Match::Dist2D(proj, target);
				if (have && d >= bestD) continue;
				float len = 0.0f;
				if (!Nav::PathTo(b.loc, proj, b.pawn, &len)) continue;
				best = proj; bestD = d; have = true;
			}
			if (have) { *out = best; return true; }
		}
		return false;
	}

	// Every frame: with a target inside the ring, run straight at it at full speed. There is
	// no close-range handoff and no height handoff: the bot keeps closing until it is
	// touching the target, which is where the tree's attacks live. If the straight line
	// stops making progress (a wall, a railing, a building), the bot stops pushing and asks
	// the navigation system for a path around it instead.
	static bool Chase(Bot& b, ULONGLONG now)
	{
		if (!Cfg::Fight || !b.engaged || !IsCharacter(b.engaged) || b.state != State::Free) return false;
		if ((!InRing(b.pawn) || !InRing(b.engaged)) && LastTeam::Prey(b) != b.engaged) return false;
		const FVector them = Bots::PawnLoc(b.engaged);
		const float dx = them.X - b.loc.X, dy = them.Y - b.loc.Y;
		const float d2 = sqrtf(dx * dx + dy * dy);
		if (d2 < 100.0f) return false;   // touching: the tree fights
		// At the wall under a target above: the climb errand owns the last few metres.
		// Farther out it keeps running toward the building; it does not stand and wait.
		if (them.Z - b.loc.Z > 300.0f && d2 < 800.0f) return false;
		// Progress toward the target. If it has not closed the distance for 1.5 s, the
		// direct line is blocked or being cancelled; use a navigation path instead of
		// holding the input into the obstacle.
		if (!b.chaseBestAt || d2 > b.chaseBest + 2000.0f) { b.chaseBest = d2; b.chaseBestAt = now; }
		else if (d2 < b.chaseBest - 100.0f) { b.chaseBest = d2; b.chaseBestAt = now; }
		if (now - b.chaseBestAt > 1500)
		{
			// A target with no complete path: walk to the closest point near it that the bot can
			// reach, instead of standing at the obstacle. Checked every 3 s.
			if (now - b.chaseCheckAt > 3000)
			{
				b.chaseCheckAt = now;
				float len = 0.0f;
				if (Nav::PathTo(b.loc, them, b.pawn, &len)) b.hasChaseAlt = false;   // reachable after all
				else
				{
					FVector alt;
					if (ReachableNear(b, them, &alt)) { b.chaseAlt = alt; b.hasChaseAlt = true; b.chaseAltAt = now; b.chasePathAt = 0; }
					else b.hasChaseAlt = false;
				}
			}
			if (b.hasChaseAlt && Match::Dist2D(b.chaseAlt, them) > 1000.0f) b.hasChaseAlt = false;
			if (b.hasChaseAlt && Match::Dist2D(b.loc, b.chaseAlt) < 200.0f) return false;   // there: the climb or the tree takes over
			if (now - b.chasePathAt > 1000)
			{
				AAIController_MoveToLocation_Params mp{};
				mp.Dest = b.hasChaseAlt ? b.chaseAlt : them; mp.AcceptanceRadius = 100.0f; mp.bStopOnOverlap = false; mp.bUsePathfinding = true;
				mp.bProjectDestinationToNavigation = true; mp.bCanStrafe = false; mp.FilterClass = nullptr; mp.bAllowPartialPath = !b.hasChaseAlt;
				Mem::Call(b.ctrl, Res::Fn(Res::fMoveToLocation), &mp);
				b.chasePathAt = now;
			}
			return false;
		}
		Mem::Call(b.ctrl, Res::Fn(Res::fStopMovement), nullptr);
		Bots::Input(b, FVector(dx / d2, dy / d2, 0.0f));
		return true;
	}

	// After a blocked or missed attack: SweatyBotsDodgeChance percent of the time a dodge roll (the
	// game's dodge track, 13, held a second as its own Dodge Roll node does) in a random direction,
	// once the move has played out. The tree's own after-miss chance is set to 0 so the chance is
	// the one configured, not that plus the shipped one.
	static int g_Dodges = 0, g_Fails = 0;
	static bool g_ShippedLogged = false;

	static void OnAttackResult(UObject* ctrl, EQueuedAttackResult r)
	{
		// The count of blocked and missed attacks is measured whatever the dodge setting says: it is
		// what the 30 s line reports as the bots' combat, and it used to sit behind the same gate as
		// the roll, so turning dodging off printed a zero there as if the bots never missed.
		if (!Cfg::Fight) return;
		if (r != EQueuedAttackResult::RESULT_Block && r != EQueuedAttackResult::RESULT_HitBlock && r != EQueuedAttackResult::RESULT_Whiff) return;
		AActor* pawn = ((AController*)ctrl)->Pawn;
		auto it = Bots::g_Bots.find(pawn);
		if (it == Bots::g_Bots.end()) return;
		g_Fails++;
		if (Cfg::DodgeChance <= 0) return;
		if ((int)(Rand32() % 100) < Cfg::DodgeChance) it->second.dodgeAt = GetTickCount64() + 350;
	}

	// Every frame for a free bot with a dodge due.
	static void DodgeDue(Bot& b, ULONGLONG now)
	{
		if (!b.dodgeAt || now < b.dodgeAt) return;
		// Still in its move or in the air: wait for it, a second at most.
		if (!Bots::OnFeet(b.mode) || (b.state != State::Free && b.state != State::Grabbing)) { if (now - b.dodgeAt > 1000) b.dodgeAt = 0; return; }
		b.dodgeAt = 0;
		const float a = (float)(Rand32() % 6283) / 1000.0f;
		ASheikAICharacterController_RecordInputDirectionWorld_Params dp{};
		dp.WorldDirection = FVector(cosf(a), sinf(a), 0.0f); dp.TimeToPress = 1.0f;
		ASheikAICharacterController_PressInputEvent_Params pp{};
		pp.InputEventTrack = (EMoveTrack)13; pp.TimeToPress = 1.0f;
		if (Mem::Call(b.ctrl, Res::Fn(Res::fInputDirection), &dp) && Mem::Call(b.ctrl, Res::Fn(Res::fPressInputEvent), &pp)) g_Dodges++;
	}

	// On a visit: the tree's own after-miss dodge chance to 0 (StartNewAIProfile copies the profile
	// in again, so this is checked every visit; one float).
	static void ProfileVisit(Bot& b)
	{
		// Runs whenever the fight code does, not only when a dodge chance is configured: the shipped
		// after-miss chance of the profile is zeroed here, so with SweatyBotsDodgeChance=0 the tree's
		// own chance stayed on and turning dodging off did not turn it off. The line that reports what
		// the profile had is not printed either, on the one setting where a reader would want it.
		if (!Cfg::Fight) return;
		ASheikAICharacterController* c = (ASheikAICharacterController*)b.ctrl;
		if (!g_ShippedLogged)
		{
			g_ShippedLogged = true;
			Logf("fight: the shipped profile dodges after a hit %.0f%% and after a miss %.0f%% of the time; after a miss it is now %d%%, in a random direction",
				c->ActiveProfile.DodgeAfterHitChance * 100.0f, c->ActiveProfile.DodgeAfterMissChance * 100.0f, Cfg::DodgeChance);
		}
		if (c->ActiveProfile.DodgeAfterMissChance != 0.0f) c->ActiveProfile.DodgeAfterMissChance = 0.0f;
	}

	static int Engaged(bool withPlayer)
	{
		int n = 0;
		for (auto& kv : Bots::g_Bots)
		{
			if (!kv.second.engaged) continue;
			bool player = false;
			for (const Bots::Player& p : Bots::g_Players) player |= p.pawn == kv.second.engaged;
			n += withPlayer ? player : 1;
		}
		return n;
	}
}

// ---------------------------------------------------------------------------------------------
// Ledges: the map's ledge-up boxes, the authored tops of ledges a character mantles onto (10,979 of
// them). They are the rest points and the steps of a climb too tall for one stamina bar. Located
// within 0.4 ms a frame (one call each), then kept in a 20 m grid for queries near a bot.
// ---------------------------------------------------------------------------------------------
namespace Ledges
{
	static void MapHighAreas();
	static std::vector<FVector> g_At;
	static std::unordered_map<long long, std::vector<int>> g_Grid;
	static size_t g_Next = 0;
	static bool g_Done = false, g_Mapped = false;
	static UWorld* g_World = nullptr;

	static long long Cell(float x, float y)
	{
		const long long ix = (long long)floorf(x / 2000.0f), iy = (long long)floorf(y / 2000.0f);
		return (ix & 0xFFFFFFF) | ((iy & 0xFFFFFFF) << 28);
	}

	static void Step(UWorld* world)
	{
		if (world != g_World) { g_World = world; g_At.clear(); g_Grid.clear(); g_Next = 0; g_Done = false; g_Mapped = false; }
		if (g_Done) { if (!g_Mapped) { g_Mapped = true; MapHighAreas(); } return; }   // on a frame of its own
		if (!Res::g_InstDone) return;
		// One call each: as many as fit in 0.4 ms (a slow host gets fewer a frame, never a long frame).
		const double t0 = NowMs();
		const size_t end = Res::g_LedgeBoxes.size();
		for (; g_Next < end && ((g_Next & 3) || NowMs() - t0 < 0.4); g_Next++)
		{
			UObject* c = Res::g_LedgeBoxes[g_Next];
			USceneComponent_K2_GetComponentLocation_Params lp{};
			if (!IsLive(c) || !Mem::Call(c, Res::Fn(Res::fCompLocation), &lp)) continue;
			g_Grid[Cell(lp.ReturnValue.X, lp.ReturnValue.Y)].push_back((int)g_At.size());
			g_At.push_back(lp.ReturnValue);
		}
		if (g_Next < Res::g_LedgeBoxes.size()) return;
		g_Done = true;
		int high = 0;
		for (const FVector& v : g_At) high += v.Z > 3000.0f;
		Logf("ledges: %d ledge-up boxes located (%d above Z 3000), in %d grid cells", (int)g_At.size(), high, (int)g_Grid.size());
	}

	// The map's high places, once per map: ledge tops above Z 3000 grouped into 50 m areas, the 25
	// highest listed with how high, how many ledges and how many rare boxes are up there. This is
	// the list of tall buildings, towers and cliff-top arenas a tall climb leads to.
	struct Area { double x = 0, y = 0; float top = -1.0e9f, base = 1.0e9f; int ledges = 0, rare = 0; };
	static std::vector<Area> g_Areas;
	static void MapHighAreas()
	{
		std::unordered_map<long long, Area> cells;
		for (const FVector& v : g_At)
		{
			if (v.Z < 3000.0f) continue;
			const long long k = ((long long)floorf(v.X / 5000.0f) & 0xFFFFFFF) | (((long long)floorf(v.Y / 5000.0f) & 0xFFFFFFF) << 28);
			Area& a = cells[k];
			a.x += v.X; a.y += v.Y; a.ledges++;
			a.top = (std::max)(a.top, v.Z); a.base = (std::min)(a.base, v.Z);
		}
		// The rare boxes once (a class's weight worked out once), then each area against those.
		std::vector<FVector> rares;
		std::unordered_map<UClass*, bool> isRare;
		for (const Res::PropRec& p : Res::g_Props)
		{
			auto it = isRare.find(p.cls);
			if (it == isRare.end()) { bool r = false; Launch::ClassWeight(p.cls, &r); it = isRare.emplace(p.cls, r).first; }
			if (it->second) rares.push_back(p.loc);
		}
		for (auto& kv : cells)
		{
			Area a = kv.second;
			a.x /= a.ledges; a.y /= a.ledges;
			for (const FVector& r : rares)
				if (fabsf(r.X - (float)a.x) < 2500.0f && fabsf(r.Y - (float)a.y) < 2500.0f && r.Z > a.base - 200.0f) a.rare++;
			g_Areas.push_back(a);
		}
		std::sort(g_Areas.begin(), g_Areas.end(), [](const Area& l, const Area& r) { return l.top > r.top; });
		Logf("high areas: %d areas with ledge tops above Z 3000; the highest:", (int)g_Areas.size());
		for (size_t i = 0; i < g_Areas.size() && i < 25; i++)
		{
			const Area& a = g_Areas[i];
			Logf("high areas: (%.0f, %.0f) up to Z %.0f (ledges from Z %.0f), %d ledge tops, %d rare box(es)",
				a.x, a.y, a.top, a.base, a.ledges, a.rare);
		}
	}

	// The next step of a climb toward a goal: the highest ledge top within 30 m of the bot, between
	// 3 m and `budget` above it, that is no farther from the goal than the bot is. -1 if none.
	static int NextStep(const FVector& bot, const FVector& goal, float budget)
	{
		int best = -1; float bestScore = -1.0e9f;
		const float toGoal = Match::Dist2D(bot, goal);
		const int cx = (int)floorf(bot.X / 2000.0f), cy = (int)floorf(bot.Y / 2000.0f);
		for (int dx = -2; dx <= 2; dx++)
			for (int dy = -2; dy <= 2; dy++)
			{
				auto it = g_Grid.find(Cell((cx + dx) * 2000.0f + 1.0f, (cy + dy) * 2000.0f + 1.0f));
				if (it == g_Grid.end()) continue;
				for (int i : it->second)
				{
					const FVector& l = g_At[i];
					const float up = l.Z - bot.Z;
					if (up < 300.0f || up > budget || Match::Dist2D(l, bot) > 3000.0f || l.Z > goal.Z + 300.0f) continue;
					const float d = Match::Dist2D(l, goal);
					if (d > toGoal + 500.0f) continue;
					const float score = up - 0.5f * d;
					if (score > bestScore) { bestScore = score; best = i; }
				}
			}
		return best;
	}
}

// ---------------------------------------------------------------------------------------------
// Bouncer: the map's springboards, and every bounce measured. A springboard throws whoever lands
// on it by its BounceIntensity along its own up direction turned by OffsetRotation; how high and
// how far that carries a character is measured here from real bounces rather than assumed.
// ---------------------------------------------------------------------------------------------
namespace Bouncer
{
	struct Pad { FVector at; float intensity; FRotator offset; bool carry; UObject* comp; FRotator rot;
		bool measured; float mUp, mAcross; FVector mDir;      // the throw as measured (tilted pads)
		bool riverSide;                                        // water near it, and land again beyond it
		bool probed; };
	static std::vector<Pad> g_Pads;
	static size_t g_Next = 0;
	static bool g_Done = false, g_Logged = false;
	static UWorld* g_World = nullptr;
	static int g_Bounces = 0, g_Logs = 0;

	// The model, from bounces measured on the rig: thrown straight up at about 0.94 x intensity,
	// falling at about 3940 uu/s/s, with the run speed (800) carried across on a flat pad.
	static const float kGravity = 3940.0f, kRun = 800.0f;
	static bool Flat(const Pad& p) { return fabsf(p.offset.Pitch) < 1.0f && fabsf(p.offset.Roll) < 1.0f; }
	static float LaunchUp(const Pad& p) { return 0.94f * p.intensity; }
	static float Apex(const Pad& p) { const float v = LaunchUp(p); return v * v / (2.0f * kGravity); }
	static float AirTime(const Pad& p) { return 2.0f * LaunchUp(p) / kGravity; }
	static float Reach(const Pad& p) { return kRun * AirTime(p) * 0.8f; }   // across, back down at the pad's height

	// Crossings: a flat pad whose throw, run across in one of eight directions, starts on land,
	// passes over water and comes down on land. Found by sampling the throw against the ground,
	// one pad a frame, only for pads with water within reach.
	struct Crossing { int pad; FVector dir; FVector land; };
	static std::vector<Crossing> g_Crossings;
	static int g_RiverSide = 0, g_RiverLogs = 0, g_Estimated = 0;
	static size_t g_CrossNext = 0;
	static bool g_CrossDone = false;

	static void FindCrossingsOne();
	static const char* TablePath();
	static int PadAt(float x, float y, float z);

	// The crossings never change for a map, so the scan's result is kept in SweatyBotsCrossings.txt
	// next to the game ("pads N" then one "C px py pz dx dy lx ly lz" line per crossing) and loaded
	// instead of scanning again; a file for a different set of pads is ignored and rewritten.
	static char g_CrossPath[MAX_PATH] = {};
	static bool g_CrossTried = false;
	static const char* CrossPath()
	{
		if (!g_CrossPath[0])
		{
			strcpy_s(g_CrossPath, TablePath());
			char* dot = strrchr(g_CrossPath, '\\');
			if (dot) strcpy_s(dot + 1, MAX_PATH - (dot + 1 - g_CrossPath), "SweatyBotsCrossings.txt");
		}
		return g_CrossPath;
	}
	static bool LoadCrossings()
	{
		FILE* f = nullptr;
		if (fopen_s(&f, CrossPath(), "r") || !f) return false;
		int pads = 0;
		bool ok = fscanf_s(f, "pads %d", &pads) == 1 && pads == (int)g_Pads.size();
		float px, py, pz, dx, dy, lx, ly, lz;
		while (ok && fscanf_s(f, " C %f %f %f %f %f %f %f %f", &px, &py, &pz, &dx, &dy, &lx, &ly, &lz) == 8)
		{
			const int i = PadAt(px, py, pz);
			if (i >= 0) g_Crossings.push_back({ i, FVector(dx, dy, 0.0f), FVector(lx, ly, lz) });
		}
		fclose(f);
		return ok;
	}
	static void SaveCrossings()
	{
		FILE* f = nullptr;
		if (fopen_s(&f, CrossPath(), "w") || !f) return;
		fprintf(f, "pads %d\n", (int)g_Pads.size());
		for (const Crossing& c : g_Crossings)
		{
			const FVector& a = g_Pads[c.pad].at;
			fprintf(f, "C %.0f %.0f %.0f %.3f %.3f %.0f %.0f %.0f\n", a.X, a.Y, a.Z, c.dir.X, c.dir.Y, c.land.X, c.land.Y, c.land.Z);
		}
		fclose(f);
	}

	// Pads a frame until 0.4 ms is spent (each pad is up to a few dozen traces).
	static void FindCrossings()
	{
		if (g_CrossDone) return;
		if (!g_CrossTried && g_Done)
		{
			g_CrossTried = true;
			if (LoadCrossings())
			{
				g_CrossDone = true;
				Logf("bouncers: %d water crossing(s) loaded from %s", (int)g_Crossings.size(), CrossPath());
				return;
			}
			g_Crossings.clear();
		}
		const double t0 = NowMs();
		do FindCrossingsOne(); while (!g_CrossDone && g_Done && NowMs() - t0 < 0.4);
		if (g_CrossDone) SaveCrossings();
	}

	static void FindCrossingsOne()
	{
		if (g_CrossDone || !g_Done) return;
		if (g_CrossNext >= g_Pads.size())
		{
			g_CrossDone = true;
			int unmeasured = 0;
			for (const Pad& q : g_Pads) unmeasured += q.riverSide && !Flat(q) && !q.measured;
			Logf("bouncers: %d river-side springboards (water near, land beyond), %d of them tilted and not yet in the throw table", g_RiverSide, unmeasured);
			for (const Pad& q : g_Pads)
				if (q.riverSide && !Flat(q) && g_RiverLogs++ < 20)
					Logf("bouncers: river-side tilted pad at (%.0f, %.0f, %.0f) intensity %.0f tilt (%.0f, %.0f, %.0f)%s", q.at.X, q.at.Y, q.at.Z, q.intensity,
						q.offset.Pitch, q.offset.Yaw, q.offset.Roll, q.measured ? ", measured" : "");
			Logf("bouncers: %d water crossing(s) found (a throw that goes over water and lands on land; %d tilted pads' throws taken from a measured pad of the same tilt)",
				(int)g_Crossings.size(), g_Estimated);
			for (size_t i = 0; i < g_Crossings.size() && i < 12; i++)
			{
				const Crossing& c = g_Crossings[i]; const Pad& p = g_Pads[c.pad];
				Logf("bouncers: crossing from (%.0f, %.0f, %.0f) intensity %.0f toward (%.2f, %.2f), lands at (%.0f, %.0f, %.0f)",
					p.at.X, p.at.Y, p.at.Z, p.intensity, c.dir.X, c.dir.Y, c.land.X, c.land.Y, c.land.Z);
			}
			return;
		}
		const int pi = (int)g_CrossNext++;
		Pad& p = g_Pads[pi];
		{
			// River-side: in some direction, water within 30 m and land again within 80 m (a channel
			// with a far bank, not the open sea).
			FVector g0;
			if (!Flat(p) && Safety::GroundUnder(p.at, 300.0f, &g0) && Safety::IsLand(g0))
				for (int k = 0; k < 8 && !p.riverSide; k++)
				{
					const float a = k * 0.785f;
					bool water = false;
					for (float d = 1000.0f; d <= 8500.0f; d += 1500.0f)
					{
						FVector g;
						const bool land = Safety::GroundUnder(FVector(p.at.X + cosf(a) * d, p.at.Y + sinf(a) * d, p.at.Z + 500.0f), 0.0f, &g) && Safety::IsLand(g);
						if (!land) { if (d <= 3000.0f) water = true; else if (!water) break; }
						else if (water) { p.riverSide = true; break; }
					}
				}
			if (p.riverSide) g_RiverSide++;
		}
		if (!Flat(p))
		{
			// A tilted pad throws one way whatever the run: its measured throw, sampled against the
			// ground until it comes down. A pad never measured takes the throw of a measured pad
			// with the same tilt, its speed up scaled by intensity (the pitch -40 row along the
			// river measured 0.75 x intensity up and about 2960 across, the same direction).
			if (!p.measured)
			{
				for (const Pad& q : g_Pads)
					if (q.measured && q.intensity > 0.0f && fabsf(q.offset.Pitch - p.offset.Pitch) < 1.0f && fabsf(q.offset.Yaw - p.offset.Yaw) < 1.0f
						&& fabsf(q.offset.Roll - p.offset.Roll) < 1.0f && fabsf(q.rot.Yaw - p.rot.Yaw) < 1.0f)
					{
						p.mUp = q.mUp * p.intensity / q.intensity; p.mAcross = q.mAcross; p.mDir = q.mDir; p.measured = true;
						g_Estimated++;
						break;
					}
			}
			if (!p.measured || p.mAcross < 500.0f) return;
			FVector g0;
			if (!Safety::GroundUnder(p.at, 300.0f, &g0) || !Safety::IsLand(g0)) return;
			bool over = false;
			for (int st = 1; st <= 40; st++)
			{
				const float tt = st * 0.1f;
				const FVector at(p.at.X + p.mDir.X * p.mAcross * tt, p.at.Y + p.mDir.Y * p.mAcross * tt, p.at.Z + p.mUp * tt - 0.5f * kGravity * tt * tt);
				FVector gg;
				const bool land = Safety::GroundUnder(FVector(at.X, at.Y, at.Z + 100.0f), 0.0f, &gg) && Safety::IsLand(gg);
				if (!land) { over = true; continue; }
				if (gg.Z >= at.Z - 50.0f)   // down, on land
				{
					if (over) g_Crossings.push_back({ pi, p.mDir, gg });
					return;
				}
			}
			return;
		}
		FVector g;
		if (!Safety::GroundUnder(p.at, 300.0f, &g) || !Safety::IsLand(g)) return;   // the pad itself on land
		const float reach = Reach(p);
		if (reach < 800.0f) return;
		// Water within reach at all? Four quick looks.
		bool water = false;
		for (int k = 0; k < 4 && !water; k++)
		{
			const float a = k * 1.5708f + 0.785f;
			water = !Safety::GroundUnder(FVector(p.at.X + cosf(a) * reach * 0.5f, p.at.Y + sinf(a) * reach * 0.5f, p.at.Z + 300.0f), 0.0f, &g) || !Safety::IsLand(g);
		}
		if (!water) return;
		const float t = AirTime(p), vz = LaunchUp(p);
		for (int k = 0; k < 8; k++)
		{
			const float a = k * 0.785f;
			const FVector d(cosf(a), sinf(a), 0.0f);
			bool over = false, ok = true;
			for (int st = 1; st <= 5 && ok; st++)
			{
				const float tt = t * st / 6.0f;
				const FVector at(p.at.X + d.X * kRun * 0.8f * tt, p.at.Y + d.Y * kRun * 0.8f * tt, p.at.Z + vz * tt - 0.5f * kGravity * tt * tt);
				FVector gg;
				const bool land = Safety::GroundUnder(FVector(at.X, at.Y, at.Z + 100.0f), 0.0f, &gg) && Safety::IsLand(gg);
				if (!land) over = true;
				else if (gg.Z > at.Z) ok = false;   // something in the way of the throw
			}
			if (!ok || !over) continue;
			FVector landAt;
			if (!Safety::GroundUnder(FVector(p.at.X + d.X * reach, p.at.Y + d.Y * reach, p.at.Z + 500.0f), 0.0f, &landAt) || !Safety::IsLand(landAt)) continue;
			if (fabsf(landAt.Z - p.at.Z) > 800.0f) continue;
			g_Crossings.push_back({ pi, d, landAt });
		}
	}

	// The throw table: what each tilted pad was measured to do, kept in SweatyBotsPads.txt next to
	// the game, one line per pad ("x y z up across dirx diry"), loaded at the start of every match
	// and added to whenever a bounce off a pad not in it is seen.
	static char g_TablePath[MAX_PATH] = {};
	static int g_Loaded = 0, g_Learned = 0;
	static bool g_TableLoaded = false;

	static const char* TablePath()
	{
		if (!g_TablePath[0])
		{
			char exe[MAX_PATH] = {};
			GetModuleFileNameA(nullptr, exe, MAX_PATH);
			char* slash = strrchr(exe, '\\');
			if (slash) *(slash + 1) = 0;
			_snprintf_s(g_TablePath, sizeof(g_TablePath), _TRUNCATE, "%sSweatyBotsPads.txt", exe);
		}
		return g_TablePath;
	}

	static int PadAt(float x, float y, float z)
	{
		for (int i = 0; i < (int)g_Pads.size(); i++)
			if (fabsf(g_Pads[i].at.X - x) < 50.0f && fabsf(g_Pads[i].at.Y - y) < 50.0f && fabsf(g_Pads[i].at.Z - z) < 50.0f) return i;
		return -1;
	}

	static void LoadTable()
	{
		FILE* f = nullptr;
		if (fopen_s(&f, TablePath(), "r") || !f) return;
		float x, y, z, up, across, dx, dy;
		while (fscanf_s(f, "%f %f %f %f %f %f %f", &x, &y, &z, &up, &across, &dx, &dy) == 7)
		{
			const int i = PadAt(x, y, z);
			if (i < 0 || g_Pads[i].measured) continue;
			Pad& p = g_Pads[i];
			p.measured = true; p.mUp = up; p.mAcross = across; p.mDir = FVector(dx, dy, 0.0f);
			g_Loaded++;
		}
		fclose(f);
	}

	static void Learn(int pi, float up, float across, const FVector& dir)
	{
		Pad& p = g_Pads[pi];
		if (p.measured || Flat(p) || (up < 1450.0f && across < 1600.0f)) return;   // a flat pad's sideways throw is the run, not the pad
		p.measured = true; p.mUp = up; p.mAcross = across; p.mDir = dir;
		g_Learned++;
		FILE* f = nullptr;
		if (fopen_s(&f, TablePath(), "a") || !f) return;
		fprintf(f, "%.0f %.0f %.0f %.0f %.0f %.3f %.3f\n", p.at.X, p.at.Y, p.at.Z, up, across, dir.X, dir.Y);
		fclose(f);
	}

	// Test rigs only: put an idle bot 1.5 m over the next tilted pad every 20 s, to measure the throw.
	static size_t g_ProbeNext = 0;
	static ULONGLONG g_ProbeAt = 0;
	static int g_Probed = 0;
	static bool Probe(Bot& b, ULONGLONG now);

	// Pads located as many a frame as fit in 0.4 ms: each needs a call or two.
	static void Step(UWorld* world)
	{
		if (world != g_World) { g_World = world; g_Pads.clear(); g_Next = 0; g_Done = false; g_Logged = false; g_Bounces = 0; g_Crossings.clear(); g_CrossNext = 0; g_CrossDone = false; g_CrossTried = false; g_TableLoaded = false; }
		if (g_Done) { FindCrossings(); return; }
		if (!Res::g_InstDone) return;
		const double t0 = NowMs();
		const size_t end = Res::g_Springs.size();
		for (; g_Next < end && ((g_Next & 3) || NowMs() - t0 < 0.4); g_Next++)
		{
			UObject* c = Res::g_Springs[g_Next];
			if (!IsLive(c)) continue;
			USceneComponent_K2_GetComponentLocation_Params lp{};
			if (!Mem::Call(c, Res::Fn(Res::fCompLocation), &lp)) continue;
			Pad p{ lp.ReturnValue, 0.0f, FRotator(), false, c, FRotator(), false, 0.0f, 0.0f, FVector(), false, false };
			USceneComponent_K2_GetComponentRotation_Params rp{};
			if (Mem::Call(c, Res::Fn(Res::fCompRotation), &rp)) p.rot = rp.ReturnValue;
			if (Res::IsA(c, Res::cSpring))
			{
				const USheikSpringboardComponent* sc = (const USheikSpringboardComponent*)c;
				p.intensity = sc->BounceIntensity; p.offset = sc->OffsetRotation; p.carry = sc->bCarryHorizontalMovement;
			}
			else
			{
				const USheikSpringboardStaticMeshComp* sc = (const USheikSpringboardStaticMeshComp*)c;
				p.intensity = sc->BounceIntensity; p.offset = sc->OffsetRotation; p.carry = sc->bCarryHorizontalMovement;
			}
			if (p.intensity > 0.0f) g_Pads.push_back(p);
		}
		if (g_Next < Res::g_Springs.size()) return;
		if (!g_TableLoaded) { g_TableLoaded = true; return; }   // the throw table on the next frame, not this one
		LoadTable();
		g_Done = true;
		FVector c; float r;
		int inRing = 0, aimed = 0; float lo = 1.0e9f, hi = 0.0f;
		const bool ring = Match::FirstRing(&c, &r);
		for (const Pad& p : g_Pads)
		{
			if (ring && Match::Dist2D(p.at, c) < r) inRing++;
			if (p.offset.Pitch != 0.0f || p.offset.Roll != 0.0f) aimed++;
			lo = (std::min)(lo, p.intensity); hi = (std::max)(hi, p.intensity);
		}
		Logf("bouncers: %d springboards with a bounce (%d tilted by OffsetRotation, %d of those in the throw table %s), intensity %.0f to %.0f",
			(int)g_Pads.size(), aimed, g_Loaded, TablePath(), g_Pads.empty() ? 0.0f : lo, hi);
		(void)inRing;
	}

	static int Nearest(const FVector& at, float maxPlan, float maxUp)
	{
		int best = -1; float bd = maxPlan;
		for (int i = 0; i < (int)g_Pads.size(); i++)
		{
			const float dz = at.Z - g_Pads[i].at.Z;
			if (dz < -100.0f || dz > maxUp) continue;
			const float d = Match::Dist2D(at, g_Pads[i].at);
			if (d < bd) { bd = d; best = i; }
		}
		return best;
	}

	// ---- Bounce unstick: a bot that goes up and comes back down without getting anywhere ----
	// The shape of the motion is the whole trigger. A bot launched upward three times without ever
	// getting three metres from where the stretch opened is bouncing on something it cannot leave:
	// a springboard it lands straight back on, or the jumping its tree does when it is trapped
	// against a bush, a prop or a wall. No pad is involved in the test, so the same rule catches
	// both. The kit's own stuck detector never sees these, because every launch is a state change
	// and a state change resets that detector's anchor.
	//
	// It is then held at full movement input until it has got somewhere: full input, not a nudge,
	// because leaving needs horizontal momentum. The direction is the one it faces, or the nearest
	// turn of that, the first with land beyond it and nothing solid in it. Land first: a push into
	// the water is worse than the loop it is fixing. Then clear: a bot caught on a bush and pushed
	// into the bush stays caught. A direction with land but something solid in it is used only if
	// no clear one has land, and if none has land at all nothing is pushed and the bot is left
	// alone. The kit's own water guard is still there behind this, for the movement the push gives.
	namespace Unstick
	{
		static const int kRises = 3;              // upward launches from one spot = bouncing on the spot
		static const int kRisesFight = 6;         // in a fight, where a knock-up looks the same: twice the rope
		static const float kSpotCm = 400.0f;      // launches this close to the first of a cluster are the same spot
		static const ULONGLONG kMinSpanMs = 1500; // a cluster younger than this is one jump arc, not a loop
		static const ULONGLONG kMaxSpanMs = 20000;// and one older than this is a bot that jumps now and then
		static const float kRiseVz = 400.0f;      // upward speed that counts as a launch (a jump is 1250, a pad more)
		static const float kCheckCm = 400.0f;     // how far ahead of the bot the way-out checks look
		static const float kMovedCm = 500.0f;     // and how far it has to get before the push is over
		static const ULONGLONG kHoldMs = 6000;    // a push that lasts this long is given up on

		static int g_Pushed = 0, g_Left = 0, g_Held = 0, g_Turned = 0, g_Excused = 0;
		// One budget per kind of line, so the frequent ones cannot spend the budget of the ones that
		// matter: a match where the near-miss line ran first printed no fire and no excuse at all.
		static int g_LogFire = 0, g_LogOutcome = 0, g_LogMiss = 0, g_LogExcused = 0;

		// Is the way ahead clear at chest height? The trace starts in front of the bot so that what
		// it finds is never its own capsule.
		static bool ClearAhead(const Bot& b, const FVector& d)
		{
			if (!KismetSystemLibrary) return true;   // no trace to be had: the land test decides alone
			FHitResult hit;
			TArray<AActor*> ignore;
			const FVector from(b.loc.X + d.X * 60.0f, b.loc.Y + d.Y * 60.0f, b.loc.Z + 40.0f);
			const FVector to(from.X + d.X * kCheckCm, from.Y + d.Y * kCheckCm, from.Z);
			if (!KismetSystemLibrary->LineTraceSingle((UObject*)Bots::g_World, from, to, ETraceTypeQuery::TraceTypeQuery1, false, ignore,
					EDrawDebugTrace::None, &hit, true, FLinearColor(1, 0, 0, 1), FLinearColor(0, 1, 0, 1), 0.0f))
				return true;
			if (!hit.bBlockingHit) return true;
			return hit.Actor.Get() == (AActor*)b.pawn;
		}

		// Land, not water, beyond this direction. The same test the water guard uses.
		static bool LandAhead(const Bot& b, const FVector& d)
		{
			FVector g;
			const FVector at(b.loc.X + d.X * kCheckCm, b.loc.Y + d.Y * kCheckCm, b.loc.Z);
			return Safety::GroundUnder(at, 300.0f, &g) && Water::SafeGround(g);
		}

		// The way out: the direction it faces, then the nearest turns of it, the first with land
		// beyond and nothing solid in the way. Empty when no way round has land, in which case the
		// push is not made.
		static FVector PushDir(const Bot& b)
		{
			static const float kTurns[] = { 0.0f, 45.0f, -45.0f, 90.0f, -90.0f, 180.0f };
			const float deg = 0.0174533f;
			float yaw = 0.0f;
			if (b.pawn->RootComponent) yaw = b.pawn->RootComponent->RelativeRotation.Yaw * deg;
			FVector solid;
			for (float t : kTurns)
			{
				const float a = yaw + t * deg;
				const FVector d(cosf(a), sinf(a), 0.0f);
				if (!LandAhead(b, d)) continue;
				if (ClearAhead(b, d)) { if (t != 0.0f) g_Turned++; return d; }
				if (solid.X == 0.0f && solid.Y == 0.0f) solid = d;
			}
			if (solid.X != 0.0f || solid.Y != 0.0f) { g_Turned++; return solid; }   // into the bush before the river
			g_Turned++;
			return FVector();
		}

		// Every frame, on the velocity the bot ended the last one with. Launches that come from the
		// same place are counted as one cluster: the anchor is the first launch of the cluster and it
		// does not move, so a bot that jumps while running drifts off it on the second or third jump
		// and starts again, while a bot bouncing on a car roof, a bush or a springboard keeps landing
		// inside it. Nothing has to be detected for this to work, which is the point: the situations it
		// exists for are the ones the bot's own state hides.
		static void Drift(Bot& b, ULONGLONG now)
		{
			if (!Cfg::BounceUnstick) return;
			// Going up a wall on purpose is not bouncing.
			if (b.state == State::Climbing || b.state == State::Mantling) { b.driftRises = 0; return; }
			if (!(b.vel.Z > kRiseVz && b.prevVz <= kRiseVz)) return;

			if (b.driftRises > 0 && Match::Dist2D(b.loc, b.driftFrom) <= kSpotCm && now - b.driftAt <= kMaxSpanMs)
			{
				b.driftRises++;
			}
			else
			{
				// A cluster that got as far as one short of the count and then launched from somewhere
				// else: the near miss, and the one line that says the rule is looking at the right
				// thing. Its own budget, so it cannot spend the fire and excuse lines'.
				if (b.driftRises >= kRises - 1 && g_LogMiss++ < 20)
					Logf("bounce unstick: bot %d went up %d time(s) at (%.0f, %.0f, %.0f) and then launched %.1f m away: not stuck, left alone",
						b.pawn->InternalIndex, b.driftRises, b.driftFrom.X, b.driftFrom.Y, b.driftFrom.Z,
						Match::Dist2D(b.loc, b.driftFrom) / 100.0f);
				b.driftRises = 1; b.driftFrom = b.loc; b.driftAt = now;
				return;
			}
			if (now - b.driftAt < kMinSpanMs) return;

			// A fight looks like this from outside: a knock-up is a launch and a jump at the target is
			// another. So a bot in a fight gets twice the rope, and then it is pushed like any other:
			// six launches from one spot is not a fight, it is a bot that cannot get off something.
			if (b.engaged && b.driftRises == kRises)
			{
				g_Excused++;
				if (g_LogExcused++ < 20)
					Logf("bounce unstick: bot %d has gone up %d times at (%.0f, %.0f, %.0f) but is in a fight: %d more launches from here and it is pushed anyway",
						b.pawn->InternalIndex, kRises, b.driftFrom.X, b.driftFrom.Y, b.driftFrom.Z, kRisesFight - kRises);
			}
			if (b.driftRises < (b.engaged ? kRisesFight : kRises)) return;

			const int rises = b.driftRises;
			const ULONGLONG span = now - b.driftAt;
			b.driftRises = 0;
			const FVector dir = PushDir(b);
			if (dir.X == 0.0f && dir.Y == 0.0f)
			{
				if (g_LogFire++ < 40)
					Logf("bounce unstick: bot %d went up %d times in %.1f s at (%.0f, %.0f, %.0f) and there is no land any way round it: left alone",
						b.pawn->InternalIndex, rises, span / 1000.0, b.loc.X, b.loc.Y, b.loc.Z);
				return;
			}
			b.pushing = true; b.pushAt = now; b.pushFrom = b.loc; b.pushDir = dir;
			g_Pushed++;
			if (g_LogFire++ < 40)
				Logf("bounce unstick: bot %d went up %d times in %.1f s from (%.0f, %.0f, %.0f)%s, state %d: holding full input at (%.2f, %.2f) until it is somewhere else",
					b.pawn->InternalIndex, rises, span / 1000.0, b.driftFrom.X, b.driftFrom.Y, b.driftFrom.Z,
					b.engaged ? " while in a fight" : "", (int)b.state, dir.X, dir.Y);
		}

		// Every frame: true when the unstick owns this frame's movement input. The push is held until
		// the bot has got somewhere, the hold runs out, or a fight takes it back.
		static bool Drive(Bot& b, ULONGLONG now)
		{
			if (!b.pushing) return false;
			// A fight no longer takes the push back. The one way the trigger fires for a bot in a fight
			// is six launches from one spot, and handing the input back at that point is what left the
			// bot on the car: it went straight back to jumping at what it could not reach.
			const float moved = Match::Dist2D(b.loc, b.pushFrom);
			if (moved > kMovedCm || now - b.pushAt > kHoldMs)
			{
				const bool got = moved > kMovedCm;
				b.pushing = false;
				if (got) g_Left++; else g_Held++;
				if (g_LogOutcome++ < 40)
					Logf("bounce unstick: bot %d %s after %.1f s of full input, %.1f m from where the push began, now (%.0f, %.0f, %.0f)",
						b.pawn->InternalIndex, got ? "got somewhere" : "could not get anywhere",
						(now - b.pushAt) / 1000.0, moved / 100.0f, b.loc.X, b.loc.Y, b.loc.Z);
				return false;
			}
			Bots::Input(b, b.pushDir);
			return true;
		}
	}

	// Every frame: the stuck-bouncing test, then a bot thrown upward near a pad has bounced. The apex
	// and the travel are recorded when it stops rising.
	static void Watch(Bot& b, ULONGLONG now)
	{
		// The stuck-bouncing test runs first, on the velocity as it stands: it is the only thing in
		// here that acts, and it does not depend on anything below it.
		Unstick::Drift(b, now);
		if (b.bouncePad < 0)
		{
			// Faster up than the standard jump (1250) gives, from nearly still: a pad threw it.
			const float vxy = sqrtf(b.vel.X * b.vel.X + b.vel.Y * b.vel.Y);
			if ((b.vel.Z > 1450.0f && b.prevVz < 400.0f) || (vxy > 1600.0f && b.prevVxy < 900.0f && b.vel.Z > 200.0f))
			{
				const int pad = Nearest(b.loc, 600.0f, 400.0f);
				if (pad >= 0)
				{
					b.bouncePad = pad; b.bounceFrom = b.loc; b.bounceAt = now;
					b.bounceVz = b.vel.Z; b.bounceVxy = sqrtf(b.vel.X * b.vel.X + b.vel.Y * b.vel.Y);
					b.bounceDirXY = b.bounceVxy > 1.0f ? FVector(b.vel.X / b.bounceVxy, b.vel.Y / b.bounceVxy, 0.0f) : FVector();
					g_Bounces++;
				}
			}
		}
		else if (b.vel.Z <= 0.0f || now - b.bounceAt > 6000)
		{
			const Pad& p = g_Pads[b.bouncePad];
			Learn(b.bouncePad, b.bounceVz, b.bounceVxy, b.bounceDirXY);
			if (g_Logs++ < 40)
				Logf("bounce: pad (%.0f, %.0f, %.0f) intensity %.0f tilt (%.0f, %.0f, %.0f) pad rotation (%.0f, %.0f, %.0f): thrown at %.0f up and %.0f across toward (%.2f, %.2f); %.1f m up and %.1f m across at the top after %.1f s",
					p.at.X, p.at.Y, p.at.Z, p.intensity, p.offset.Pitch, p.offset.Yaw, p.offset.Roll, p.rot.Pitch, p.rot.Yaw, p.rot.Roll, b.bounceVz, b.bounceVxy,
					b.bounceDirXY.X, b.bounceDirXY.Y,
					(b.loc.Z - b.bounceFrom.Z) / 100.0f, Match::Dist2D(b.loc, b.bounceFrom) / 100.0f, (now - b.bounceAt) / 1000.0);
			b.bouncePad = -1;
		}
		b.prevVz = b.vel.Z;
		b.prevVxy = sqrtf(b.vel.X * b.vel.X + b.vel.Y * b.vel.Y);
	}
}

// ---------------------------------------------------------------------------------------------
// Errand: going up on purpose.
//
// The game's own loot search only picks items its mesh can reach, so a bot on the street never
// decides to go up a building for the rare boxes on its roof, and a bot whose target is on a roof
// stands under it (a move goal straight overhead reads as already reached). An errand covers
// both: the bot's tree is stopped, the bot walks to the foot of the building on the mesh (the
// path stops as near the goal as the mesh allows), pushes at the wall, presses climb, the climb
// drive takes it up, and on the roof its tree is restarted with the goal now in reach. Any hit,
// any move, a minute gone, or water ahead ends an errand, and its tree is always restarted.
// ---------------------------------------------------------------------------------------------
namespace Errand
{
	static int g_Bounce[3] = {}, g_BounceLanded[3] = {}, g_AirDodges = 0, g_Elbows = 0, g_BounceChase = 0, g_BounceTrace = 0, g_BlockTrace = 0, g_CrossLogs = 0;
	static int g_Active = 0, g_Started = 0, g_Done = 0, g_Aborted = 0, g_Logs = 0, g_Jumps = 0, g_FootsReachable = 0, g_FootTrace = 0, g_FootsLevel = 0, g_Stages = 0, g_Rests = 0, g_RestLogs = 0;
	static int g_PlaceErrands[64] = {};
	static UWorld* g_World = nullptr;

	static UObject* Brain(const Bot& b)
	{
		UObject* br = (UObject*)((AAIController*)b.ctrl)->BrainComponent;
		return IsLive(br) ? br : nullptr;
	}

	// The face of whatever stands between the bot and a goal above it, and the ground just outside
	// that face: traced from the bot's side in toward the goal, a little below the goal's height,
	// so the hit is the outside wall facing the bot.
	// Up to four faces are tried (the one facing the bot, 60 degrees either side, and the far
	// side), and the foot kept is the nearest one the walk mesh fully reaches; with none reachable,
	// the first face found. A foot the bot cannot walk to was the commonest way errands failed.
	// How much wall the bot can climb now: 12.5 s of moving climb per 100 stamina at about 5 m/s,
	// with a margin, so about 0.6 m a point of stamina.
	static float ClimbBudget(const Bot& b)
	{
		return (std::max)(0.0f, ((AIGCharacter*)b.pawn)->Stamina) * 60.0f;
	}

	static bool FindFoot(Bot& b)
	{
		b.errandHasWall = false;
		b.hasWaypoint = false;
		if (b.errand >= 3) return false;
		// A goal higher than one stamina bar reaches is climbed in stages, ledge to ledge.
		FVector goal = b.errandDest;
		if (goal.Z - b.loc.Z > ClimbBudget(b))
		{
			const int step = Ledges::NextStep(b.loc, goal, ClimbBudget(b));
			if (step >= 0) { goal = Ledges::g_At[step]; b.waypoint = goal; b.hasWaypoint = true; g_Stages++; }
		}
		const FVector savedDest = b.errandDest;
		b.errandDest = goal;
		struct Restore { Bot& b; FVector d; ~Restore() { b.errandDest = d; } } restore{ b, savedDest };
		const float plan = Match::Dist2D(b.loc, b.errandDest);
		if (plan < 1.0f) return false;

		// First: the wall between the bot and the goal at the bot's own height. Its foot is on the
		// bot's level, so it can walk there; a face found near the goal's height usually has its
		// foot on a ledge with no mesh at all (the trace showed "no path" for most of those).
		{
			const FVector from(b.loc.X, b.loc.Y, b.loc.Z + 60.0f), to(b.errandDest.X, b.errandDest.Y, b.loc.Z + 60.0f);
			FHitResult hit;
			if (Safety::Trace(from, to, &hit))
			{
				const float nl = sqrtf(hit.ImpactNormal.X * hit.ImpactNormal.X + hit.ImpactNormal.Y * hit.ImpactNormal.Y);
				FVector g;
				if (nl > 0.5f)
				{
					const FVector wn(hit.ImpactNormal.X / nl, hit.ImpactNormal.Y / nl, 0.0f);
					if (Safety::GroundUnder(FVector(hit.ImpactPoint.X + wn.X * 120.0f, hit.ImpactPoint.Y + wn.Y * 120.0f, b.loc.Z + 60.0f), 0.0f, &g)
						&& Safety::IsLand(g) && fabsf(g.Z - (b.loc.Z - 90.0f)) < 300.0f)
					{
						b.errandFoot = g; b.errandWallN = wn; b.errandHasWall = true;
						g_FootsLevel++;
						return true;
					}
				}
			}
		}

		const float a0 = atan2f(b.loc.Y - b.errandDest.Y, b.loc.X - b.errandDest.X);
		const float z = (std::max)(b.loc.Z + 200.0f, b.errandDest.Z - 300.0f);
		static const float kTry[] = { 0.0f, 1.047f, -1.047f, 3.1416f };
		float bestLen = 1.0e12f;
		bool first = true, reachable = false;
		for (float off : kTry)
		{
			const FVector out(cosf(a0 + off), sinf(a0 + off), 0.0f);
			FHitResult hit;
			if (!Safety::Trace(FVector(b.errandDest.X + out.X * 6000.0f, b.errandDest.Y + out.Y * 6000.0f, z), FVector(b.errandDest.X, b.errandDest.Y, z), &hit)) continue;
			const float nl = sqrtf(hit.ImpactNormal.X * hit.ImpactNormal.X + hit.ImpactNormal.Y * hit.ImpactNormal.Y);
			if (nl < 0.5f) continue;   // a floor or a ceiling, not a wall
			const FVector wn(hit.ImpactNormal.X / nl, hit.ImpactNormal.Y / nl, 0.0f);
			FVector g;
			if (!Safety::GroundUnder(FVector(hit.ImpactPoint.X + wn.X * 120.0f, hit.ImpactPoint.Y + wn.Y * 120.0f, hit.ImpactPoint.Z), 0.0f, &g)
				|| !Safety::IsLand(g) || g.Z > b.errandDest.Z - 200.0f) continue;
			float len = 0.0f;
			const bool ok = Nav::PathTo(b.loc, g, b.pawn, &len);
			if (Cfg::ClimbTrace && g_FootTrace < 120)
			{
				g_FootTrace++;
				Logf("foot trace: bot %d at (%.0f, %.0f, %.0f) goal Z %.0f: wall at (%.0f, %.0f, %.0f), foot Z %.0f, path %s (%d points%s, %.0f m)",
					b.pawn->InternalIndex, b.loc.X, b.loc.Y, b.loc.Z, b.errandDest.Z, hit.ImpactPoint.X, hit.ImpactPoint.Y, hit.ImpactPoint.Z, g.Z,
					ok ? "complete" : "no", Nav::g_LastPathPoints, Nav::g_LastPathPartial ? ", partial" : "", len / 100.0f);
			}
			if ((ok && (!reachable || len < bestLen)) || (first && !reachable))
			{
				b.errandFoot = g; b.errandWallN = wn; b.errandHasWall = true;
				if (ok) { reachable = true; bestLen = len; }
				first = false;
			}
		}
		if (reachable) g_FootsReachable++;
		return b.errandHasWall;
	}

	// The way down from a mesh island (a tower top, a raised plaza): the nearest drop of 8 m or
	// more onto land, in the ring's general direction, found by sampling the ground round the bot
	// (16 directions at 6, 12, 20 and 30 m). The bot paths to its edge and walks or jumps off.
	static bool FindEdge(Bot& b)
	{
		b.errandHasWall = false;
		const float toRing = atan2f(b.errandDest.Y - b.loc.Y, b.errandDest.X - b.loc.X);
		static const float kDist[] = { 600.0f, 1200.0f, 2000.0f, 3000.0f };
		float best = 1.0e9f;
		for (float d : kDist)
			for (int k = 0; k < 16; k++)
			{
				const float a = toRing + k * 0.3927f;
				float off = fabsf(remainderf(a - toRing, 6.2832f));
				if (off > 1.75f) continue;   // not back the way it came
				const FVector at(b.loc.X + cosf(a) * d, b.loc.Y + sinf(a) * d, b.loc.Z + 200.0f);
				FVector g;
				if (!Safety::GroundUnder(at, 0.0f, &g) || !Safety::IsLand(g) || g.Z > b.loc.Z - 800.0f) continue;
				const float score = d + off * 1000.0f;
				if (score >= best) continue;
				best = score;
				// Path to just short of the edge; push outward from there.
				b.errandFoot = FVector(b.loc.X + cosf(a) * (d - 300.0f), b.loc.Y + sinf(a) * (d - 300.0f), b.loc.Z);
				b.errandWallN = FVector(-cosf(a), -sinf(a), 0.0f);
				b.errandHasWall = true;
			}
		return b.errandHasWall;
	}

	static void MoveTo(Bot& b)
	{
		AAIController_MoveToLocation_Params mp{};
		mp.Dest = b.errandHasWall ? b.errandFoot : b.errandDest; mp.AcceptanceRadius = 100.0f; mp.bStopOnOverlap = false; mp.bUsePathfinding = true;
		// A box's own origin is inside its collision: project that goal onto the mesh.
		// (and a springboard's run-up point, which can sit just off the mesh at a river bank).
		mp.bProjectDestinationToNavigation = b.errand >= 4; mp.bCanStrafe = false; mp.FilterClass = nullptr; mp.bAllowPartialPath = true;
		Mem::Call(b.ctrl, Res::Fn(Res::fMoveToLocation), &mp);
	}

	static void Start(Bot& b, uint8_t kind, const FVector& dest, int place, ULONGLONG now, bool stopBrain = true)
	{
		// The mark and the two returns below it: Start can come back having done nothing (no brain, or
		// the tree's logic would not stop), and the mark is what the freeze line prints as "ours last",
		// so it used to record a bot as right after starting an errand that never started. Marked only
		// once the errand is really on.
		// A fight errand (up after the target, the elbow drop, the bounce after a thrown target)
		// keeps the tree's brain running: the bot must be able to attack on the way and when it
		// arrives. Loot and ring errands stop it, because the tree would loot or path over them.
		if (stopBrain)
		{
			UObject* br = Brain(b);
			if (!br) return;
			UBrainComponent_StopLogic_Params sp{};
			sp.Reason = FString(L"SweatyBots errand");
			if (!Mem::Call(br, Res::Fn(Res::fStopLogic), &sp)) return;
			b.brainStopped = true;
		}
		else b.brainStopped = false;
		SB_MARK(b, "an errand started");
		b.errand = kind; b.errandPhase = 0; b.errandPlace = place; b.errandClimbs = 0;
		b.errandDest = dest; b.errandAt = b.phaseAt = now; b.slowSince = 0;
		if (place >= 0 && place < 64) g_PlaceErrands[place]++;
		g_Active++; g_Started++;
		if (kind == 3) FindEdge(b); else FindFoot(b);
		MoveTo(b);
		if (kind == 3)
		{
			// The way back from a tower top can be a long drop.
			ASheikAICharacterController_ToggleFallDamageEnabled_Params fp{ false };
			if (Mem::Call(b.ctrl, Res::Fn(Res::fToggleFallDamage), &fp)) { b.fallDamageOff = true; b.fallDamageOffAt = now; }
		}
		if (g_Logs++ < 30)
			Logf("errand: a bot at (%.0f, %.0f, %.0f) is going %s at (%.0f, %.0f, %.0f)", b.loc.X, b.loc.Y, b.loc.Z,
				kind == 1 ? "up to the rare boxes" : kind == 2 ? "up after the one it is fighting" : kind == 3 ? "back into the ring, toward its centre" :
				kind == 4 ? "to open the rare box" : kind == 5 ? "to a springboard, to bounce up" : kind == 6 ? "to a springboard, to cross the water" :
				kind == 7 ? "to a springboard, for an elbow drop" : "to its next-ring rotation point",
				dest.X, dest.Y, dest.Z);
	}

	// How errands end, by kind (1 loot, 2 chase, 3 ring) and reason, for the report.
	static const char* const kReasons[] = { "done", "hit", "moved", "timeout", "target gone", "no wall", "no way down",
		"drop ahead", "no foot", "water", "storm", "other", "no bounce", "came down short" };
	static const int kReasonCount = 14;
	static int g_Ends[9][kReasonCount] = {};
	static int ReasonOf(const char* why, bool done)
	{
		if (done) return 0;
		static const char* const kKeys[] = { "", "hit", "moved", "minute", "gone", "climbable wall", "way down", "drop", "foot", "water", "storm" };
		if (strstr(why, "reach the box") || strstr(why, "springboard")) return 8;   // counted with "no foot"
		if (strstr(why, "open the box")) return 11;
		if (strstr(why, "never got the bounce")) return 12;
		if (strstr(why, "came down short")) return 13;
		for (int i = 1; i < 11; i++) if (strstr(why, kKeys[i])) return i;
		return 11;
	}

	static void End(Bot& b, const char* why, bool done, ULONGLONG now)
	{
		if (!b.errand) return;
		g_Ends[b.errand < 9 ? b.errand : 0][ReasonOf(why, done)]++;
		if (b.errand == 4) Mem::Call(b.ctrl, Res::Fn(Res::fReleaseInteractable), nullptr);
		if (b.resting) { Mem::Call(b.ctrl, Res::Fn(Res::fReleaseBlock), nullptr); b.resting = false; }
		b.hasWaypoint = false;
		Mem::Call(b.ctrl, Res::Fn(Res::fStopMovement), nullptr);
		SB_MARK(b, "an errand ended");
		if (UObject* br = Brain(b)) { if (b.brainStopped) Mem::Call(br, Res::Fn(Res::fRestartLogic), nullptr); }
		b.brainStopped = false;
		if (done) g_Done++; else g_Aborted++;
		if (done && b.errand == 1) { b.topZ = b.loc.Z; b.topAt = now; b.wantTopLoot = true; }   // for the probe: loot taken up here counts
		if (g_Logs++ < 60)
			Logf("errand: %s at (%.0f, %.0f, %.0f) after %.0f s and %d climb(s): %s", done ? "done" : "ended", b.loc.X, b.loc.Y, b.loc.Z,
				(now - b.errandAt) / 1000.0, b.errandClimbs, why);
		b.errand = 0; b.errandEnd = now;
		g_Active--;
	}

	// A climb that ended with the feet down, from Climb::OnEnter.
	static void ClimbTopped(Bot& b, ULONGLONG now)
	{
		if (!b.errand) return;
		if (b.errand >= 5 && b.errand <= 7) { b.wantTopLoot = true; End(b, "climbed up from the bounce", true, now); return; }
		b.errandClimbs++;
		b.errandPhase = 0; b.phaseAt = now; b.slowSince = 0;
		// On a ledge with little stamina left and more to climb: hold block until it is back.
		const AIGCharacter* ch = (const AIGCharacter*)b.pawn;
		if (b.errand <= 2 && b.errandDest.Z - b.loc.Z > 300.0f && ch->Stamina < 0.6f * (std::max)(ch->MaxStamina, 1.0f))
		{
			Mem::Call(b.ctrl, Res::Fn(Res::fPressBlock), nullptr);
			b.resting = true; b.restAt = now; g_Rests++;
			return;
		}
		FindFoot(b);   // the next wall up, from this roof
		MoveTo(b);
	}

	static FVector PushDir(const Bot& b, ULONGLONG now)
	{
		static const float kSweep[] = { 0.0f, 0.87f, -0.87f, 1.75f, -1.75f };
		const int step = (int)((now - b.phaseAt) / 1600) % 5;
		float a;
		if (b.errandHasWall) a = atan2f(-b.errandWallN.Y, -b.errandWallN.X);   // straight into the wall that leads up
		else
		{
			if (Match::Dist2D(b.errandDest, b.loc) < 1.0f) return FVector();
			a = atan2f(b.errandDest.Y - b.loc.Y, b.errandDest.X - b.loc.X);
		}
		a += kSweep[step];
		return FVector(cosf(a), sinf(a), 0.0f);
	}

	// ---- Bounce errands: 5 up to a high place (or after a target that bounced), 6 across the
	// water, 7 an elbow drop on the one it is fighting. Walk to a point behind the pad, run across
	// it toward the goal, dodge once in the air just after the throw (extra height and reach), steer
	// toward the goal in the air, and land there or grab its wall (the climb takes over).
	static void StartBounce(Bot& b, uint8_t kind, int pad, const FVector& goal, ULONGLONG now, bool stopBrain = true)
	{
		const Bouncer::Pad& p = Bouncer::g_Pads[pad];
		const float plan = Match::Dist2D(goal, p.at);
		b.bounceDir = plan > 50.0f ? FVector((goal.X - p.at.X) / plan, (goal.Y - p.at.Y) / plan, 0.0f) : FVector(1.0f, 0.0f, 0.0f);
		b.errandPad = pad; b.airborne = false; b.airDodged = false; b.elbowDone = false; b.padJumpAt = 0; b.padTries = 0;
		// Walk first to a point 5 m behind the pad, so the run across it heads for the goal.
		Start(b, kind, FVector(p.at.X - b.bounceDir.X * 500.0f, p.at.Y - b.bounceDir.Y * 500.0f, p.at.Z), -1, now, stopBrain);
		if (b.errand != kind) return;   // Start can fail: the counter counts bounces that began, not attempts
		b.waypoint = goal;   // the real goal, kept here for the air steering
		g_Bounce[kind - 5]++;
	}

	// On a visit, for a bounce errand on its feet.
	static void BounceVisit(Bot& b, ULONGLONG now)
	{
		const Bouncer::Pad& p = Bouncer::g_Pads[b.errandPad];
		if (b.airborne)
		{
			// Back down: on the goal (or near it), or short of it.
			const FVector goal = b.waypoint;
			bool there = Match::Dist2D(b.loc, goal) < 600.0f && b.loc.Z > goal.Z - 300.0f;
			// A crossing has worked if it came down on land well past the pad in the throw's
			// direction (the air dodge carries a bot past the estimated landing).
			if (b.errand == 6)
			{
				FVector g;
				const float past = (b.loc.X - p.at.X) * b.bounceDir.X + (b.loc.Y - p.at.Y) * b.bounceDir.Y;
				there = past > 2000.0f && Safety::GroundUnder(b.loc, 100.0f, &g) && Safety::IsLand(g);
				if (there && g_CrossLogs++ < 20)
					Logf("bouncers: a bot crossed the water from the pad at (%.0f, %.0f, %.0f) and came down at (%.0f, %.0f, %.0f), %.0f m on",
						p.at.X, p.at.Y, p.at.Z, b.loc.X, b.loc.Y, b.loc.Z, past / 100.0f);
			}
			if (b.errand == 5 && b.loc.Z > goal.Z - 300.0f) b.wantTopLoot = true;
			const int kind = b.errand;
			End(b, there ? "landed where it was going" : (kind == 7 ? "elbow drop over" : "came down short"), there || kind == 7, now);
			if (there) g_BounceLanded[kind - 5]++;
			return;
		}
		const float toPad = Match::Dist2D(b.loc, p.at);
		if (Cfg::ClimbTrace && g_BounceTrace < 300 && b.errand == 6 && b.errandPhase == 0)
		{
			AAIController_GetMoveStatus_Params ts{};
			Mem::Call(b.ctrl, Res::Fn(Res::fGetMoveStatus), &ts);
			g_BounceTrace++;
			Logf("cross trace: bot %d walking at (%.0f, %.0f, %.0f) to the run-up (%.0f, %.0f, %.0f), pad %.0f away, path status %d, speed %.0f",
				b.pawn->InternalIndex, b.loc.X, b.loc.Y, b.loc.Z, b.errandDest.X, b.errandDest.Y, b.errandDest.Z, toPad, (int)ts.ReturnValue,
				sqrtf(b.vel.X * b.vel.X + b.vel.Y * b.vel.Y));
		}
		if (now - b.errandAt > 25000) { End(b, "could not reach the springboard (foot)", false, now); return; }
		if (b.errandPhase == 0)
		{
			AAIController_GetMoveStatus_Params ms{};
			const bool moving = Mem::Call(b.ctrl, Res::Fn(Res::fGetMoveStatus), &ms) && ms.ReturnValue == EPathFollowingStatus::Moving;
			if (Match::Dist2D(b.loc, b.errandDest) < 250.0f || (!moving && toPad < 1500.0f))
			{
				Mem::Call(b.ctrl, Res::Fn(Res::fStopMovement), nullptr);
				b.errandPhase = 1; b.phaseAt = now;   // the run-up (Drive)
			}
			else
			{
				// No path, or a path it is stuck on: within 50 m, straight there (phase 3, Drive),
				// stopping at water; else ask again.
				const float sp = sqrtf(b.vel.X * b.vel.X + b.vel.Y * b.vel.Y);
				if (sp < 30.0f) { if (!b.slowSince) b.slowSince = now; } else b.slowSince = 0;
				const bool stuck = (!moving && now - b.phaseAt > 1500) || (moving && b.slowSince && now - b.slowSince > 2000);
				if (stuck)
				{
					if (Match::Dist2D(b.loc, b.errandDest) < 5000.0f) { b.errandPhase = 3; b.phaseAt = now; }
					else { MoveTo(b); b.phaseAt = now; b.slowSince = 0; }
				}
			}
			return;
		}
		if (b.errandPhase == 3)
		{
			const float d = Match::Dist2D(b.loc, b.errandDest);
			FVector g;
			const FVector dir = d > 1.0f ? FVector((b.errandDest.X - b.loc.X) / d, (b.errandDest.Y - b.loc.Y) / d, 0.0f) : FVector();
			if (!Safety::GroundUnder(FVector(b.loc.X + dir.X * 200.0f, b.loc.Y + dir.Y * 200.0f, b.loc.Z), 200.0f, &g) || !Safety::IsLand(g))
			{ End(b, "water ahead", false, now); return; }
			if (d < 250.0f || toPad < 1500.0f) { b.errandPhase = 1; b.phaseAt = now; }
			else if (now - b.phaseAt > 8000) End(b, "could not reach the springboard (foot)", false, now);
			return;
		}
		if (Cfg::ClimbTrace && g_BounceTrace < 300 && b.errand == 6)
		{
			g_BounceTrace++;
			Logf("bounce trace: bot %d kind %d phase %d at (%.0f, %.0f, %.0f), pad (%.0f, %.0f, %.0f) %.0f away, speed %.0f up %.0f, mode %d/%d, jumped %s",
				b.pawn->InternalIndex, b.errand, b.errandPhase, b.loc.X, b.loc.Y, b.loc.Z, p.at.X, p.at.Y, p.at.Z, toPad,
				sqrtf(b.vel.X * b.vel.X + b.vel.Y * b.vel.Y), b.vel.Z, b.mode, b.custom, b.padJumpAt ? "yes" : "no");
		}
		// The trace: what stands between a stuck bot and its pad, at four heights.
		if (Cfg::ClimbTrace && b.errand == 6 && toPad < 450.0f && g_BlockTrace < 12 && sqrtf(b.vel.X * b.vel.X + b.vel.Y * b.vel.Y) < 60.0f && now - b.phaseAt > 1500)
		{
			g_BlockTrace++;
			char line[400]; int n = 0;
			for (int h = 0; h < 4; h++)
			{
				const float z = b.loc.Z - 80.0f + h * 100.0f;
				FHitResult hit;
				const bool blocked = Safety::Trace(FVector(b.loc.X, b.loc.Y, z), FVector(p.at.X, p.at.Y, z), &hit);
				const char* what = "nothing";
				char cls[64] = "";
				if (blocked)
				{
					UObject* a = UObject::GetGlobalObjects().GetByIndex(hit.Actor.ObjectIndex);
					const FNameEntry* e = (a && a->Class && FName::GNames) ? FName::GNames->GetById(a->Class->Name.ComparisonIndex) : nullptr;
					if (e && !e->Header.bIsWide) { const int l = (std::min)((int)e->Header.Len, 60); memcpy(cls, e->AnsiName, l); cls[l] = 0; what = cls; }
					else what = "something";
				}
				n += _snprintf_s(line + n, sizeof(line) - n, _TRUNCATE, "%s+%dcm: %s%s", h ? "; " : "", h * 100,
					what, blocked ? "" : "");
				if (blocked) n += _snprintf_s(line + n, sizeof(line) - n, _TRUNCATE, " at %.0f cm (Z %.0f)", hit.Distance, hit.ImpactPoint.Z);
			}
			Logf("cross block: bot at (%.0f, %.0f, %.0f) stuck %.0f from pad (%.0f, %.0f, %.0f): %s", b.loc.X, b.loc.Y, b.loc.Z, toPad, p.at.X, p.at.Y, p.at.Z, line);
		}
		// Jumped onto it and no throw: one more run-up from behind it, then give up.
		if (b.padJumpAt && now - b.padJumpAt > 1500)
		{
			if (++b.padTries >= 2) { End(b, "never got the bounce", false, now); return; }
			b.padJumpAt = 0; b.errandPhase = 0; MoveTo(b); b.phaseAt = now;
			return;
		}
		if (now - b.phaseAt > 5000) End(b, "never got the bounce", false, now);
	}

	// Every frame in the air on a bounce errand: one dodge just after the throw, then steer to the
	// goal; for an elbow drop, the light attack once it is coming down over the target.
	static void AirSteer(Bot& b, ULONGLONG now)
	{
		if (b.errand < 5 || b.errand > 7) return;
		if (!b.airborne)
		{
			if (b.bouncePad < 0) return;   // not thrown yet
			b.airborne = true;
		}
		FVector goal = b.waypoint;
		if ((b.errand == 7 || (b.errand == 5 && b.engaged)) && b.engaged && Fight::IsCharacter(b.engaged)) goal = Bots::PawnLoc(b.engaged);
		const float plan = Match::Dist2D(goal, b.loc);
		const FVector d = plan > 50.0f ? FVector((goal.X - b.loc.X) / plan, (goal.Y - b.loc.Y) / plan, 0.0f) : FVector();
		if (!b.airDodged && b.vel.Z > 300.0f && now - b.bounceAt > 150)
		{
			b.airDodged = true;
			ASheikAICharacterController_RecordInputDirectionWorld_Params dp{}; dp.WorldDirection = d; dp.TimeToPress = 0.4f;
			ASheikAICharacterController_PressInputEvent_Params pp{}; pp.InputEventTrack = (EMoveTrack)13; pp.TimeToPress = 0.3f;
			Mem::Call(b.ctrl, Res::Fn(Res::fInputDirection), &dp);
			if (Mem::Call(b.ctrl, Res::Fn(Res::fPressInputEvent), &pp)) g_AirDodges++;
		}
		if (d.X != 0.0f || d.Y != 0.0f) Bots::Input(b, d);
		if (b.errand == 7 && !b.elbowDone && b.vel.Z < 0.0f && plan < 300.0f && b.loc.Z > goal.Z + 100.0f)
		{
			b.elbowDone = true;
			ASheikAICharacterController_PressInputEvent_Params pp{}; pp.InputEventTrack = EMoveTrack::MoveTrack2; pp.TimeToPress = 0.2f;
			if (Mem::Call(b.ctrl, Res::Fn(Res::fPressInputEvent), &pp)) g_Elbows++;
		}
	}

	// Choosing a bounce up: a flat pad within 30 m on the bot's level whose throw reaches a high
	// place (a rare-box roof, or a ledge top) within its reach across. The highest such goal.
	static bool PickBounceUp(const Bot& b, int* padOut, FVector* goalOut)
	{
		float bestZ = b.loc.Z + 600.0f; int bestPad = -1; FVector bestGoal;
		for (int i = 0; i < (int)Bouncer::g_Pads.size(); i++)
		{
			const Bouncer::Pad& p = Bouncer::g_Pads[i];
			if (!Bouncer::Flat(p) || fabsf(p.at.Z - b.loc.Z) > 300.0f || Match::Dist2D(p.at, b.loc) > 3000.0f) continue;
			const float top = p.at.Z + Bouncer::Apex(p), reach = (std::min)(Bouncer::Reach(p) * 0.6f, 1500.0f);
			for (const Launch::Place& l : Launch::g_Places)
				if (l.ok && l.rare && l.at.Z > bestZ && l.at.Z < top + 100.0f && Match::Dist2D(l.at, p.at) < reach)
				{ bestZ = l.at.Z; bestPad = i; bestGoal = l.at; }
			const int cx = (int)floorf(p.at.X / 2000.0f), cy = (int)floorf(p.at.Y / 2000.0f);
			for (int dx = -1; dx <= 1; dx++)
				for (int dy = -1; dy <= 1; dy++)
				{
					auto it = Ledges::g_Grid.find(Ledges::Cell((cx + dx) * 2000.0f + 1.0f, (cy + dy) * 2000.0f + 1.0f));
					if (it == Ledges::g_Grid.end()) continue;
					for (int li : it->second)
					{
						const FVector& l = Ledges::g_At[li];
						if (l.Z > bestZ + 300.0f && l.Z < top && Match::Dist2D(l, p.at) < reach) { bestZ = l.Z - 300.0f; bestPad = i; bestGoal = l; }
					}
				}
		}
		if (bestPad < 0) return false;
		*padOut = bestPad; *goalOut = bestGoal;
		return true;
	}

	// A crossing toward a goal: on the bot's side of the water (within 80 m), coming down nearer
	// the goal than the bot is now.
	static int PickCrossing(const Bot& b, const FVector& goal)
	{
		int best = -1; float bd = 1.0e12f;
		const float now = Match::Dist2D(b.loc, goal);
		for (int i = 0; i < (int)Bouncer::g_Crossings.size(); i++)
		{
			const Bouncer::Crossing& c = Bouncer::g_Crossings[i];
			const FVector& pa = Bouncer::g_Pads[c.pad].at;
			const float d = Match::Dist2D(pa, b.loc);
			if (d > 8000.0f || fabsf(pa.Z - b.loc.Z) > 1000.0f || Match::Dist2D(c.land, goal) > now - 1000.0f) continue;
			if (d < bd) { bd = d; best = i; }
		}
		return best;
	}

	static int LootPlaceFor(const Bot& b)
	{
		int best = -1; float bd = 5000.0f;
		for (int i = 0; i < (int)Launch::g_Places.size() && i < 64; i++)
		{
			const Launch::Place& p = Launch::g_Places[i];
			if (!p.ok || p.rare <= 0 || g_PlaceErrands[i] >= 2 || p.at.Z - b.loc.Z < 1500.0f) continue;
			const float d = Match::Dist2D(p.at, b.loc);
			if (d < bd) { bd = d; best = i; }
		}
		return best;
	}

	// A mid-game rotation: the bot is inside the ring that is safe now but outside the ring the
	// storm is closing to. Walk to a personal point near the next ring's inside edge, spread round
	// it, instead of waiting for the storm to push the bot to the centre. Four bearings are tried,
	// each on the walk mesh with a complete path from the bot.
	static bool RotationPoint(Bot& b, ULONGLONG now)
	{
		if (now - b.errandEnd < 30000 && !Cfg::BounceTest) return false;
		FVector c; float r;
		if (!Match::Ring(&c, &r)) return false;          // the next ring, or the kit's choice
		if (Match::Dist2D(b.loc, c) <= r) return false;  // already inside the next ring
		const float base = (float)(b.pawn->InternalIndex & 15) * 0.3926991f;
		bool tried = false;
		for (int i = 0; i < 4; i++)
		{
			const float a = base + (float)(Rand32() % 628) / 100.0f + (float)i * 0.7854f;
			const float rad = r * (0.65f + 0.10f * (float)(Rand32() % 1000) / 1000.0f);
			const FVector at(c.X + cosf(a) * rad, c.Y + sinf(a) * rad, c.Z + 500.0f);
			FVector proj, g;
			tried = true;
			if (!Nav::Project(at, &proj)) continue;
			if (!Safety::GroundUnder(FVector(proj.X, proj.Y, proj.Z + 300.0f), 0.0f, &g) || !Safety::IsLand(g)) continue;
			float len = 0.0f;
			if (!Nav::PathTo(b.loc, proj, b.pawn, &len)) continue;
			Start(b, 8, proj, -1, now);
			return b.errand == 8;
		}
		if (tried) b.errandEnd = now - 25000;   // try again in about 5 s, not every visit
		return false;
	}

	static void Visit(Bot& b, bool live, ULONGLONG now)
	{
		if (Bots::g_World != g_World) { g_World = Bots::g_World; g_Active = 0; memset(g_PlaceErrands, 0, sizeof(g_PlaceErrands)); memset(g_Ends, 0, sizeof(g_Ends)); }
		if (!Cfg::Errands || !live) { if (b.errand) End(b, "errands off", false, now); return; }

		// A target above it, near in plan, for 3 s: the fight goes up.
		if (b.engaged && b.wantUp) { if (!b.wantUpSince) b.wantUpSince = now; } else b.wantUpSince = 0;

		if (b.errand)
		{
			if (b.resting)
			{
				const AIGCharacter* ch = (const AIGCharacter*)b.pawn;
				const bool full = ch->Stamina >= 0.9f * (std::max)(ch->MaxStamina, 1.0f);
				if (full || now - b.restAt > 15000 || b.hitAt > b.restAt)
				{
					if (g_RestLogs++ < 15)
						Logf("errand: a bot rested on a ledge at Z %.0f for %.1f s holding block, stamina now %.0f of %.0f", b.loc.Z,
							(now - b.restAt) / 1000.0, ch->Stamina, ch->MaxStamina);
					Mem::Call(b.ctrl, Res::Fn(Res::fReleaseBlock), nullptr);
					b.resting = false;
					b.errandAt += now - b.restAt;   // the rest does not count against the errand's minute
					if (b.hitAt > b.restAt) { End(b, "it was hit", false, now); return; }
					FindFoot(b); MoveTo(b); b.phaseAt = now;
				}
				return;
			}
			if (b.hitAt > b.errandAt && b.errand != 7) { End(b, "it was hit", false, now); return; }
			if (b.movedAt > b.errandAt) { End(b, "it was moved", false, now); return; }
			if (now - b.errandAt > 90000) { End(b, "a minute and a half went by (minute)", false, now); return; }
			if (b.errand == 8)
			{
				FVector c; float r;
				if (Match::Ring(&c, &r) && Match::Dist2D(b.loc, c) < r - 500.0f) { End(b, "inside the next ring", true, now); return; }
				if (Match::Dist2D(b.errandDest, b.loc) < 800.0f) { End(b, "at its rotation point", true, now); return; }
				if (now - b.errandAt > 45000) { End(b, "the rotation took too long", false, now); return; }
				return;
			}
			if (b.errand >= 5)
			{
				if (b.errand == 7 && (!b.engaged || !Fight::IsCharacter(b.engaged))) { End(b, "its target is gone", false, now); return; }
				if (b.state == State::Errand) BounceVisit(b, now);
				return;
			}
			if (b.errand == 2)
			{
				if (!b.engaged || !Fight::IsCharacter(b.engaged)) { End(b, "its target is gone", false, now); return; }
				b.errandDest = Bots::PawnLoc(b.engaged);
			}
			if (b.state != State::Errand) return;   // climbing, mantling, falling: the climb owns it

			if (b.errand == 4)
			{
				// Opening the rare box: walk to it, then the game's own claim and interaction, and
				// the claim is released whatever happens (the slot is the game's).
				const uint8_t st = TopLoot::CrateState(b.crate);
				if (st == (uint8_t)EIGStaticInteractableActorState::INTERACTED) { End(b, "opened the rare box", true, now); return; }
				if (st == 0) { End(b, "the box is gone", false, now); return; }
				if (Match::Dist3D(Bots::PawnLoc(b.crate), b.loc) < 300.0f)
				{
					if (b.errandPhase != 2 || now - b.phaseAt > 3000)
					{
						ASheikAICharacterController_TryClaimInteractable_Params cp{}; cp.InInteractable = b.crate;
						ASheikAICharacterController_StartObjectInteraction_Params ip{}; ip.InObject = b.crate;
						Mem::Call(b.ctrl, Res::Fn(Res::fClaimInteractable), &cp);
						Mem::Call(b.ctrl, Res::Fn(Res::fStartInteraction), &ip);
						if (b.errandPhase != 2) b.errandAt = now;   // 10 s from the first try
						b.errandPhase = 2; b.phaseAt = now;
					}
					if (now - b.errandAt > 10000) End(b, "could not open the box", false, now);
					return;
				}
				AAIController_GetMoveStatus_Params ms{};
				const bool pathing = Mem::Call(b.ctrl, Res::Fn(Res::fGetMoveStatus), &ms) && ms.ReturnValue == EPathFollowingStatus::Moving;
				// Near it with the path done or stalled: straight at it (phase 1, Drive).
				if (!pathing && Match::Dist3D(Bots::PawnLoc(b.crate), b.loc) < 1500.0f) b.errandPhase = 1;
				else if (!pathing && now - b.phaseAt > 1500) { b.errandPhase = 0; MoveTo(b); b.phaseAt = now; }
				if (now - b.errandAt > 20000) End(b, "could not reach the box", false, now);
				return;
			}

			const float up = b.errandDest.Z - b.loc.Z, plan = Match::Dist2D(b.errandDest, b.loc);
			if (b.errand == 3)
			{
				// Well inside the ring the storm is closing to, not just inside its wall this moment.
				FVector c; float r;
				if (Match::Ring(&c, &r) && Match::Dist2D(b.loc, c) < r - 1500.0f) { End(b, "back inside the ring", true, now); return; }
			}
			else
			{
				if (up < 250.0f && plan < (b.errand == 2 ? 1000.0f : 1500.0f)) { End(b, b.errand == 1 ? "on the roof with the rare boxes" : "level with its target", true, now); return; }
				if (up < -500.0f) { End(b, "above its goal", false, now); return; }
			}

			const float speed = sqrtf(b.vel.X * b.vel.X + b.vel.Y * b.vel.Y);
			if (speed < 30.0f) { if (!b.slowSince) b.slowSince = now; } else b.slowSince = 0;
			if (b.errandPhase == 0)
			{
				AAIController_GetMoveStatus_Params ms{};
				const bool moving = Mem::Call(b.ctrl, Res::Fn(Res::fGetMoveStatus), &ms) && ms.ReturnValue == EPathFollowingStatus::Moving;
				const bool atFoot = b.errandHasWall ? Match::Dist2D(b.loc, b.errandFoot) < 300.0f : plan < 600.0f;
				if (!moving || atFoot || (b.slowSince && now - b.slowSince > 1000))
				{
					Mem::Call(b.ctrl, Res::Fn(Res::fStopMovement), nullptr);
					b.errandPhase = 1; b.phaseAt = now;
				}
				else if (b.errand == 2 && now - b.phaseAt > 3000) { MoveTo(b); b.phaseAt = now; }
				return;
			}
			// Pushing: water ahead ends it; a climbable wall gets the press. The push sweeps round
			// the goal's direction (0, +50, -50, +100, -100 degrees, 1.6 s each), because the end of
			// the path is not always facing the wall that leads up.
			if (now - b.phaseAt > 8000) { End(b, b.errand == 3 ? "no way down found" : "no climbable wall in the way", false, now); return; }
			const FVector dir = PushDir(b, now);
			FVector g;
			if (!Safety::GroundUnder(FVector(b.loc.X + dir.X * 200.0f, b.loc.Y + dir.Y * 200.0f, b.loc.Z), 200.0f, &g) || !Safety::IsLand(g))
			{
				// Water between it and the ring (or its target): a springboard that crosses it.
				const FVector goal = b.errandDest;
				const uint8_t was = b.errand;
				End(b, "water ahead", false, now);
				const int c = Cfg::Bouncers && (was == 3 || was == 2) ? PickCrossing(b, goal) : -1;
				if (c >= 0) StartBounce(b, 6, Bouncer::g_Crossings[c].pad, Bouncer::g_Crossings[c].land, now);
				return;
			}
			// Going up, never off a drop: a bot on a roof pushing toward a goal it is not next to
			// would walk off the edge. (On the way back into the ring a drop is the way down.)
			if (b.errand != 3 && g.Z < b.loc.Z - 400.0f) { End(b, "a drop ahead, not a wall", false, now); return; }
			if (b.errandHasWall && now - b.phaseAt > 3000 && Match::Dist2D(b.loc, b.errandFoot) > 800.0f)
			{ End(b, "could not reach the foot of the wall", false, now); return; }
			if (Cfg::ClimbTrace && Climb::g_TraceLines < 400)
			{
				UIGCharacterMovementComponent_CanProcessClimbingInput_Params tcp{};
				AIGCharacter_CheckForClimbableSurface_Params thp{};
				Mem::Call(b.move, Res::Fn(Res::fCanProcessClimbInput), &tcp);
				Mem::Call(b.pawn, Res::Fn(Res::fCheckClimbable), &thp);
				Climb::g_TraceLines++;
				Logf("errand trace: bot %d kind %d pushing %.1f s at (%.0f, %.0f, %.0f) toward (%.0f, %.0f, %.0f) dir (%.2f, %.2f), speed %.0f, can climb %d, wall %d%s",
					b.pawn->InternalIndex, b.errand, (now - b.phaseAt) / 1000.0, b.loc.X, b.loc.Y, b.loc.Z, b.errandDest.X, b.errandDest.Y, b.errandDest.Z,
					dir.X, dir.Y, speed, tcp.ReturnValue, thp.ReturnValue.bBlockingHit, thp.ReturnValue.bBlockingHit ? "" : "");
			}
			if (now - b.pressedAt > 1500 && now - b.lastOnWall > 1000)
			{
				// A climbable wall in front: press and lean straight into it, at any speed (a bot
				// running along a wall never slows down enough for a "stopped" test).
				UIGCharacterMovementComponent_CanProcessClimbingInput_Params cp{};
				AIGCharacter_CheckForClimbableSurface_Params hp{};
				const bool climbable = b.errand != 3 && Mem::Call(b.move, Res::Fn(Res::fCanProcessClimbInput), &cp) && cp.ReturnValue &&
					Mem::Call(b.pawn, Res::Fn(Res::fCheckClimbable), &hp) && hp.ReturnValue.bBlockingHit;
				if (climbable)
				{
					ASheikAICharacterController_PressInputEvent_Params pp{};
					pp.InputEventTrack = EMoveTrack::MoveTrack4; pp.TimeToPress = 0.1f;
					if (Mem::Call(b.ctrl, Res::Fn(Res::fPressInputEvent), &pp))
					{
						b.pressedAt = now; Climb::g_Presses++;
						b.grabUntil = now + 300;
						b.grabNormal = FVector(hp.ReturnValue.ImpactNormal.X, hp.ReturnValue.ImpactNormal.Y, 0.0f);
					}
				}
				else if (b.slowSince && now - b.slowSince > 600 && Mem::Call(b.pawn, Res::Fn(Res::fJump), nullptr))
				{
					// Something it cannot climb (a railing, a parapet, a low wall): over it.
					b.pressedAt = now; g_Jumps++;
				}
			}
			return;
		}

		// Starting one. Outside the ring comes first and is not counted against the limit: the
		// storm kills.
		if (b.state != State::Free || !b.landed || Safety::Knocked(b, now)) return;
		{
			FVector c; float r;
			// The game's own word that it is outside, not our geometry: during the wait before a
			// shrink a bot outside the next ring is still safe, and its tree is already heading in.
			// The game's flag for every "outside now" decision; the geometry only says where to go.
			const bool outside = !Fight::InRing(b.pawn) && Match::Ring(&c, &r);
			if (outside && now - b.errandEnd > 5000) { Start(b, 3, c, -1, now); return; }
		}
		// A target above and near in plan: the climb is the hunt. It bypasses the loot
		// cooldown and the errand limit, starts after one second instead of three, and
		// keeps the fight brain running so the bot can attack when it arrives.
		if (b.wantUpSince && now - b.wantUpSince > 1000 && b.engaged && Fight::IsCharacter(b.engaged))
		{
			Start(b, 2, Bots::PawnLoc(b.engaged), -1, now, false);
			return;
		}
		if (g_Active >= Cfg::ErrandMax) return;
		if (now - b.errandEnd < 30000 && !Cfg::BounceTest) return;
		if (Cfg::Bouncers && b.engaged && Fight::IsCharacter(b.engaged) && Bouncer::g_Done)
		{
			const FVector them = Bots::PawnLoc(b.engaged);
			// Its target was just thrown by a springboard (up fast near a pad): after it, from that pad.
			if (b.prevTargetAt && now - b.prevTargetAt < 600)
			{
				const float vz = (them.Z - b.prevTargetLoc.Z) * 1000.0f / (float)(now - b.prevTargetAt);
				const int pad = vz > 1000.0f ? Bouncer::Nearest(b.prevTargetLoc, 600.0f, 400.0f) : -1;
				if (pad >= 0 && Match::Dist2D(Bouncer::g_Pads[pad].at, b.loc) < 4000.0f)
				{
					b.prevTargetAt = 0;
					StartBounce(b, 5, pad, them, now, false);   // the goal is refreshed in the air from where it went
					g_BounceChase++;
					return;
				}
			}
			b.prevTargetLoc = them; b.prevTargetAt = now;
			// An elbow drop: a pad near both, the target on its feet, now and then.
			const AIGCharacter* tc = (const AIGCharacter*)b.engaged;
			if ((Cfg::BounceTest || Rand32() % 12 == 0) && !tc->bIsDBNO)
			{
				const int pad = Bouncer::Nearest(b.loc, 1000.0f, 300.0f);
				if (pad >= 0 && Bouncer::Flat(Bouncer::g_Pads[pad]) && Match::Dist2D(Bouncer::g_Pads[pad].at, them) < 800.0f && Bouncer::Apex(Bouncer::g_Pads[pad]) > 300.0f)
				{ StartBounce(b, 7, pad, them, now, false); return; }
			}
		}
		if (b.engaged) return;
		// A mid-game rotation keeps a bot moving when there is nobody to fight yet. A human in
		// the circle still outranks it, through the abort in Drive.
		if (Cfg::Rotation && RotationPoint(b, now)) return;
		UObject* bb = Fight::Board(b);
		if (!bb || Fight::CurrentTarget(b, bb)) return;
		// Test rigs: try the crossings whenever a bot is near one.
		if (Cfg::BounceTest && Cfg::Bouncers && Bouncer::g_CrossDone)
			for (int i = 0; i < (int)Bouncer::g_Crossings.size(); i++)
			{
				const Bouncer::Crossing& c = Bouncer::g_Crossings[i];
				if (Match::Dist2D(Bouncer::g_Pads[c.pad].at, b.loc) < 8000.0f && fabsf(Bouncer::g_Pads[c.pad].at.Z - b.loc.Z) < 1000.0f)
				{ StartBounce(b, 6, c.pad, c.land, now); return; }
			}
		const int place = Cfg::BounceTest ? -1 : LootPlaceFor(b);
		if (place >= 0) { Start(b, 1, Launch::g_Places[place].at, place, now); return; }
		// No climb in reach: a springboard up to somewhere high.
		int pad; FVector goal;
		if (Cfg::Bouncers && Bouncer::g_Done && (Cfg::BounceTest || Rand32() % 4 == 0) && PickBounceUp(b, &pad, &goal)) StartBounce(b, 5, pad, goal, now);
	}

	// Every frame, in the Errand state: only while pushing (walking is the path's).
	static void Drive(Bot& b, ULONGLONG now)
	{
		// A human inside the ring outranks a loot or bounce errand, but only once the bot
		// is allowed to fight: the opening phase is the game's loot phase, and the ready
		// gate is the bot's own looting condition. Until both are over, keep looting.
		// The climb after the target and the elbow drop are how a bot reaches a human;
		// those are left alone.
		if (Bots::HumanInCircle(b) && b.errand != 2 && b.errand != 7 &&
			Fight::PassiveEnded(b, now) && Fight::Ready(b, now))
		{
			End(b, "a player is inside the circle", false, now);
			return;
		}
		if (b.errandPhase != 1 && !(b.errand >= 5 && b.errandPhase == 3)) return;
		if (b.errand >= 5 && b.errandPhase == 3)
		{
			const float d = Match::Dist2D(b.loc, b.errandDest);
			if (d > 50.0f) Bots::Input(b, FVector((b.errandDest.X - b.loc.X) / d, (b.errandDest.Y - b.loc.Y) / d, 0.0f));
			return;
		}
		if (b.errand >= 5)
		{
			// The run-up: onto the pad and on in the throw's direction.
			const Bouncer::Pad& p = Bouncer::g_Pads[b.errandPad];
			const float toPad = Match::Dist2D(b.loc, p.at);
			// Straight at the pad until on it (from wherever the run-up started), then on in the
			// throw's direction.
			FVector d = b.bounceDir;
			if (toPad > 150.0f) d = FVector((p.at.X - b.loc.X) / toPad, (p.at.Y - b.loc.Y) / toPad, 0.0f);
			Bots::Input(b, d);
			// A springboard throws what lands on it: jump onto it from 2 m out, heading at it.
			// From further out when stopped short (a raised pad, or a frame round it, blocks a walk on).
			const float sp = sqrtf(b.vel.X * b.vel.X + b.vel.Y * b.vel.Y);
			const bool close = toPad < 220.0f && toPad > 40.0f;
			const bool stuck = toPad < 450.0f && sp < 120.0f && now - b.phaseAt > 500;
			if (!b.padJumpAt && (close || stuck) && Mem::Call(b.pawn, Res::Fn(Res::fJump), nullptr)) b.padJumpAt = now;
			return;
		}
		if (b.errand == 4)
		{
			const float plan = Match::Dist2D(b.errandDest, b.loc);
			if (plan > 50.0f) Bots::Input(b, FVector((b.errandDest.X - b.loc.X) / plan, (b.errandDest.Y - b.loc.Y) / plan, 0.0f));
			return;
		}
		const FVector d = PushDir(b, now);
		if (d.X != 0.0f || d.Y != 0.0f) Bots::Input(b, d);
	}
}

// ---------------------------------------------------------------------------------------------
// TopLoot: a bot that has just come up onto a roof or tower (a climb of 15 m or more, or an errand
// done) is given the nearest unopened rare box within 20 m as its tree's TargetItem, which the
// trees' looting reads (a crate is one of the item categories they fetch). Only when it has no
// fight on. Whether the box is opened within 45 s is counted.
// ---------------------------------------------------------------------------------------------
namespace TopLoot
{
	static int g_Given = 0, g_Opened = 0, g_NotOpened = 0, g_Logs = 0;

	static uint8_t CrateState(AActor* a)
	{
		return IsLiveActor(a) ? (uint8_t)((AIGStaticInteractableActor*)a)->RepInteractableActorState : 0;
	}

	static void Give(Bot& b, ULONGLONG now)
	{
		if (!Cfg::Errands) return;
		UObject* bb = Fight::Board(b);
		if (!bb || Fight::CurrentTarget(b, bb) || b.engaged) return;
		AActor* best = nullptr; float bd = 2000.0f;
		for (const Res::PropRec& p : Res::g_Props)
		{
			if (fabsf(p.loc.Z - b.loc.Z) > 600.0f) continue;
			const float d = Match::Dist3D(p.loc, b.loc);
			if (d >= bd) continue;
			bool rare = false;
			Launch::ClassWeight(p.cls, &rare);
			if (!rare) continue;
			// INTERACTING counts as taken here: it is the state a box sits in while someone is opening
			// it, and leaving it out sent a second bot to a box another bot was already opening. The
			// count in Visit() used to credit the box at that same moment as well, so one box could be
			// counted twice and an interaction that was abandoned was counted as an open.
			const uint8_t st = CrateState(p.actor);
			if (st == (uint8_t)EIGStaticInteractableActorState::UNDEFINED
				|| st == (uint8_t)EIGStaticInteractableActorState::INTERACTING
				|| st == (uint8_t)EIGStaticInteractableActorState::INTERACTED) continue;
			bd = d; best = p.actor;
		}
		if (!best || b.errand) return;
		// The trees' own loot search rewrites TargetItem every loop (BTT_FindItem first), so the
		// box is opened on an errand of its own: walk there, the game's claim and interaction.
		b.crate = best; b.crateAt = now;
		Errand::Start(b, 4, Bots::PawnLoc(best), -1, now);
		if (b.errand != 4) { b.crate = nullptr; return; }
		g_Given++;
	}

	// On a visit: did it open the box?
	static void Visit(Bot& b, ULONGLONG now)
	{
		if (!b.crate) return;
		const uint8_t st = CrateState(b.crate);
		// INTERACTED only, which is the state the errand's own completion test waits for: crediting the
		// in-progress state counted a box the moment a bot reached it, and counted it again for every
		// other bot that saw it.
		if (st == (uint8_t)EIGStaticInteractableActorState::INTERACTED)
		{
			g_Opened++;
			if (g_Logs++ < 20) Logf("top loot: a bot opened the rare box on top at (%.0f, %.0f, %.0f), %.0f s after it was up there",
				b.loc.X, b.loc.Y, b.loc.Z, (now - b.crateAt) / 1000.0);
			b.crate = nullptr;
		}
		else if (now - b.crateAt > 45000) { g_NotOpened++; b.crate = nullptr; }
	}
}

// ---------------------------------------------------------------------------------------------
// NavLinks: links off the mesh's islands. A roof or tower top is walk mesh now, but nothing
// joins it to the ground, so the tree's searches for a place to go (they keep only points it can
// path to) find nothing there and it marks the bot trapped. The game's own generator
// (ASheikEdgeNavLinks::GenerateLinks) is an empty stub in this build, so the links are found
// here: along the boundary edges of the built mesh, where the way out is open at knee and chest
// height and the ground 80 cm out is 0.6 to 100 m lower and is land with mesh on it, a one-way
// drop link (the game's Fall area) from just inside the edge to the landing. Links are held by NavLinkProxy actors (navigation data only).
// ---------------------------------------------------------------------------------------------
namespace NavLinks
{
	struct Link { FVector a, b; };

	// The dtNavMesh's tile array (the layout was read on the rig: stride 0xB0).
	static bool Tiles(char** tiles, int* maxTiles)
	{
		UObject* navData = nullptr; char* impl = nullptr; char* dt = nullptr;
		return Nav::g_Sys && Mem::Get(Nav::g_Sys, 0x28, &navData) && IsLive(navData) && Mem::Get(navData, 0x4C8, &impl) && impl
			&& Mem::Get(impl, 8, &dt) && dt && Mem::Get(dt, 0x30, maxTiles) && Mem::Get(dt, 0x90, tiles) && *tiles && *maxTiles > 0 && *maxTiles <= 1000000;
	}
	static const int kTileStride = 0xB0;

	// The thin test: mesh on the ground at this point, at its own height.
	static bool MeshAt(const FVector& g, FVector* on)
	{
		UNavigationSystemV1_K2_ProjectPointToNavigation_Params p{};
		p.WorldContextObject = (UObject*)Nav::g_World; p.Point = FVector(g.X, g.Y, g.Z + 50.0f); p.QueryExtent = FVector(60.0f, 60.0f, 120.0f);
		if (!Mem::Call(Nav::g_Sys, Res::Fn(Res::fNavProject), &p) || !p.ReturnValue || fabsf(p.ProjectedLocation.Z - g.Z) > 100.0f) return false;
		*on = p.ProjectedLocation;
		return true;
	}

	// At most one link per 3 m and 2 m of height.
	static long long Key(const FVector& p)
	{
		return ((long long)floorf(p.X / 300.0f) & 0xFFFFF) | (((long long)floorf(p.Y / 300.0f) & 0xFFFFF) << 20)
			| (((long long)floorf(p.Z / 200.0f) & 0xFFFFF) << 40);
	}

	// Drop links along one tile's boundary edges within `radius` of `centre` (2D).
	static int g_EdgesSeen = 0;
	static void TileDrops(char* t, const FVector& centre, float radius, std::vector<Link>& out, std::unordered_set<long long>& cells)
	{
		char* h = nullptr; char* polys = nullptr; float* verts = nullptr; int pc = 0, vc = 0, magic = 0;
		if (!Mem::Read(t + 8, &h, 8) || !h || !Mem::Read(h, &magic, 4) || magic != 0x444E4156) return;
		Mem::Read(t + 0x10, &polys, 8); Mem::Read(t + 0x18, &verts, 8);
		Mem::Read(h + 0x18, &pc, 4); Mem::Read(h + 0x1C, &vc, 4);
		if (!polys || !verts || pc <= 0 || pc > 100000 || vc <= 0 || vc > 400000) return;
		for (int pi = 0; pi < pc; pi++)
		{
			uint8_t pb[32];
			if (!Mem::Read(polys + (size_t)pi * 32, pb, 32)) return;
			const int n = pb[0x1E];
			if ((pb[0x1F] >> 6) != 0 || n < 3 || n > 6) continue;   // ground polys only
			const uint16_t* pv = (const uint16_t*)(pb + 4);
			const uint16_t* ne = (const uint16_t*)(pb + 0x10);
			FVector v[6];
			bool ok = true;
			for (int k = 0; k < n && ok; k++)
			{
				float r[3];
				ok = pv[k] < vc && Mem::Read(verts + pv[k] * 3, r, 12);
				v[k] = FVector(-r[0], -r[2], r[1]);
			}
			if (!ok) continue;
			FVector c(0, 0, 0);
			for (int k = 0; k < n; k++) { c.X += v[k].X / n; c.Y += v[k].Y / n; c.Z += v[k].Z / n; }
			if (Match::Dist2D(c, centre) > radius) continue;
			for (int e = 0; e < n; e++)
			{
				if (ne[e] != 0) continue;   // a neighbour, or a portal to the next tile
				g_EdgesSeen++;
				const FVector& a = v[e]; const FVector& b = v[(e + 1) % n];
				const float dx = b.X - a.X, dy = b.Y - a.Y, len = sqrtf(dx * dx + dy * dy);
				if (len < 50.0f) continue;
				FVector nrm(-dy / len, dx / len, 0.0f);
				const FVector mid((a.X + b.X) * 0.5f, (a.Y + b.Y) * 0.5f, (a.Z + b.Z) * 0.5f);
				if ((mid.X - c.X) * nrm.X + (mid.Y - c.Y) * nrm.Y < 0.0f) { nrm.X = -nrm.X; nrm.Y = -nrm.Y; }
				// One sample every 3 m along the edge, at most one link per 3 m cell and 2 m of height.
				const int samples = (std::max)(1, (int)(len / 300.0f));
				for (int sIdx = 0; sIdx < samples; sIdx++)
				{
					const float f = (sIdx + 0.5f) / samples;
					const FVector p(a.X + dx * f, a.Y + dy * f, a.Z + (b.Z - a.Z) * f);
					const FVector start(p.X - nrm.X * 40.0f, p.Y - nrm.Y * 40.0f, p.Z);
					const long long key = Key(start);
					if (cells.count(key)) continue;
					FVector g;
					const FVector outP(p.X + nrm.X * 80.0f, p.Y + nrm.Y * 80.0f, p.Z + 50.0f);
					FHitResult hit;
					// The way off must be open at the knees and the chest: a mesh edge at the foot of a
					// crash barrier or a fence has lower ground behind it, but no one walks off there.
					if (Safety::Trace(FVector(start.X, start.Y, p.Z + 50.0f), outP, &hit)
						|| Safety::Trace(FVector(start.X, start.Y, p.Z + 120.0f), FVector(outP.X, outP.Y, p.Z + 120.0f), &hit)) continue;
					if (!Safety::Trace(outP, FVector(outP.X, outP.Y, p.Z - 10000.0f), &hit)) continue;   // drops of up to 100 m (tower tops)
					g = FVector(hit.ImpactPoint.X, hit.ImpactPoint.Y, hit.ImpactPoint.Z);
					if (g.Z > p.Z - 60.0f || !Safety::IsLand(g)) continue;   // more than a step down (the agent steps 70 cm)
					FVector land;
					if (!MeshAt(g, &land)) continue;
					cells.insert(key);
					out.push_back({ start, land });
				}
			}
		}
	}

	// The engine's allocator (GMalloc, its Malloc in the vtable's third slot), for arrays the
	// engine will own and free.
	static void* EngineAlloc(size_t n)
	{
		void** gm = GameBase ? *(void***)(GameBase + 0x56d33e0) : nullptr;
		if (!gm || !*gm) return nullptr;
		typedef void* (__fastcall* MallocFn)(void*, size_t, uint32_t);
		MallocFn m = *(MallocFn*)((char*)*gm + 0x10);
		return m ? m(gm, n, 16) : nullptr;
	}

	// One NavLinkProxy holding the links, placed at the first link's start. FNavigationLink (0x48):
	// MaxFallDownLength +4, SnapRadius +0xC, SnapHeight +0x10, SupportedAgents +0x14 (and the
	// per-agent bits +0x18), Direction +0x1C, flags +0x1D, AreaClass +0x20, AreaClassOb (a weak
	// pointer the link's area is read from) +0x28, Left +0x30, Right +0x3C, both relative to the
	// actor.
	static int g_Spawned = 0, g_LinksPlaced = 0;
	static std::vector<Link> g_All;   // every link placed this match (for the probe)
	static float NearestStart(const FVector& at, Link* l)
	{
		float best = 1.0e9f;
		for (const Link& k : g_All) { const float d = Match::Dist3D(k.a, at); if (d < best) { best = d; if (l) *l = k; } }
		return best;
	}
	static AActor* Spawn(const std::vector<Link>& links)
	{
		if (links.empty() || !Res::g_StaticsCdo || !Res::Cls(Res::cNavLinkProxy) || !Res::Cls(Res::cNavAreaFall)) return nullptr;
		UClass* area = Res::Cls(Res::cNavAreaFall);
		FUObjectItem* item = UObject::GetGlobalObjects().GetItemByIndex(area->InternalIndex);
		if (!item) return nullptr;
		// A weak pointer is an object index plus the object's serial number, and the engine gives
		// an object a serial the first time something weak-points at it (only while it is 0).
		// Nothing has pointed at the Fall area class yet, so it gets one here; a class object is
		// never freed, and serials only have to differ for the same index.
		if (!item->SerialNumber) { int32_t serial = 0x7E000000 + (area->InternalIndex & 0xFFFFFF); Mem::Write(&item->SerialNumber, &serial, 4); }
		const FVector origin = links[0].a;
		UGameplayStatics_BeginDeferredActorSpawnFromClass_Params sp{};
		sp.WorldContextObject = (UObject*)Nav::g_World; sp.ActorClass = Res::Cls(Res::cNavLinkProxy);
		sp.SpawnTransform.Rotation = FQuat(0, 0, 0, 1); sp.SpawnTransform.Translation = origin; sp.SpawnTransform.Scale3D = FVector(1, 1, 1);
		sp.CollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		if (!Mem::Call(Res::g_StaticsCdo, Res::Fn(Res::fDeferredSpawn), &sp) || !IsLiveActor(sp.ReturnValue)) return nullptr;
		AActor* proxy = sp.ReturnValue;
		const size_t n = links.size();
		uint8_t* arr = (uint8_t*)EngineAlloc(n * 0x48);
		if (!arr) return nullptr;
		memset(arr, 0, n * 0x48);
		for (size_t i = 0; i < n; i++)
		{
			uint8_t* e = arr + i * 0x48;
			*(float*)(e + 0x04) = 10000.0f; *(float*)(e + 0x0C) = 30.0f; *(float*)(e + 0x10) = 50.0f;
			*(uint32_t*)(e + 0x14) = 0xFFFFFFFF; *(uint16_t*)(e + 0x18) = 0xFFFF;
			*(uint8_t*)(e + 0x1C) = (uint8_t)ENavLinkDirection::LeftToRight; *(uint8_t*)(e + 0x1D) = 0x02;   // bSnapToCheapestArea
			*(UClass**)(e + 0x20) = area;
			*(int32_t*)(e + 0x28) = area->InternalIndex; *(int32_t*)(e + 0x2C) = item->SerialNumber;
			const FVector a(links[i].a.X - origin.X, links[i].a.Y - origin.Y, links[i].a.Z - origin.Z);
			const FVector b(links[i].b.X - origin.X, links[i].b.Y - origin.Y, links[i].b.Z - origin.Z);
			memcpy(e + 0x30, &a, 12); memcpy(e + 0x3C, &b, 12);
		}
		struct { void* data; int32_t num, max; } ta{ arr, (int32_t)n, (int32_t)n };
		Mem::Write((char*)proxy + 0x230, &ta, sizeof(ta));   // ANavLinkProxy::PointLinks (its one default link's buffer is left)
		UGameplayStatics_FinishSpawningActor_Params fp{};
		fp.Actor = proxy; fp.SpawnTransform = sp.SpawnTransform;
		Mem::Call(Res::g_StaticsCdo, Res::Fn(Res::fFinishSpawn), &fp);
		g_Spawned++; g_LinksPlaced += (int)n;
		for (const Link& l : links) g_All.push_back(l);
		return proxy;
	}

	// No walk mesh in the water. The sea floor and the river bed are terrain, so the mesh ran on under
	// the water and paths could lead into it (where a bot dies), which the water guard then had to
	// stop, leaving the bot stuck. One actor with a nav modifier of the engine's Null area covers the
	// whole island below Z -1050 (land is ground above -1000, the surface is at -1200), placed before
	// the ring's mesh is built, so that part of the mesh is simply never made.
	static bool PlaceNoWater()
	{
		if (!Res::Cls(Res::cNavModifier) || !Res::Cls(Res::cNavAreaNull) || !Res::Cls(Res::cSceneComponent)) return false;
		// The mesh stops where the water kills (the kill plane's own z, read at map start):
		// shallower water is safe, so it keeps its walk mesh and bots may wade and path through it.
		const float top = Water::Known() ? Water::TopZ() : -1050.0f;
		const float bottom = -8000.0f;
		FTransform t{}; t.Rotation = FQuat(0, 0, 0, 1); t.Scale3D = FVector(1, 1, 1);
		t.Translation = FVector(0.0f, -92320.0f, (top + bottom) * 0.5f);   // the island's bounds volume centre
		UGameplayStatics_BeginDeferredActorSpawnFromClass_Params sp{};
		sp.WorldContextObject = (UObject*)Nav::g_World; sp.ActorClass = Res::Cls(Res::cActor); sp.SpawnTransform = t;
		sp.CollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		if (!Mem::Call(Res::g_StaticsCdo, Res::Fn(Res::fDeferredSpawn), &sp) || !IsLiveActor(sp.ReturnValue)) return false;
		AActor* a = sp.ReturnValue;
		UGameplayStatics_FinishSpawningActor_Params fp{}; fp.Actor = a; fp.SpawnTransform = t;
		Mem::Call(Res::g_StaticsCdo, Res::Fn(Res::fFinishSpawn), &fp);
		// A scene root (so the actor has a place), then the modifier.
		AActor_AddComponentByClass_Params rp{}; rp.Class = Res::Cls(Res::cSceneComponent); rp.bManualAttachment = false; rp.RelativeTransform = t; rp.bDeferredFinish = false;
		if (!Mem::Call(a, Res::Fn(Res::fAddComponentByClass), &rp) || !rp.ReturnValue) return false;
		FTransform id{}; id.Rotation = FQuat(0, 0, 0, 1); id.Scale3D = FVector(1, 1, 1);
		AActor_AddComponentByClass_Params mp{}; mp.Class = Res::Cls(Res::cNavModifier); mp.bManualAttachment = false; mp.RelativeTransform = id; mp.bDeferredFinish = true;
		if (!Mem::Call(a, Res::Fn(Res::fAddComponentByClass), &mp) || !IsLive((UObject*)mp.ReturnValue)) return false;
		UObject* mod = (UObject*)mp.ReturnValue;
		const FVector ext(125000.0f, 105000.0f, (top - bottom) * 0.5f);
		UClass* nul = Res::Cls(Res::cNavAreaNull);
		Mem::Write((char*)mod + 0xE0, &nul, 8);    // UNavModifierComponent::AreaClass
		Mem::Write((char*)mod + 0xE8, &ext, 12);   // ::FailsafeExtent (used when the owner has no collision)
		AActor_FinishAddComponent_Params fa{}; fa.Component = (UActorComponent*)mod; fa.bManualAttachment = false; fa.RelativeTransform = id;
		Mem::Call(a, Res::Fn(Res::fFinishAddComponent), &fa);
		return true;
	}

	// ---- the per-match flow ----
	// Map start (after the geometry, before the ring's invoker): the saved links in the ring's part
	// are placed, so the ring's mesh is built with them. Once the ring's mesh is built: its boundary
	// edges are walked for links not yet known (sliced), those are placed and added to the file.
	// Links are grouped into 100 m cells, one proxy each, at most one proxy placed a frame.
	static UWorld* g_World = nullptr;
	static std::vector<Link> g_Saved;                 // read from the file
	static std::unordered_set<long long> g_Known;     // keys of the links placed or saved
	static std::vector<std::vector<Link>> g_ToPlace;  // cells waiting for their proxy
	static std::vector<Link> g_New;                   // found this match, for the file
	static int g_Phase = 0;                           // 0 read, 1 place saved, 2 wait for the build, 3 walk, 4 place new, 5 done
	static int g_Tile = 0, g_MaxTiles = 0, g_Loaded = 0, g_LoadedHere = 0;
	static char* g_Tiles = nullptr;
	static double g_WalkMs = 0.0;
	static char g_Path[MAX_PATH] = {};

	// The saved links are about 29,000 lines and the file used to be read whole, by fscanf, in one
	// frame: 170 ms on a slow host. It is read in slices now, 0.4 ms a frame, and it only has to be
	// in before the ring's mesh is built.
	static FILE* g_SaveFile = nullptr;
	static bool g_SaveOpened = false, g_SaveDone = true, g_NoWaterTried = false;
	static std::string g_SaveCarry;
	static double g_SaveMs = 0.0;
	static int g_SaveFrames = 0;

	static const char* Path()
	{
		if (!g_Path[0])
		{
			GetModuleFileNameA(nullptr, g_Path, MAX_PATH);
			if (char* sl = strrchr(g_Path, '\\')) strcpy_s(sl + 1, MAX_PATH - (sl + 1 - g_Path), "SweatyBotsLinks.txt");
		}
		return g_Path;
	}

	static void Group(const std::vector<Link>& links)
	{
		std::unordered_map<long long, std::vector<Link>> cells;
		for (const Link& l : links)
			cells[((long long)floorf(l.a.X / 10000.0f) & 0xFFFFFFF) | (((long long)floorf(l.a.Y / 10000.0f) & 0xFFFFFFF) << 28)].push_back(l);
		for (auto& kv : cells) g_ToPlace.push_back(std::move(kv.second));
	}

	static bool PlaceOne()
	{
		if (g_ToPlace.empty()) return false;
		Spawn(g_ToPlace.back());
		g_ToPlace.pop_back();
		return true;
	}

	// One line of the saved file: "L x y z x y z". By hand rather than fscanf, which was the whole
	// cost of reading the file.
	static void ParseSavedLine(const char* s, size_t n)
	{
		char line[128];
		if (n >= sizeof(line)) return;
		memcpy(line, s, n); line[n] = 0;
		const char* p = line;
		while (*p == ' ' || *p == '\t') p++;
		if (*p != 'L' && *p != 'l') return;
		p++;
		float v[6];
		for (int i = 0; i < 6; i++)
		{
			char* end = nullptr;
			v[i] = strtof(p, &end);
			if (end == p) return;
			p = end;
		}
		Link l;
		l.a = FVector(v[0], v[1], v[2]);
		l.b = FVector(v[3], v[4], v[5]);
		g_Saved.push_back(l); g_Known.insert(Key(l.a));
	}

	static void Step(UWorld* world)
	{
		if (world != g_World)
		{
			g_World = world; g_Phase = 0; g_Saved.clear(); g_Known.clear(); g_ToPlace.clear(); g_New.clear(); g_All.clear();
			g_Tile = 0; g_Loaded = g_LoadedHere = 0; g_Spawned = g_LinksPlaced = 0; g_WalkMs = 0.0; g_EdgesSeen = 0;
			if (g_SaveFile) { fclose(g_SaveFile); g_SaveFile = nullptr; }
			g_SaveOpened = false; g_SaveDone = true; g_NoWaterTried = false; g_SaveCarry.clear();
			g_SaveMs = 0.0; g_SaveFrames = 0;
		}
		if (!Nav::g_GeomDone) return;
		FVector rc; float rr;
		if (!Cfg::NavLinks || !Match::FirstRing(&rc, &rr))
		{
			Nav::g_LinksReady = true;
			if (!Nav::g_LinksAllAt && Nav::g_RingBuilt) Nav::g_LinksAllAt = GetTickCount64();
			return;
		}
		const float reach = (std::min)(rr + 1500.0f, Cfg::RingNavMaxM * 100.0f);
		if (g_Phase == 0)
		{
			if (Cfg::NavNoWater && !g_NoWaterTried)
			{
				g_NoWaterTried = true;
				const double nw0 = NowMs();
				Nav::g_NoWater = PlaceNoWater();
				Logf("links: no walk mesh below the water line: %s (%.0f ms)", Nav::g_NoWater ? "the Null-area modifier is placed" : "the modifier could NOT be placed", NowMs() - nw0);
			}
			if (!g_SaveOpened)
			{
				g_SaveOpened = true; g_SaveDone = false;
				FILE* f = nullptr;
				if (!fopen_s(&f, Path(), "r") && f) g_SaveFile = f;
				else g_SaveDone = true;
			}
			if (!g_SaveDone)
			{
				const double rt0 = NowMs();
				char buf[65536];
				while (!g_SaveDone && NowMs() - rt0 < 0.4)
				{
					const size_t got = g_SaveFile ? fread(buf, 1, sizeof(buf), g_SaveFile) : 0;
					g_SaveCarry.append(buf, got);
					size_t pos = 0;
					for (size_t nl; (nl = g_SaveCarry.find('\n', pos)) != std::string::npos; pos = nl + 1)
						ParseSavedLine(g_SaveCarry.data() + pos, nl - pos);
					g_SaveCarry.erase(0, pos);
					if (got < sizeof(buf))
					{
						if (!g_SaveCarry.empty()) ParseSavedLine(g_SaveCarry.data(), g_SaveCarry.size());
						g_SaveCarry.clear();
						if (g_SaveFile) { fclose(g_SaveFile); g_SaveFile = nullptr; }
						g_SaveDone = true;
					}
				}
				g_SaveMs += NowMs() - rt0; g_SaveFrames++;
				if (!g_SaveDone) return;
			}
			std::vector<Link> here;
			for (const Link& l : g_Saved) if (Match::Dist2D(l.a, rc) < reach) here.push_back(l);
			g_Loaded = (int)g_Saved.size(); g_LoadedHere = (int)here.size();
			Group(here);
			g_Phase = 1;
			return;
		}
		if (g_Phase == 1)
		{
			if (PlaceOne()) return;
			Nav::g_LinksReady = true;
			Logf("links: %d saved link(s) in %s, read in %.1f ms over %d frame(s), %d in the ring's part placed in %d proxy actor(s) before its mesh is built",
				g_Loaded, Path(), g_SaveMs, g_SaveFrames, g_LoadedHere, g_Spawned);
			g_Phase = 2;
			return;
		}
		if (g_Phase == 2)
		{
			if (!Nav::g_RingBuilt) return;
			if (!Tiles(&g_Tiles, &g_MaxTiles)) { Logf("links: no Detour mesh to walk"); g_Phase = 5; return; }
			g_Phase = 3;
			return;
		}
		if (g_Phase == 3)
		{
			const double t0 = NowMs();
			while (g_Tile < g_MaxTiles && NowMs() - t0 < 0.5)
			{
				std::vector<Link> found;
				TileDrops(g_Tiles + (size_t)g_Tile * kTileStride, rc, reach, found, g_Known);
				for (const Link& l : found) g_New.push_back(l);
				g_Tile++;
			}
			g_WalkMs += NowMs() - t0;
			if (g_Tile < g_MaxTiles) return;
			Group(g_New);
			Logf("links: the ring's mesh walked (%d boundary edge(s), %.0f ms of our time): %d new link(s), placed in %d proxy actor(s)",
				g_EdgesSeen, g_WalkMs, (int)g_New.size(), (int)g_ToPlace.size());
			if (!g_New.empty())
			{
				FILE* f = nullptr;
				if (!fopen_s(&f, Path(), "a") && f)
				{
					for (const Link& l : g_New) fprintf(f, "L %.0f %.0f %.0f %.0f %.0f %.0f\n", l.a.X, l.a.Y, l.a.Z, l.b.X, l.b.Y, l.b.Z);
					fclose(f);
				}
			}
			g_Phase = 4;
			return;
		}
		if (g_Phase == 4)
		{
			if (PlaceOne()) return;
			Logf("links: %d link(s) placed this match in %d proxy actor(s)", g_LinksPlaced, g_Spawned);
			Nav::g_LinksAllAt = GetTickCount64();
			g_Phase = 5;
		}
	}
}

// ---------------------------------------------------------------------------------------------
// Probe: evidence for the goals, read on visits. It steers nothing.
//  - every bot's loot (items held, special moves, perk level, max health, max stamina): a rise is
//    loot taken, counted by height, and "at the top" when it comes within a minute of a tall climb
//  - idle bots (on their feet, still, no target, no item to fetch, no move) for 15 s, by height
//  - blocked episodes (moving under a move request but still) and how long each took to clear
// ---------------------------------------------------------------------------------------------
namespace Probe
{
	static void History(const Bot& b, char* hs, size_t n);
	static int g_Frozen = 0;
	static const float kBands[] = { 1000.0f, 3000.0f, 6000.0f };   // Z: ground, low roofs, tall roofs, towers
	static const char* const kBandName[] = { "ground (Z<1000)", "low (1000-3000)", "high (3000-6000)", "towers (6000+)" };
	static int Band(float z) { int i = 0; while (i < 3 && z >= kBands[i]) i++; return i; }

	static int g_LootByBand[4] = {}, g_LootAtTop = 0, g_IdleLogs = 0;
	static int g_Blocked = 0, g_BlockedFast = 0, g_BlockedMid = 0, g_BlockedLong = 0;

	static Bot::Loot Read(const Bot& b)
	{
		Bot::Loot l = {};
		const AIGCharacter* ch = (const AIGCharacter*)b.pawn;
		Mem::Get(b.ctrl, Res::Off(Res::pNumSpecialMoves), &l.moves);
		l.maxHp = ch->MaxHealth; l.maxSt = ch->MaxStamina; l.perk = ch->CurrentPerkLevel;
		if (UIGInventory* inv = ch->Inventory)
			if (IsLive(inv)) l.items = inv->Inventory.Count() + (inv->ItemInHand ? 1 : 0);
		return l;
	}

	static UObject* Key(const Bot& b, UObject* bb, Res::P key)
	{
		UBlackboardComponent_GetValueAsObject_Params p{};
		if (!Mem::Get(b.ctrl, Res::Off(key), &p.KeyName) || !Mem::Call(bb, Res::Fn(Res::fBBGetObject), &p)) return nullptr;
		return p.ReturnValue;
	}

	// What a bot stands on: the surface's class, its owner, its mesh asset and whether that asset
	// carries a NavCollision, and the slope. For the reports on bots with no mesh under them.
	static void NameOf(const UObject* o, char* out, size_t n)
	{
		out[0] = '?'; out[1] = 0;
		const FNameEntry* e = o && FName::GNames ? FName::GNames->GetById(o->Name.ComparisonIndex) : nullptr;
		if (!e || e->Header.bIsWide) return;
		const size_t l = (std::min)((size_t)e->Header.Len, n - 1);
		memcpy(out, e->AnsiName, l); out[l] = 0;
	}
	static void Floor(const FVector& at, char* out, size_t n)
	{
		FHitResult hit;
		if (!Safety::Trace(at, FVector(at.X, at.Y, at.Z - 600.0f), &hit)) { sprintf_s(out, n, "nothing within 6 m below"); return; }
		UObject* c = (UObject*)hit.Component.Get();
		char cc[48], oc[48], mn[48] = "-";
		NameOf(IsLive(c) ? c->Class : nullptr, cc, sizeof(cc));
		NameOf(IsLive(c) ? c->Outer : nullptr, oc, sizeof(oc));
		const char* nav = "";
		if (IsLive(c) && Res::IsA(c, Res::cStaticMeshComp))
		{
			UObject* sm = nullptr; UObject* nc = nullptr;
			if (Mem::Get(c, 0x498, &sm) && IsLive(sm)) { NameOf(sm, mn, sizeof(mn)); Mem::Get(sm, 0x148, &nc); }
			nav = nc ? ", has NavCollision" : ", NO NavCollision";
		}
		sprintf_s(out, n, "%s of %s (mesh %s%s), slope %.0f, %.1f m below", cc, oc, mn, nav,
			acosf((std::min)(1.0f, hit.ImpactNormal.Z)) * 57.3f, (at.Z - hit.ImpactPoint.Z) / 100.0f);
	}

	// The tree's own Trapped key going on (its trapped branch is the jumping about), by height.
	static int g_Trapped[4] = {};
	static void Trapped(Bot& b)
	{
		UObject* bb = Fight::Board(b);
		UBlackboardComponent_GetValueAsBool_Params p{};
		if (!bb || !Mem::Get(b.ctrl, Res::Off(Res::pTrappedKey), &p.KeyName) || !Mem::Call(bb, Res::Fn(Res::fBBGetBool), &p)) return;
		if (p.ReturnValue && !b.trapped) g_Trapped[Band(b.loc.Z)]++;
		b.trapped = p.ReturnValue;
	}

	// Why: the tree's SetTrapped(reason) calls the AI manager's native ReportTrapped, which is
	// wrapped here. Inside it, the calling script frame is SetTrapped's, so its first local is the
	// reason (EBotTrappedSource) and its object is the bot's controller; the tree's goal keys
	// still hold the move that failed (the trapped branch has not yet put its escape point there).
	// FFrame (UE 4.26): Node at +0x10, Object +0x18, Code +0x20, Locals +0x28.
	static const char* const kTrapName[6] = { "none", "off the mesh", "stuck walking", "stuck climbing", "no valid option", "path failed" };
	static int g_TrapWhy[7] = {}, g_TrapLogs = 0, g_TrapAir = 0, g_TrapFightMove = 0;
	typedef void (*TrapFn)(UObject* context, void* stack, void* result);
	static TrapFn g_TrapOriginal = nullptr;

	static void OnReport(void* stack)
	{
		UObject* node = nullptr; UObject* ctrl = nullptr; uint8_t* locals = nullptr;
		if (!Mem::Get(stack, 0x10, &node) || node != (UObject*)Res::Fn(Res::fSetTrapped)) { g_TrapWhy[6]++; return; }
		Mem::Get(stack, 0x18, &ctrl); Mem::Get(stack, 0x28, &locals);
		uint8_t why = 0;
		if (!locals || !Mem::Read(locals, &why, 1) || why > 5) { g_TrapWhy[6]++; return; }
		if (!Match::Live()) return;   // the barge deck has no mesh: bots there are trapped by design
		Bot* bp = nullptr;
		for (auto& kv : Bots::g_Bots) if ((UObject*)kv.second.ctrl == ctrl) { bp = &kv.second; break; }
		if (!bp) return;
		Bot& b = *bp;
		// In the air (the cannon's flight, a fall, a bounce): the tree's searches for a place fail
		// mid-air and it reports trapped, but nothing jumps about. Counted on their own.
		if (!Bots::OnFeet(b.mode)) { g_TrapAir++; return; }
		g_TrapWhy[why]++;
		// The game's "stuck walking" is 0.6 s with no X velocity during a move task: a blow taken or
		// thrown on the way stops the bot that long. Counted apart from the stops with no montage.
		// The history it reads is kept whenever the probe is on (see Visit), not only on a test rig.
		if (why == 2 && Cfg::Probe)
			for (const Bot::Sample& sm : b.hist) if (sm.montage) { g_TrapFightMove++; break; }
		if (!Cfg::MeshCheck || g_TrapLogs >= 80) return;
		g_TrapLogs++;
		UObject* bb = Fight::Board(b);
		char detail[900] = "";
		// Who called SetTrapped: the previous script frame (FFrame +0x50), its function and object.
		char caller[100] = "?";
		UObject* callerObj = nullptr;
		{
			// The frame's PreviousFrame offset is found once: the first word from +0x48 whose target
			// holds a UFunction at its own +0x10.
			static int s_PrevOff = 0;
			for (int off = 0x48; !s_PrevOff && off <= 0x90; off += 8)
			{
				char* pr = nullptr; UObject* nd = nullptr; char k[32];
				if (Mem::Get(stack, off, &pr) && pr && Mem::Get(pr, 0x10, &nd) && IsLive(nd))
				{ NameOf(nd->Class, k, sizeof(k)); if (!strcmp(k, "Function")) { s_PrevOff = off; Logf("probe: script frames' PreviousFrame found at +0x%X", off); } }
			}
			char* prev = nullptr; UObject* pn = nullptr; UObject* po = nullptr;
			if (s_PrevOff && Mem::Get(stack, s_PrevOff, &prev) && prev && Mem::Get(prev, 0x10, &pn) && Mem::Get(prev, 0x18, &po))
			{
				char fn1[48], cl1[48];
				NameOf(IsLive(pn) ? pn : nullptr, fn1, sizeof(fn1));
				NameOf(IsLive(po) ? po->Class : nullptr, cl1, sizeof(cl1));
				_snprintf_s(caller, sizeof(caller), _TRUNCATE, "%s of %s", fn1, cl1);
				if (IsLive(po)) callerObj = po;
			}
		}
		// The move-to-item task's own numbers: where it projected the item, and its arrival radii.
		char task[220] = "";
		if (callerObj && Res::IsA(callerObj, Res::cBttMoveItem))
		{
			float ar = 0, av = 0; FVector q, pil;
			Mem::Get(callerObj, 0x104, &ar); Mem::Get(callerObj, 0x108, &av);
			Mem::Get(callerObj, 0x118, &q); Mem::Get(callerObj, 0x13C, &pil);
			float plen = 0.0f;
			const bool whole = Nav::PathTo(b.loc, pil, b.pawn, &plen);
			_snprintf_s(task, sizeof(task), _TRUNCATE, " [task: projected item (%.0f, %.0f, %.0f), %.1f m off in plan, %+.1f m up; radius %.0f, vertical %.0f; query extent (%.0f, %.0f, %.0f); path to it %s]",
				pil.X, pil.Y, pil.Z, Match::Dist2D(pil, b.loc) / 100.0f, (pil.Z - b.loc.Z) / 100.0f, ar, av, q.X, q.Y, q.Z,
				whole ? "whole" : Nav::g_LastPathPartial ? "PARTIAL" : "none");
		}
		if (why == 1 || !Nav::GameOnMesh(b.loc))
		{
			char f[220]; Floor(b.loc, f, sizeof(f));
			sprintf_s(detail, "%son a %s", why == 1 ? "" : "(no mesh under it) ", f);
		}
		else if (bb)
		{
			FVector goal; const char* kind = "actor";
			UObject* t = Key(b, bb, Res::pTargetActorKey);
			if (!t) { t = Key(b, bb, Res::pTargetItemKey); kind = "item"; }
			bool have = t && IsLiveActor((AActor*)t);
			if (have) goal = Bots::PawnLoc((AActor*)t);
			else
			{
				UBlackboardComponent_GetValueAsVector_Params vp{};
				kind = "place";
				have = Mem::Get(b.ctrl, Res::Off(Res::pTargetLocationKey), &vp.KeyName) && Mem::Call(bb, Res::Fn(Res::fBBGetVector), &vp)
					&& (vp.ReturnValue.X != 0.0f || vp.ReturnValue.Y != 0.0f) && fabsf(vp.ReturnValue.X) < 1.0e7f;
				goal = vp.ReturnValue;
			}
			float len = 0.0f;
			if (!have) sprintf_s(detail, "no goal in its keys");
			else
			{
				const bool whole = Nav::PathTo(b.loc, goal, b.pawn, &len);
				sprintf_s(detail, "its %s at (%.0f, %.0f, %.0f), %+.0f m up, %.0f m off; path %s%s; speed %.0f", kind, goal.X, goal.Y, goal.Z,
					(goal.Z - b.loc.Z) / 100.0f, Match::Dist2D(goal, b.loc) / 100.0f,
					whole ? "whole, " : Nav::g_LastPathPoints < 0 ? "none" : Nav::g_LastPathPartial ? "partial" : "too short",
					whole ? "" : "", sqrtf(b.vel.X * b.vel.X + b.vel.Y * b.vel.Y));
				if (whole) { char* e = detail + strlen(detail); _snprintf_s(e, sizeof(detail) - (e - detail), _TRUNCATE, "; %.0f m long", len / 100.0f); }
			}
		}
		{
			// Near a link? (a stall at a link's start is the link not being played)
			NavLinks::Link nl{};
			const float dl = NavLinks::NearestStart(b.loc, &nl);
			// The ring, and (stuck walking) what is in the way toward the path's next point.
			FVector rc; float rr = 0.0f;
			const bool ring = Match::Ring(&rc, &rr);
			USheikAIManager_IsActorInPostShrinkRing_Params pr{ b.pawn };
			const bool post = IsLive(SheikGameMode) && IsLive(SheikGameMode->AIManager) && Mem::Call((UObject*)SheikGameMode->AIManager, Res::Fn(Res::fInPostShrinkRing), &pr) && pr.ReturnValue;
			UObject* tgt = bb ? Key(b, bb, Res::pTargetActorKey) : nullptr;
			char* e0 = detail + strlen(detail);
			_snprintf_s(e0, sizeof(detail) - (e0 - detail), _TRUNCATE, "; %s the post-shrink ring (%.0f of %.0f m), combat target %s, our fight %s",
				post ? "inside" : "OUTSIDE", ring ? Match::Dist2D(b.loc, rc) / 100.0f : -1.0f, rr / 100.0f, tgt ? "yes" : "no", b.engaged ? "yes" : "no");
			if (why == 2 && Nav::g_LastPathPoints >= 2)
			{
				const FVector nx = Nav::g_LastPathNext;
				const float d = Match::Dist2D(nx, b.loc);
				if (d > 10.0f)
				{
					const FVector from(b.loc.X, b.loc.Y, b.loc.Z - 40.0f);
					const FVector to(b.loc.X + (nx.X - b.loc.X) / d * 150.0f, b.loc.Y + (nx.Y - b.loc.Y) / d * 150.0f, b.loc.Z - 40.0f);
					FHitResult hit;
					char blk[120] = "nothing";
					if (Safety::Trace(from, to, &hit))
					{
						char cc[48], oc[48];
						NameOf(IsLive((UObject*)hit.Component.Get()) ? ((UObject*)hit.Component.Get())->Class : nullptr, cc, sizeof(cc));
						NameOf(IsLive((UObject*)hit.Component.Get()) ? ((UObject*)hit.Component.Get())->Outer : nullptr, oc, sizeof(oc));
						_snprintf_s(blk, sizeof(blk), _TRUNCATE, "a %s of %s %.1f m ahead", cc, oc, Match::Dist3D(hit.ImpactPoint, from) / 100.0f);
					}
					char* e1 = detail + strlen(detail);
					_snprintf_s(e1, sizeof(detail) - (e1 - detail), _TRUNCATE, "; toward its next path point (%.0f m): %s", d / 100.0f, blk);
					char* e2 = detail + strlen(detail);
					const FVector* pp = Nav::g_LastPath;
					_snprintf_s(e2, sizeof(detail) - (e2 - detail), _TRUNCATE, "; path (%.0f, %.0f, %.0f) (%.0f, %.0f, %.0f) (%.0f, %.0f, %.0f)%s",
						pp[0].X, pp[0].Y, pp[0].Z, pp[1].X, pp[1].Y, pp[1].Z, Nav::g_LastPathPoints > 2 ? pp[2].X : 0.0f, Nav::g_LastPathPoints > 2 ? pp[2].Y : 0.0f, Nav::g_LastPathPoints > 2 ? pp[2].Z : 0.0f,
						Nav::g_LastPathPoints > 3 ? " ..." : "");
				}
			}
			uint8_t jf = 0; Mem::Read((char*)b.ctrl + 0x885, &jf, 1);   // UsingJumpOrFallNavLink
			AAIController_GetMoveStatus_Params ms{}; Mem::Call(b.ctrl, Res::Fn(Res::fGetMoveStatus), &ms);
			char* e = detail + strlen(detail);
			_snprintf_s(e, sizeof(detail) - (e - detail), _TRUNCATE, "; nearest link start %.1f m (drop %.0f m), jump/fall flag %d, move status %d; ours last: %s %.1f s ago, state %s",
				dl / 100.0f, (nl.a.Z - nl.b.Z) / 100.0f, jf, (int)ms.ReturnValue, b.lastAct ? b.lastAct : "nothing",
				b.lastActAt ? (GetTickCount64() - b.lastActAt) / 1000.0 : -1.0, kStateName[(int)b.state]);
		}
		Logf("trapped: %s at (%.0f, %.0f, %.0f), %s, mode %d/%d, from %s%s: %s", kTrapName[why], b.loc.X, b.loc.Y, b.loc.Z, kStateName[(int)b.state], b.mode, b.custom, caller, task, detail);
		{
			// What the character is doing: a move montage, any montage, root motion, its acceleration.
			AIGCharacter_GetCurrentMoveMontage_Params mm{}; ACharacter_GetCurrentMontage_Params cm{};
			ACharacter_IsPlayingRootMotion_Params rm{}; UCharacterMovementComponent_GetCurrentAcceleration_Params ac{};
			Mem::Call(b.pawn, Res::Fn(Res::fMoveMontage), &mm); Mem::Call(b.pawn, Res::Fn(Res::fCurMontage), &cm);
			Mem::Call(b.pawn, Res::Fn(Res::fRootMotion), &rm); Mem::Call(b.move, Res::Fn(Res::fCurAccel), &ac);
			char m1[64], m2[64];
			NameOf(IsLive((UObject*)mm.ReturnValue) ? (UObject*)mm.ReturnValue : nullptr, m1, sizeof(m1));
			NameOf(IsLive((UObject*)cm.ReturnValue) ? (UObject*)cm.ReturnValue : nullptr, m2, sizeof(m2));
			char hs[700]; History(b, hs, sizeof(hs));
			Logf("trapped   last 3 s (speed/accel/move status/state movement mode, M a montage@dm east,north>heading):%s", hs);
			{
				// How far it really went in those 3 s, and what is in front of it along its last
				// velocity, at its feet, knees and chest (a blocker the walk mesh does not know).
				const Bot::Sample& first = b.hist[b.histAt % 12];
				const float moved = sqrtf((b.loc.X - first.x) * (b.loc.X - first.x) + (b.loc.Y - first.y) * (b.loc.Y - first.y));
				float vx = 0, vy = 0;
				for (int k = 0; k < 12; k++) { const Bot::Sample& sm = b.hist[k]; if (sm.vx * sm.vx + sm.vy * sm.vy > vx * vx + vy * vy) { vx = sm.vx; vy = sm.vy; } }
				if (vx * vx + vy * vy < 100.0f)   // pressing without moving: the way it pushes
					for (int k = 0; k < 12; k++) { const Bot::Sample& sm = b.hist[k]; if (sm.ax * sm.ax + sm.ay * sm.ay > vx * vx + vy * vy) { vx = sm.ax; vy = sm.ay; } }
				const float vl = sqrtf(vx * vx + vy * vy);
				char blk[3][140] = { "-", "-", "-" };
				UObject* blocker = nullptr;
				if (vl > 10.0f)
					for (int k = 0; k < 3; k++)
					{
						static const float kH[3] = { -80.0f, -40.0f, 40.0f };
						const FVector from(b.loc.X, b.loc.Y, b.loc.Z + kH[k]);
						const FVector to(b.loc.X + vx / vl * 120.0f, b.loc.Y + vy / vl * 120.0f, b.loc.Z + kH[k]);
						FHitResult hit;
						if (Safety::Trace(from, to, &hit))
						{
							UObject* hc = (UObject*)hit.Component.Get();
							if (!blocker && IsLive(hc)) blocker = hc;
							char cc[40], oc[40];
							NameOf(IsLive(hc) ? hc->Class : nullptr, cc, sizeof(cc)); NameOf(IsLive(hc) ? hc->Outer : nullptr, oc, sizeof(oc));
							_snprintf_s(blk[k], sizeof(blk[k]), _TRUNCATE, "%s of %s at %.1f m (affects navigation %s)", cc, oc, Match::Dist3D(hit.ImpactPoint, from) / 100.0f,
								IsLive(hc) ? (Nav::AffectsNav(hc) ? "yes" : "no") : "?");
						}
						else strcpy_s(blk[k], "nothing");
					}
				Logf("trapped   moved %.1f m in those 3 s; ahead (its velocity, or its push): feet %s; knees %s; chest %s", moved / 100.0f, blk[0], blk[1], blk[2]);
				if (vl > 10.0f)
				{
					// Does the walk mesh go on through what is ahead? A ray along the mesh, 1.5 m.
					UNavigationSystemV1_NavigationRaycast_Params rp{};
					rp.WorldContextObject = (UObject*)Nav::g_World; rp.RayStart = b.loc; rp.RayStart.Z -= 80.0f;
					rp.RayEnd = FVector(b.loc.X + vx / vl * 150.0f, b.loc.Y + vy / vl * 150.0f, rp.RayStart.Z);
					const bool ok = Nav::g_Sys && Mem::Call(Nav::g_Sys, Res::Fn(Res::fNavRaycast), &rp);
					char bs[200] = "no blocker";
					UObject* sm = nullptr;
					if (blocker && Res::IsA(blocker, Res::cStaticMeshComp) && Mem::Get(blocker, 0x498, &sm) && IsLive(sm))
					{
						// Its asset: NavCollision (+0x148), BodySetup (+0xA8): trace flag (+0x31: 3 complex as
						// simple), simple shapes (AggGeom +0x48: spheres, boxes, capsules, convexes).
						UObject* nc = nullptr; UObject* bsu = nullptr; uint8_t ctf = 0xFF; int n[4] = { -1, -1, -1, -1 };
						Mem::Get(sm, 0x148, &nc); Mem::Get(sm, 0xA8, &bsu);
						if (IsLive(bsu)) { Mem::Get(bsu, 0x31, &ctf); for (int k = 0; k < 4; k++) Mem::Get(bsu, 0x50 + 0x10 * k, &n[k]); }
						char an[64] = "?"; NameOf(sm, an, sizeof(an));
						_snprintf_s(bs, sizeof(bs), _TRUNCATE, "mesh %s: NavCollision %s, trace flag %d, simple shapes %d/%d/%d/%d",
							an, !nc ? "none" : nc == Nav::g_SharedNavCol ? "ours" : "its own", ctf, n[0], n[1], n[2], n[3]);
					}
					Logf("trapped   the walk mesh ahead: %s (%.1f m); blocker %s", !ok ? "?" : rp.ReturnValue ? "ends" : "goes on 1.5 m", rp.ReturnValue ? Match::Dist2D(rp.HitLocation, b.loc) / 100.0f : 1.5f, bs);
				}
			}
			Logf("trapped   the character: move montage %s, montage %s, root motion %d, acceleration %.0f, speed %.0f; ours last: %s %.1f s ago",
				mm.ReturnValue ? m1 : "-", cm.ReturnValue ? m2 : "-", rm.ReturnValue,
				sqrtf(ac.ReturnValue.X * ac.ReturnValue.X + ac.ReturnValue.Y * ac.ReturnValue.Y), sqrtf(b.vel.X * b.vel.X + b.vel.Y * b.vel.Y),
				b.lastAct ? b.lastAct : "nothing", b.lastActAt ? (GetTickCount64() - b.lastActAt) / 1000.0 : -1.0);
		}
	}
	static void OnReportGuarded(void* stack) { __try { OnReport(stack); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
	static void TrapThunk(UObject* context, void* stack, void* result)
	{
		if (stack) OnReportGuarded(stack);
		g_TrapOriginal(context, stack, result);
	}
	static bool g_TrapHooked = false;
	static void HookTrapped()
	{
		if (g_TrapHooked || !Mem::g_FuncOff || !Cfg::Probe) return;
		UFunction* fn = Res::Fn(Res::fReportTrapped);
		if (!fn || !Res::Fn(Res::fSetTrapped)) return;
		g_TrapHooked = true;
		TrapFn orig = nullptr;
		if (!Mem::Get(fn, Mem::g_FuncOff, &orig) || !Res::InGameImage((uintptr_t)orig)) { Logf("probe: ReportTrapped's native entry does not look right - trapped reasons not counted"); return; }
		g_TrapOriginal = orig;
		TrapFn mine = &TrapThunk;
		if (Mem::Write((char*)fn + Mem::g_FuncOff, &mine, sizeof(mine))) Logf("probe: ReportTrapped wrapped, trapped reasons are counted");
	}

	// Once the ring's mesh is built (test rigs): the mesh levels under fixed points (surfaces by
	// trace, mesh by a thin projection every 50 cm) and how many ledge tops in the disc have mesh.
	static bool g_MeshChecked = false;
	static int g_OffLogs = 0;
	static void MeshCheck()
	{
		if (!Cfg::MeshCheck || g_MeshChecked || !Nav::g_RingBuilt) return;
		g_MeshChecked = true;
		static const float kPts[][2] = { { 14200.0f, -84400.0f }, { -7845.0f, -96959.0f }, { -3578.0f, -100507.0f }, { 17000.0f, -85200.0f }, { 16928.0f, -117461.0f } };
		for (const auto& pt : kPts)
		{
			char surf[160] = {}, mesh[240] = {};
			int sn = 0, mn = 0;
			float top = 12000.0f;
			for (int k = 0; k < 6; k++)
			{
				FHitResult hit;
				if (!Safety::Trace(FVector(pt[0], pt[1], top), FVector(pt[0], pt[1], -1500.0f), &hit)) break;
				sn += sprintf_s(surf + sn, sizeof(surf) - sn, " %.0f", hit.ImpactPoint.Z);
				top = hit.ImpactPoint.Z - 150.0f;
				if (sn > 140) break;
			}
			float last = -1.0e9f;
			for (float z = -1200.0f; z < 9000.0f && mn < 220; z += 50.0f)
			{
				UNavigationSystemV1_K2_ProjectPointToNavigation_Params pp{};
				pp.WorldContextObject = (UObject*)Nav::g_World; pp.Point = FVector(pt[0], pt[1], z); pp.QueryExtent = FVector(60.0f, 60.0f, 30.0f);
				if (Mem::Call(Nav::g_Sys, Res::Fn(Res::fNavProject), &pp) && pp.ReturnValue && pp.ProjectedLocation.Z - last > 100.0f)
				{
					last = pp.ProjectedLocation.Z;
					mn += sprintf_s(mesh + mn, sizeof(mesh) - mn, " %.0f", last);
				}
			}
			Logf("mesh check (%.0f, %.0f): surfaces at%s; mesh at%s", pt[0], pt[1], surf, mesh);
		}
		int n[2] = {}, on[2] = {};
		for (size_t i = 0; i < Ledges::g_At.size(); i += 7)
		{
			const FVector& a = Ledges::g_At[i];
			if (Match::Dist2D(a, Nav::g_RingAt) > Nav::g_RingR - 500.0f) continue;
			const int k = a.Z > 3000.0f;
			if (n[k] >= 300) continue;
			n[k]++; on[k] += Nav::GameOnMesh(FVector(a.X, a.Y, a.Z + 100.0f));
		}
		Logf("mesh check: ledge tops in the ring's disc the game can place a bot on: below Z 3000 %d/%d, above %d/%d", on[0], n[0], on[1], n[1]);
	}

	// TEST (SweatyBotsMeshMapM > 0): look for standable surfaces the walk mesh does not have,
	// over a square of MeshMapM metres around (MeshMapX, MeshMapY), on a 10 m grid. Once the
	// ring's mesh is built, each column is traced down; a surface above the water line, no
	// steeper than the mesh's own limit (44 deg), with no walk mesh in the game's own projection
	// just over it (120 cm), is logged with what it is. Sliced, so it never hitches, once per run.
	static bool g_MapDone = false;
	static int g_MapCols = 0, g_MapBad = 0, g_Shallow = 0, g_ShallowMesh = 0;
	static void MapCol(float x, float y)
	{
		g_MapCols++;
		float from = 3000.0f;
		for (int k = 0; k < 3; k++)
		{
			FHitResult hit;
			if (!Safety::Trace(FVector(x, y, from), FVector(x, y, -1300.0f), &hit)) return;
			const float z = hit.ImpactPoint.Z;
			const float slope = acosf((std::min)(1.0f, hit.ImpactNormal.Z)) * 57.3f;
			const bool mesh = Nav::GameOnMesh(FVector(x, y, z + 120.0f));
			// The band the water change opens up: the sea bed between the lethal top and the old
			// land line, counted apart so the map says whether those spots are meshed now.
			if (z <= Match::kBotWaterZ && z > Water::TopZ()) { g_Shallow++; g_ShallowMesh += mesh; }
			if (z > Water::TopZ() && slope <= 44.0f && !mesh)
			{
				char f[220];
				Floor(FVector(x, y, z + 60.0f), f, sizeof(f));
				// Why it may have been left out: its collision state, its navigation flag, and the
				// simple shapes the mesh builder gathers from (a mesh with complex collision only
				// never reaches the walk mesh).
				UObject* c = (UObject*)hit.Component.Get();
				int col = -1, affects = -1, shapes[4] = { -1, -1, -1, -1 }, trace = -1;
				if (IsLive(c))
				{
					UPrimitiveComponent_GetCollisionEnabled_Params gp{};
					if (Mem::Call(c, Res::Fn(Res::fGetCollisionEnabled), &gp)) col = (int)gp.ReturnValue;
					affects = Nav::AffectsNav(c) ? 1 : 0;
					UObject* sm2 = nullptr;
					if (Mem::Get(c, 0x498, &sm2) && IsLive(sm2))
					{
						UObject* bs = nullptr;
						if (Mem::Get(sm2, 0xA8, &bs) && IsLive(bs))
						{
							Mem::Get(bs, 0x50, &shapes[0]); Mem::Get(bs, 0x60, &shapes[1]);
							Mem::Get(bs, 0x70, &shapes[2]); Mem::Get(bs, 0x80, &shapes[3]);
							uint8_t tf = 0; Mem::Get(bs, 0x31, &tf); trace = tf;
						}
					}
				}
				Logf("mesh map: (%.0f, %.0f, %.0f) has no walk mesh over it: %s; collision %d, affects nav %d, simple shapes box %d sphere %d capsule %d convex %d, trace flag %d",
					x, y, z, f, col, affects, shapes[0], shapes[1], shapes[2], shapes[3], trace);
				g_MapBad++;
			}
			from = z - 50.0f;
			if (from < -1300.0f) return;
		}
	}

	static void MapStep()
	{
		if (g_MapDone || Cfg::MeshMapM <= 0 || !Nav::g_Sys || !Nav::g_RingBuilt) return;
		const int cells = Cfg::MeshMapM / 10;
		static int i = 0, j = 0;
		if (j > 2 * cells)
		{
			g_MapDone = true;
			Logf("mesh map: done, %d column(s) around (%.0f, %.0f), %d surface(s) with no walk mesh over them; shallow water band (%d surface(s) between z %.0f and %.0f): %d with mesh",
				g_MapCols, (float)Cfg::MeshMapX, (float)Cfg::MeshMapY, g_MapBad, g_Shallow, Water::TopZ(), Match::kBotWaterZ, g_ShallowMesh);
			return;
		}
		const double t0 = NowMs();
		while (NowMs() - t0 < 0.4 && j <= 2 * cells)
		{
			MapCol((float)Cfg::MeshMapX + (i - cells) * 10.0f, (float)Cfg::MeshMapY + (j - cells) * 10.0f);
			if (++i > 2 * cells) { i = 0; j++; }
		}
	}

	// Its last 3 s of visits: speed/accel/move status, state letter and movement mode, M while a
	// montage plays, @ where it was (decimetres from where it is now), > the way it was going.
	static void History(const Bot& b, char* hs, size_t n)
	{
		int hn = 0; hs[0] = 0;
		for (int k = 0; k < 12; k++)
		{
			const Bot::Sample& sm = b.hist[(b.histAt + k) % 12];
			const int head = (int)(atan2f(sm.vy, sm.vx) * 57.2958f);
			hn += _snprintf_s(hs + hn, n - hn, _TRUNCATE, " %u/%u/%u%c%u%s@%d,%d>%d", sm.speed, sm.accel, sm.status, "nlfFkcmgrE?"[sm.state < 10 ? sm.state : 10], sm.mode,
				sm.montage ? "M" : "", (int)((sm.x - b.loc.X) / 10.0f), (int)((sm.y - b.loc.Y) / 10.0f), head);
		}
	}

	// A bot frozen in place: its move asks a speed, nothing plays, and it does not move (the engine
	// keeps the velocity of a body it cannot move out of what it is stuck in). Logged when it starts,
	// with what came before and how near the nearest surface is round it.
	static int g_FrozenLogs = 0;
	static void Frozen(Bot& b, ULONGLONG now)
	{
		const Bot::Sample& cur = b.hist[(b.histAt + 11) % 12];
		const Bot::Sample& prev = b.hist[(b.histAt + 10) % 12];
		const bool still = cur.status == (uint8_t)EPathFollowingStatus::Moving && cur.speed > 100 && !cur.montage && Bots::OnFeet(b.mode)
			&& fabsf(cur.x - prev.x) < 2.0f && fabsf(cur.y - prev.y) < 2.0f && prev.status == cur.status;
		if (!still) { b.frozenAt = 0; return; }
		if (!b.frozenAt) { b.frozenAt = now; return; }
		if (b.frozenLogged == b.frozenAt || now - b.frozenAt < 500) return;
		b.frozenLogged = b.frozenAt;
		g_Frozen++;
		if (g_FrozenLogs >= 40) return;
		g_FrozenLogs++;
		// Nearest surface round its middle, from 1 m out inwards in 8 directions: nearer than its
		// capsule (34 cm) is a body inside something.
		float nearest = 1.0e9f; char what[96] = "nothing within 1 m";
		for (int k = 0; k < 8; k++)
		{
			const float a = k * 0.785398f;
			const FVector to(b.loc.X, b.loc.Y, b.loc.Z - 40.0f), from(to.X + cosf(a) * 100.0f, to.Y + sinf(a) * 100.0f, to.Z);
			FHitResult hit;
			if (!Safety::Trace(from, to, &hit)) continue;
			const float d = Match::Dist2D(hit.ImpactPoint, to);
			if (d >= nearest) continue;
			nearest = d;
			UObject* hc = (UObject*)hit.Component.Get();
			char oc[64] = "?"; NameOf(IsLive(hc) ? hc->Outer : nullptr, oc, sizeof(oc));
			_snprintf_s(what, sizeof(what), _TRUNCATE, "%s %.0f cm from its middle", oc, d);
		}
		char hs[700]; History(b, hs, sizeof(hs));
		Logf("frozen: a bot at (%.0f, %.0f, %.0f) asks %u cm/s but does not move; nearest surface: %s; ours last: %s %.1f s ago; last 3 s:%s",
			b.loc.X, b.loc.Y, b.loc.Z, cur.speed, what, b.lastAct ? b.lastAct : "nothing", b.lastAct ? (now - b.lastActAt) / 1000.0 : -1.0, hs);
	}

	static void Visit(Bot& b, bool live, ULONGLONG now)
	{
		if (!Cfg::Probe || !live || !b.landed) return;
		// The 3 s of history is kept whenever the probe is on, not only on a test rig with MeshCheck:
		// the frozen count and the trapped-with-a-montage count are both read out of it, and both
		// printed a hard zero on every server that was not a rig while it was kept behind MeshCheck.
		// Three engine calls, on a visit that already makes several.
		{
			AAIController_GetMoveStatus_Params ms{}; Mem::Call(b.ctrl, Res::Fn(Res::fGetMoveStatus), &ms);
			UCharacterMovementComponent_GetCurrentAcceleration_Params ac{}; Mem::Call(b.move, Res::Fn(Res::fCurAccel), &ac);
			Bot::Sample& sm = b.hist[b.histAt++ % 12];
			sm.speed = (uint16_t)(std::min)(65535.0f, sqrtf(b.vel.X * b.vel.X + b.vel.Y * b.vel.Y));
			sm.accel = (uint16_t)(std::min)(65535.0f, sqrtf(ac.ReturnValue.X * ac.ReturnValue.X + ac.ReturnValue.Y * ac.ReturnValue.Y));
			sm.status = (uint8_t)ms.ReturnValue; sm.state = (uint8_t)b.state;
			sm.x = b.loc.X; sm.y = b.loc.Y; sm.z = b.loc.Z; sm.vx = b.vel.X; sm.vy = b.vel.Y; sm.ax = ac.ReturnValue.X; sm.ay = ac.ReturnValue.Y;
			sm.mode = b.mode;
			AIGCharacter_GetCurrentMoveMontage_Params mm{}; ACharacter_GetCurrentMontage_Params cm{};
			Mem::Call(b.pawn, Res::Fn(Res::fMoveMontage), &mm); Mem::Call(b.pawn, Res::Fn(Res::fCurMontage), &cm);
			sm.montage = (mm.ReturnValue ? 1 : 0) | (cm.ReturnValue ? 2 : 0);
			Frozen(b, now);
		}
		Trapped(b);
		const Bot::Loot l = Read(b);
		if (b.lootRead)
		{
			const bool gained = l.items > b.loot.items || l.moves > b.loot.moves || l.perk > b.loot.perk
				|| l.maxHp > b.loot.maxHp + 1.0f || l.maxSt > b.loot.maxSt + 1.0f;
			if (gained)
			{
				b.lootGains++;
				g_LootByBand[Band(b.loc.Z)]++;
				if (b.topAt && now - b.topAt < 60000 && fabsf(b.loc.Z - b.topZ) < 1500.0f)
				{
					g_LootAtTop++;
					if (g_LootAtTop <= 20)
						Logf("probe: a bot took loot on top of what it climbed, at (%.0f, %.0f, %.0f), %.0f s after reaching the top",
							b.loc.X, b.loc.Y, b.loc.Z, (now - b.topAt) / 1000.0);
				}
			}
		}
		b.loot = l; b.lootRead = true;

		const float speed = sqrtf(b.vel.X * b.vel.X + b.vel.Y * b.vel.Y);
		if (b.state != State::Free || speed > 30.0f) { b.idleSince = 0; b.idleLogged = false; }
		AAIController_GetMoveStatus_Params ms{};
		const bool moving = Mem::Call(b.ctrl, Res::Fn(Res::fGetMoveStatus), &ms) && ms.ReturnValue == EPathFollowingStatus::Moving;

		// Blocked episodes.
		const bool blocked = b.state == State::Free && moving && speed < 30.0f;
		if (blocked && !b.blockSince) b.blockSince = now;
		else if (!blocked && b.blockSince)
		{
			const ULONGLONG d = now - b.blockSince;
			if (d >= 1500)
			{
				g_Blocked++;
				if (d < 5000) g_BlockedFast++; else if (d < 15000) g_BlockedMid++; else g_BlockedLong++;
			}
			b.blockSince = 0;
		}

		// Idle: still, no move, nothing to fight and nothing to fetch.
		if (b.state == State::Free && speed <= 30.0f && !moving)
		{
			UObject* bb = Fight::Board(b);
			const bool target = bb && (Key(b, bb, Res::pTargetActorKey) || Key(b, bb, Res::pTargetItemKey));
			if (target || b.engaged) { b.idleSince = 0; b.idleLogged = false; }
			else if (!b.idleSince) b.idleSince = now;
			else if (now - b.idleSince > 15000 && !b.idleLogged && g_IdleLogs < 30)
			{
				b.idleLogged = true; g_IdleLogs++;
				Logf("probe: a bot has been idle 15 s (no target, no item, no move) at (%.0f, %.0f, %.0f), %s",
					b.loc.X, b.loc.Y, b.loc.Z, kBandName[Band(b.loc.Z)]);
			}
		}
		else if (moving) { b.idleSince = 0; b.idleLogged = false; }
	}

	static void Lines(ULONGLONG now)
	{
		if (!Cfg::Probe) return;
		MeshCheck();
		if (Nav::g_RingBuilt)
		{
			Logf("probe: the walk mesh was being rebuilt in %d of the last %d frames", Nav::g_RebuildFrames, Nav::g_Frames);
			Nav::g_RebuildFrames = Nav::g_Frames = 0;
		}
		{
			// Standing bots the game can place on the mesh, by height.
			int st[4] = {}, on[4] = {};
			for (auto& kv : Bots::g_Bots)
			{
				const Bot& b = kv.second;
				if (!b.landed || (b.state != State::Free && b.state != State::Errand)) continue;
				const int band = Band(b.loc.Z);
				const bool m = Nav::GameOnMesh(b.loc);
				st[band]++; on[band] += m;
				if (!m && Cfg::MeshCheck && g_OffLogs++ < 60)
				{
					char f[220]; Floor(b.loc, f, sizeof(f));
					Logf("off the mesh: a standing bot at (%.0f, %.0f, %.0f) on a %s", b.loc.X, b.loc.Y, b.loc.Z, f);
				}
			}
			if (st[0] + st[1] + st[2] + st[3])
				Logf("probe: standing bots on the walk mesh: ground %d/%d, low %d/%d, high %d/%d, towers %d/%d; trapped so far %d (ground %d, low %d, high %d, towers %d); reported on its feet: off the mesh %d, stuck walking %d (%d with a montage in its last 3 s), stuck climbing %d, no valid option %d, path failed %d; in the air %d (other %d); frozen in place %d time(s)",
					on[0], st[0], on[1], st[1], on[2], st[2], on[3], st[3], g_Trapped[0] + g_Trapped[1] + g_Trapped[2] + g_Trapped[3],
					g_Trapped[0], g_Trapped[1], g_Trapped[2], g_Trapped[3], g_TrapWhy[1], g_TrapWhy[2], g_TrapFightMove, g_TrapWhy[3], g_TrapWhy[4], g_TrapWhy[5], g_TrapAir, g_TrapWhy[6], g_Frozen);
		}
		int total[4] = {}, idle[4] = {}, fighting[4] = {}, climbing[4] = {}, moves[3] = {};
		for (auto& kv : Bots::g_Bots)
		{
			const Bot& b = kv.second;
			if (!b.landed) continue;
			const int band = Band(b.loc.Z);
			total[band]++;
			idle[band] += b.idleSince && now - b.idleSince > 15000;
			fighting[band] += b.engaged != nullptr;
			climbing[band] += b.state == State::Climbing || b.state == State::Mantling;
			moves[(std::min)(b.loot.moves, 2)]++;
		}
		char buf[480]; int n = 0;
		for (int i = 0; i < 4; i++)
			n += _snprintf_s(buf + n, sizeof(buf) - n, _TRUNCATE, "%s%s %d (idle %d, fighting %d, climbing %d, loot taken here %d)",
				i ? "; " : "", kBandName[i], total[i], idle[i], fighting[i], climbing[i], g_LootByBand[i]);
		Logf("probe: by height: %s", buf);
		Logf("probe: rare boxes at the top: %d given, %d opened, %d not opened in 45 s", TopLoot::g_Given, TopLoot::g_Opened, TopLoot::g_NotOpened);
	Logf("probe: special moves 0/1/2+: %d/%d/%d; loot taken on top of a climb %d; climbs topped after a side move %d; "
			"blocked episodes %d (cleared under 5 s %d, 5-15 s %d, over 15 s %d)",
			moves[0], moves[1], moves[2], g_LootAtTop, Climb::g_TopsAfterSide, g_Blocked, g_BlockedFast, g_BlockedMid, g_BlockedLong);
	}
}

// ---------------------------------------------------------------------------------------------
// Rescue: a bot that is stuck, or has been outside the ring a long time, is moved somewhere
// useful. It is never rung out for it (the kit's stranded guard eliminated bots standing in the
// ring for "not moving"). Never a bot in a fight, on a wall, in the air or before the launch.
// ---------------------------------------------------------------------------------------------
namespace Rescue
{
	static int g_Stuck = 0, g_Outside = 0, g_Failed = 0, g_Storm = 0;

	// A destination: land inside the ring, on the walk mesh when the mesh is there.
	static const float kHumanNearCm = 5000.0f;   // 50 m, the range the kit's stranded guard used

	// Distance from a point to the nearest player in plan, or a large number with nobody on.
	static float PlayerClearance(const FVector& at)
	{
		float best = 1.0e12f;
		for (const Bots::Player& p : Bots::g_Players)
		{
			const float d = Match::Dist2D(p.loc, at);
			if (d < best) best = d;
		}
		return best;
	}

	// A point on the walk mesh within 3 m of the place. A prop centroid or a beach can be ground
	// with no mesh on it; a bot put there stands still with no path anywhere.
	static bool MeshPoint(const FVector& at, FVector* out)
	{
		FVector m;
		if (!Nav::Project(at, &m) || Match::Dist3D(m, at) > 300.0f || fabsf(m.Z - at.Z) > 200.0f) return false;
		*out = m;
		return true;
	}

	// True when the bot itself stands on the walk mesh. A bot off it cannot walk anywhere and is
	// invisible to a player looking at the map, so it is rescued even when a player is near.
	static bool OnWalkMesh(const Bot& b)
	{
		FVector m;
		return Nav::Project(b.loc, &m) && Match::Dist3D(m, b.loc) < 250.0f && fabsf(m.Z - b.loc.Z) < 200.0f;
	}

	static bool Destination(const Bot& b, FVector* out)
	{
		FVector c; float r;
		if (!Match::Ring(&c, &r)) return false;
		// A rescue must not put a bot on top of a player. First choice: a loot place well inside
		// the ring, not up a tower, at least 50 m from every player, the nearest such place to
		// the bot. With no clear place: the loot place farthest from any player. With no loot
		// place at all: a land point inside the ring, the one farthest from any player. Every
		// candidate must be on the walk mesh.
		FVector clearPlace, roomyPlace;
		float clearD = 1.0e12f, roomyClear = -1.0f;
		bool haveClear = false, haveRoomy = false;
		for (const Launch::Place& p : Launch::g_Places)
		{
			if (!p.ok || Match::Dist2D(p.at, c) > r * 0.7f || p.at.Z > 3000.0f) continue;
			FVector at;
			if (!MeshPoint(p.at, &at)) continue;
			const float d = Match::Dist3D(at, b.loc);
			const float clear = PlayerClearance(at);
			if (!haveRoomy || clear > roomyClear) { haveRoomy = true; roomyPlace = at; roomyClear = clear; }
			if (clear >= kHumanNearCm && (!haveClear || d < clearD)) { haveClear = true; clearPlace = at; clearD = d; }
		}
		if (haveClear) { *out = clearPlace; return true; }
		if (haveRoomy) { *out = roomyPlace; return true; }
		FVector best; float bestClear = -1.0f; bool have = false;
		for (int i = 0; i < 12; i++)
		{
			const float a = (float)(Rand32() % 6283) / 1000.0f;
			const float d = r * (0.1f + 0.75f * (float)(Rand32() % 1000) / 1000.0f);
			FVector g, at;
			if (!Safety::GroundUnder(FVector(c.X + cosf(a) * d, c.Y + sinf(a) * d, 15000.0f), 0.0f, &g) || !Safety::IsLand(g)) continue;
			if (i < 8 && g.Z > 3000.0f) continue;   // a roof or a tower top: try for the ground first
			if (!MeshPoint(g, &at)) continue;
			const float clear = PlayerClearance(at);
			if (!have || clear > bestClear) { have = true; best = at; bestClear = clear; }
		}
		if (have) { *out = best; return true; }
		return Safety::RingLand(out);
	}

	static bool HumanNearM(const Bot& b, float cm)
	{
		for (const Bots::Player& p : Bots::g_Players)
			if (Match::Dist3D(p.loc, b.loc) < cm) return true;
		return false;
	}

	// A real player close enough to be watching the bot: the bot is then not moved at all. A
	// bot pushed out of the ring by a player has to be seen trying to walk back, or being rung
	// out, and never blinking back inside; a stuck bot nearby is left where it is until the
	// player moves away. The list is the roster's own (real, connected players only, a handful
	// of entries at most, refreshed four times a second), so this is a few comparisons and
	// never a scan of the world.
	static int g_Held = 0;
	static void Held(const Bot& b, const char* why)
	{
		static ULONGLONG at = 0;
		const ULONGLONG now = GetTickCount64();
		if (now - at < 10000) return;
		at = now;
		Logf("rescue held (%s): a player is within %.0f m of (%.0f, %.0f, %.0f), the bot is left where it is",
			why, kHumanNearCm / 100.0f, b.loc.X, b.loc.Y, b.loc.Z);
	}
	static bool HumanNear(const Bot& b) { return HumanNearM(b, kHumanNearCm); }

	// The storm: the game's own ring-out countdown. A bot it is about to kill is moved into the
	// ring whatever it is doing (on a wall only at the last quarter), because the return errand
	// did not get it back in time.
	static bool StormRescue(Bot& b, ULONGLONG now)
	{
		const ASheikCharacter* ch = (const ASheikCharacter*)b.pawn;
		if (ch->bWithinRing) { b.outOfRingSince = 0; return false; }
		if (!b.outOfRingSince) b.outOfRingSince = now;
		if (now - b.movedAt < 5000) return false;
		// The game's countdown, our own clock of how long it has been out (in case the countdown
		// does not run the way it looks, as for a bot on a wall), or its health going. A bot stuck
		// on a wall under a ledge died at the old last-quarter threshold.
		const bool onWall = b.state == State::Climbing || b.state == State::Mantling;
		const float maxSec = ch->SecondsToDeath_MAX > 0.0f ? ch->SecondsToDeath_MAX : 0.0f;
		const bool timer = maxSec > 0.0f && ch->SecondsToDeath <= maxSec * (onWall ? 0.35f : 0.45f);
		const bool clock = (now - b.outOfRingSince) / 1000.0f >= (maxSec > 0.0f ? maxSec * 0.45f : 25.0f);
		const float maxHp = b.statHp > 1.0f ? b.statHp : ch->MaxHealth;
		const bool health = maxHp > 1.0f && ch->Health < maxHp * 0.35f;
		if (!timer && !clock && !health) return false;
		// A player near enough to watch: the bot is left to its own tree (walk back in) and to
		// the game's own ring-out. Being pushed out of the ring is part of the game.
		if (HumanNear(b) && OnWalkMesh(b)) { g_Held++; Held(b, "the storm was about to take it"); return false; }
		FVector dest;
		if (!Destination(b, &dest)) { g_Failed++; return false; }
		if (b.errand) Errand::End(b, "the storm was about to take it", false, now);
		if (!Safety::Teleport(b, dest, "the storm was about to take it", false, now)) { g_Failed++; return false; }
		g_Storm++;
		b.outOfRingSince = 0;
		return true;
	}

	static void Visit(Bot& b, bool live, ULONGLONG now)
	{
		if (!Cfg::Rescue || !live) return;
		// Any bot past the cannon's flight: a bot that caught a wall on the way down has never
		// stood on the island, and one stuck on a tower like that died to the storm three runs
		// running while this waited for it to land.
		if (b.state != State::Flight && StormRescue(b, now)) return;
		if (!b.landed) return;
		if (b.state != State::Free || Safety::Knocked(b, now) || (b.hitAt && now - b.hitAt < 10000))
		{
			b.anchorAt = 0; b.outsideSince = 0;
			return;
		}
		if (!b.anchorAt || Match::Dist3D(b.loc, b.anchor) > 500.0f) { b.anchor = b.loc; b.anchorAt = now; }

		FVector c; float r;
		// The game's own safe-now flag, the same one the fights and the ring return use. The
		// next-ring geometry here used to call a safe bot outside, and a bot inside the next
		// ring outside the current one.
		const bool outside = !Fight::InRing(b.pawn);
		if (!outside) b.outsideSince = 0;
		else if (!b.outsideSince) b.outsideSince = now;

		const char* why = nullptr;
		if (b.outsideSince && now - b.outsideSince > 30000) why = "outside the ring for 30 s";
		// Only a real player holds this one: two bots stuck near each other used to keep each
		// other stuck, because the old test counted every character.
		else if (now - b.anchorAt > 45000 && !HumanNearM(b, 3000.0f)) why = "has not moved 5 m in 45 s";
		if (!why || now - b.movedAt < 60000) return;
		// A bot off the walk mesh is stuck and effectively invisible; move it even if a player is
		// near, because it cannot be found where it is.
		if (HumanNear(b) && OnWalkMesh(b)) { g_Held++; Held(b, why); return; }

		FVector dest;
		if (Destination(b, &dest) && Safety::Teleport(b, dest, why, false, now))
		{
			b.rescues++;
			if (b.outsideSince) g_Outside++; else g_Stuck++;
		}
		else g_Failed++;
		b.anchorAt = 0; b.outsideSince = 0;
	}
}

bool Safety::TryCrossing(Bot& b, ULONGLONG now)
{
	if (!Cfg::Bouncers || !Cfg::Errands || b.errand || !Bouncer::g_CrossDone) return false;
	FVector goal, c; float r;
	if (b.engaged && Fight::IsCharacter(b.engaged)) goal = Bots::PawnLoc(b.engaged);
	else if (Match::Ring(&c, &r)) goal = c;
	else return false;
	const int x = Errand::PickCrossing(b, goal);
	if (x < 0) return false;
	Errand::StartBounce(b, 6, Bouncer::g_Crossings[x].pad, Bouncer::g_Crossings[x].land, now);
	return b.errand == 6;
}

bool Bouncer::Probe(Bot& b, ULONGLONG now)
{
	if (!Cfg::PadProbe || !g_Done || now - g_ProbeAt < 6000) return false;
	g_ProbeAt = now;
	// River-side tilted pads first (the crossings), then the rest.
	int pick = -1;
	if (g_CrossDone)
		for (int i = 0; i < (int)g_Pads.size(); i++)
			if (g_Pads[i].riverSide && !Flat(g_Pads[i]) && !g_Pads[i].measured && !g_Pads[i].probed) { pick = i; break; }
	for (size_t tries = 0; tries < g_Pads.size(); tries++)
	{
		Pad& p = pick >= 0 ? g_Pads[pick] : g_Pads[g_ProbeNext++ % g_Pads.size()];
		if (pick >= 0) { p.probed = true; pick = -1; }
		if (Flat(p) || p.measured) continue;
		FVector g;
		if (!Safety::GroundUnder(p.at, 300.0f, &g) || !Safety::IsLand(g)) continue;
		ASheikAICharacterController_ToggleFallDamageEnabled_Params fp{ false };
		Mem::Call(b.ctrl, Res::Fn(Res::fToggleFallDamage), &fp);
		b.fallDamageOff = true; b.fallDamageOffAt = now;
		AActor_K2_TeleportTo_Params tp{};
		tp.DestRotation = FRotator();
		bool placed = false;
		for (float up : { 250.0f, 500.0f, 900.0f })
		{
			tp.DestLocation = FVector(p.at.X, p.at.Y, p.at.Z + up);
			if (Mem::Call(b.pawn, Res::Fn(Res::fTeleportTo), &tp) && tp.ReturnValue) { placed = true; break; }
		}
		if (!placed) Logf("pad probe: the engine refused every drop onto the pad at (%.0f, %.0f, %.0f)", p.at.X, p.at.Y, p.at.Z);
		if (placed)
		{
			g_Probed++;
			Logf("pad probe: a bot dropped onto a tilted pad at (%.0f, %.0f, %.0f) intensity %.0f tilt (%.0f, %.0f, %.0f) pad rotation (%.0f, %.0f, %.0f)",
				p.at.X, p.at.Y, p.at.Z, p.intensity, p.offset.Pitch, p.offset.Yaw, p.offset.Roll, p.rot.Pitch, p.rot.Yaw, p.rot.Roll);
			return true;
		}
	}
	return false;
}

bool Safety::InlandDestination(const Bot& b, FVector* out)
{
	if (Rescue::Destination(b, out)) return true;
	return RingLand(out);
}

bool Safety::ClearOfPlayers(const FVector& at) { return Rescue::PlayerClearance(at) >= Rescue::kHumanNearCm; }

void Bots::OnStateChange(Bot& b, State from, State to, ULONGLONG now)
{
	Climb::OnEnter(b, from, to, now);
}

// Every frame: the one rule that owns the bot's state may move it.
static void Act(Bot& b, ULONGLONG now)
{
	Bots::SetRunSpeed(b);
	// A bot stuck bouncing on one pad is pushed off it. While it is being pushed, the unstick is
	// the one rule that owns this frame's input (Bouncer::Unstick::Drive returns true).
	if (Bouncer::Unstick::Drive(b, now)) return;
	// A blocked direct approach uses the shortcut hop before the chase; a hop owns the input.
	if (b.state == State::Free && Shortcut::Drive(b, now)) return;
	if (Fight::Chase(b, now)) return;
	switch (b.state)
	{
	case State::Climbing:
	case State::Mantling: Climb::Drive(b, now); break;
	case State::Grabbing: Climb::Lean(b); break;
	case State::Retreat: Bots::Input(b, b.retreatDir); break;
	case State::Errand: Errand::Drive(b, now); break;
	case State::Free: Fight::DodgeDue(b, now); break;
	case State::Falling: Errand::AirSteer(b, now); break;
	default: break;
	}
}

// Every bot death, with what most likely caused it, so a death of our making cannot hide.
static int g_DeathsSea = 0, g_DeathsFight = 0, g_DeathsStorm = 0, g_DeathsOther = 0, g_DeathLogs = 0;
void Bots::OnDied(Bot& b, ULONGLONG now)
{
	const AIGCharacter* ch = IsLive(b.pawn) ? (const AIGCharacter*)b.pawn : nullptr;
	const char* cause;
	// The sea only when the water that took it reaches the kill plane (before the planes are read,
	// when it went under the old line). A bot killed while wading in the shallows is not a sea death.
	FVector seaGround = b.loc;
	if (Water::Known()) Safety::GroundUnder(b.loc, 0.0f, &seaGround);   // on failure it keeps the body's own place
	const bool sea = Water::Known()
		? (Water::InDanger(b.loc) || !Water::SafeGround(seaGround))
		: (b.loc.Z < Match::kBotWaterZ || b.mode == kModeSwimming);
	if (sea) { cause = "the sea"; g_DeathsSea++; }
	else if ((b.hitAt && now - b.hitAt < 8000) || (b.downedAt && now - b.downedAt < 60000)) { cause = "a fight"; g_DeathsFight++; }
	else if (ch && !ch->bWithinRing) { cause = "the storm"; g_DeathsStorm++; }
	else { cause = "something else"; g_DeathsOther++; }
	if (g_DeathLogs++ < 40)
		Logf("death: a bot died to %s at (%.0f, %.0f, %.0f), state %s, mode %d/%d, last hit %.0f s before, %d loot taken",
			cause, b.loc.X, b.loc.Y, b.loc.Z, kStateName[(int)b.state], b.mode, b.custom,
			b.hitAt ? (now - b.hitAt) / 1000.0 : -1.0, b.lootGains);
}

void Bots::Forget(Bot& b)
{
	if (b.errand) { b.errand = 0; Errand::g_Active--; }
	if (b.invoker) Nav::g_Invokers--;   // the engine drops a destroyed actor's invoker itself
}

// ---------------------------------------------------------------------------------------------
// The frame.
// ---------------------------------------------------------------------------------------------
static void TickInner(UWorld* world, float dt)
{
	(void)dt;
	if (!world || !FName::GNames) return;
	const ULONGLONG now = GetTickCount64();
	double t = NowMs(), t1;
#define SB_STEP(name) t1 = NowMs(); Report::Step(name, t1 - t); t = t1
	Res::Step(now, 0.5);
	SB_STEP("resolver");
	if (!Res::g_Ready || !Host::IsBRMode()) return;

	// One-time work (the navigation setup, the ring invoker, the loot places) each makes the engine
	// or us do a lump of work, so at most one of them runs in a frame.
	Res::InstanceStep(world, 0.5);
	SB_STEP("map lap");
	bool busy = Nav::Step(world);
	SB_STEP("navigation");
	Climb::Step(world, now);
	SB_STEP("climb setup");
	busy = Launch::Step(world, busy) || busy;
	Probe::HookTrapped();
	NavLinks::Step(world);
	SB_STEP("launch places");
	if (!busy) Fight::Step(world);
	SB_STEP("fight setup");
	Bouncer::Step(world);
	SB_STEP("springboards");
	Ledges::Step(world);
	SB_STEP("ledges");
	Probe::MapStep();
	Water::Step();

	if (world != Bots::g_World)
	{
		Bots::g_World = world;
		Bots::g_Bots.clear();
		// Per match, not per process. Every tally and every log cap below is what the 30 s report
		// presents as this match's numbers, and the lines they gate are this module's main evidence:
		// spent for good, they made a quiet match read the same as a match where nothing happened,
		// and a "learned this match" figure that kept climbing across matches.
		Bouncer::g_Learned = 0; Bouncer::g_Logs = 0;
		Bouncer::Unstick::g_LogFire = Bouncer::Unstick::g_LogOutcome = 0;
		Bouncer::Unstick::g_LogMiss = Bouncer::Unstick::g_LogExcused = 0;
		Errand::g_Started = Errand::g_Done = Errand::g_Aborted = Errand::g_Jumps = 0;
		Errand::g_FootsLevel = Errand::g_FootsReachable = Errand::g_Stages = Errand::g_Rests = 0;
		Errand::g_Logs = Errand::g_RestLogs = Errand::g_FootTrace = Errand::g_BounceTrace = 0;
		Errand::g_Bounce[0] = Errand::g_Bounce[1] = Errand::g_Bounce[2] = 0;
		Errand::g_BounceLanded[0] = Errand::g_BounceLanded[1] = Errand::g_BounceLanded[2] = 0;
		Errand::g_BounceChase = Errand::g_Elbows = Errand::g_AirDodges = Errand::g_CrossLogs = 0;
		Shortcut::g_Tries = Shortcut::g_Through = Shortcut::g_Logs = 0;
		TopLoot::g_Given = TopLoot::g_Opened = TopLoot::g_NotOpened = TopLoot::g_Logs = 0;
		Fight::g_Fails = Fight::g_Dodges = 0;
		Fight::LastTeam::Reset();
	}
	Bots::Roster(now);
	SB_STEP("roster");
	const bool live = Match::Live();
	Fight::LastTeam::Tick(live, now);

	int visits = 0;
	for (auto& kv : Bots::g_Bots)
	{
		Bot& b = kv.second;
		if (!Bots::Observe(b, now)) continue;
		SB_STEP("observe");
		// A player is taking this body over: dllmain has it frozen on its spot for the state copy. Our own
		// steering kept driving such a bot - a climb and a hop at the takeover spot 65 ms after it, and the
		// body and the player both ended 7 m lower (live a live server 2026-11-04). Its errand and its path
		// end once, then nothing here touches it.
		if (Host::TakeoverHeld(b.pawn))
		{
			if (!b.takeoverHeld)
			{
				b.takeoverHeld = true;
				if (b.errand) Errand::End(b, "held: a player is taking it over", false, now);
				if (IsLive(b.ctrl)) Mem::Call(b.ctrl, Res::Fn(Res::fStopMovement), nullptr);
			}
			continue;
		}
		b.takeoverHeld = false;   // a takeover that was undone gives the bot back
		Bots::SetState(b, Bots::Classify(b, live, now), now);
		SB_STEP("classify");
		Safety::FrameCheck(b, live, now);
		SB_STEP("safety");
		Bouncer::Watch(b, now);
		SB_STEP("bounce watch");
		Act(b, now);
		SB_STEP("act");
		if (now >= b.nextVisit && visits < 4)
		{
			visits++;
			b.nextVisit = now + 250;
			Safety::Visit(b, live, now);
			Rescue::Visit(b, live, now);
			Fight::Visit(b, live, now);
			Shortcut::Arm(b, live, now);
			Fight::ProfileVisit(b);
			// The probe's answer ends the visit early, and it is a call of its own, so it is measured
			// with the group above rather than left to fall into whichever step came next.
			const bool probe = live && b.landed && b.state == State::Free && !b.errand && Bouncer::Probe(b, now);
			SB_STEP("visit: safety/fight/probe");
			if (!probe)
			{
				Errand::Visit(b, live, now);
				if (b.wantTopLoot && b.state == State::Free) { b.wantTopLoot = false; TopLoot::Give(b, now); }
				TopLoot::Visit(b, now);
				SB_STEP("visit: errand/top loot");
				Probe::Visit(b, live, now);
				Climb::Visit(b);
				Climb::Entry(b, now);
				Climb::ClimbVisit(b, now);
				Nav::Visit(b, live, now);
				SB_STEP("visit: probe/climb/nav");
			}
		}
	}
	SB_STEP("bots");
#undef SB_STEP
}

static void TickGuarded(UWorld* world, float dt)
{
	__try { TickInner(world, dt); }
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		static int s_Faults = 0;
		if (s_Faults++ < 20) Host::Log("[SWEATYBOTS] a fault in the frame pass - skipped this frame");
	}
}

void Tick(UWorld* world, float dt)
{
	if (!Cfg::Enabled) return;
	const double t0 = NowMs();
	TickGuarded(world, dt);
	Report::Frame(NowMs() - t0);
	Report::Maybe(GetTickCount64());
}

// The 30 s report, a few short lines (the kit's log cuts a line at 512 characters).
static void ReportLines()
{
	// An empty server (no bots yet, or between matches) gets only the time line.
	if (!Res::g_Ready || !Host::IsBRMode() || Bots::g_Bots.empty()) return;
	char buf[400];
	int n = _snprintf_s(buf, sizeof(buf), _TRUNCATE, "bots %d (", (int)Bots::g_Bots.size());
	bool first = true;
	for (int s = 1; s < (int)State::Count; s++)
	{
		const int c = Bots::CountIn((State)s);
		if (!c) continue;
		n += _snprintf_s(buf + n, sizeof(buf) - n, _TRUNCATE, "%s%s %d", first ? "" : ", ", kStateName[s], c);
		first = false;
	}
	_snprintf_s(buf + n, sizeof(buf) - n, _TRUNCATE, "), players %d, alive %d; own nav invokers %d; climb switches on %d bot(s)",
		(int)Bots::g_Players.size(), Bots::g_Alive, Nav::g_Invokers, Climb::g_Switched);
	Logf("%s", buf);
	{
		// The game's safe-now flag is the truth; this counts the bots where it disagrees with
		// the safe-now ring's geometry, so a wrong source shows up as a number.
		FVector rc; float rr;
		int mix = 0;
		if (Match::CurrentRing(&rc, &rr))
			for (auto& kv : Bots::g_Bots)
			{
				const Bot& b = kv.second;
				if (!IsLiveActor(b.pawn)) continue;
				const bool flag = Fight::InRing(kv.first);
				const bool geo = Match::Dist2D(b.loc, rc) <= rr + 1000.0f;
				if (flag != geo) mix++;
			}
		if (mix) Logf("ring: the game's safe-now flag and the safe-now geometry disagree on %d bot(s)", mix);
	}
	Logf("climbs: %d started, %d topped (best %.0f m), %d let go, %d side moves, %d gave up (%d let go on purpose); presses %d (%d became climbs); path stops on a wall %d",
		Climb::g_Starts, Climb::g_Tops, Climb::g_TopBest / 100.0f, Climb::g_LetGo, Climb::g_SideMoves, Climb::g_GaveUp, Climb::g_Released,
		Climb::g_Presses, Climb::g_Converted, Climb::g_PathStops);
	Logf("safety: %d water guard stops, %d saved from the sea, %d back to the deck; moved %d stuck, %d outside the ring, %d from the storm, %d found nowhere, %d held (a player near); teleports %d (%d refused); stuck since the launch: %d moved inland, %d removed; stuck on a wall: %d let go, %d moved; did nothing all match: %d removed",
		Safety::g_Guards, Safety::g_Saves, Safety::g_DeckReturns, Rescue::g_Stuck, Rescue::g_Outside, Rescue::g_Storm, Rescue::g_Failed, Rescue::g_Held,
		Safety::g_Teleports, Safety::g_Refused, Safety::g_FlightMoved, Safety::g_FlightRemoved, Safety::g_WallReleased, Safety::g_WallMoved, Safety::g_IdleRemoved);
	Logf("errands this match: %d started, %d done, %d ended early, %d going now; %d jump(s) over something it could not climb; wall feet: %d on its own level, %d found by path",
		Errand::g_Started, Errand::g_Done, Errand::g_Aborted, Errand::g_Active, Errand::g_Jumps, Errand::g_FootsLevel, Errand::g_FootsReachable);
	Logf("errands this match: %d climb stage(s) planned to a ledge, %d rest(s) holding block for stamina", Errand::g_Stages, Errand::g_Rests);
	Logf("bouncers: throw table %d loaded + %d learned this match, %d probe drop(s); %d crossing(s) known",
		Bouncer::g_Loaded, Bouncer::g_Learned, Bouncer::g_Probed, (int)Bouncer::g_Crossings.size());
	Logf("bouncers this match: bounces up %d (landed %d, %d after a target), crossings %d (landed %d), elbow drops tried %d (%d attacks over the target); air dodges %d",
		Errand::g_Bounce[0], Errand::g_BounceLanded[0], Errand::g_BounceChase, Errand::g_Bounce[1], Errand::g_BounceLanded[1],
		Errand::g_Bounce[2], Errand::g_Elbows, Errand::g_AirDodges);
	Logf("bounce unstick this match: pushed %d bot(s) that kept going up and coming back down without getting anywhere (%d got somewhere, %d did not, %d push(es) turned or dropped for water or a blocked way, %d left alone in a fight)",
		Bouncer::Unstick::g_Pushed, Bouncer::Unstick::g_Left, Bouncer::Unstick::g_Held, Bouncer::Unstick::g_Turned, Bouncer::Unstick::g_Excused);
	{
		static const char* const kKind[8] = { "", "up to loot", "up after a fight", "back into the ring", "to open a rare box",
			"bouncing up", "bouncing across the water", "bouncing for an elbow drop" };
		for (int k = 1; k < 8; k++)
		{
			char eb[400]; int en = 0;
			for (int r = 0; r < Errand::kReasonCount; r++)
				if (Errand::g_Ends[k][r]) en += _snprintf_s(eb + en, sizeof(eb) - en, _TRUNCATE, "%s%s %d", en ? ", " : "", Errand::kReasons[r], Errand::g_Ends[k][r]);
			if (en) Logf("errands %s: %s", kKind[k], eb);
		}
	}
	if (Shortcut::g_Tries) Logf("shortcuts: %d hop(s) at what is between a bot and its target, %d through", Shortcut::g_Tries, Shortcut::g_Through);
	Logf("deaths: %d in the sea, %d in fights, %d to the storm, %d other", g_DeathsSea, g_DeathsFight, g_DeathsStorm, g_DeathsOther);
	Logf("launch: %d asked, %d aimed at loot, %d left as the game's; landed %d (%d at a loot place, %d of them with rare boxes, %d high up, highest Z %.0f)",
		Launch::g_Calls, Launch::g_Aimed, Launch::g_KeptNative, Launch::g_Landed, Launch::g_LandedAtPlace, Launch::g_LandedAtRare, Launch::g_LandedHigh,
		Launch::g_Landed ? Launch::g_LandedMaxZ : 0.0f);
	int ready = 0, drinks[4] = {}; float hpMin = 1.0e9f, hpMax = 0.0f, stMin = 1.0e9f, stMax = 0.0f;
	for (auto& kv : Bots::g_Bots)
	{
		ready += kv.second.ready;
		drinks[(std::min)(kv.second.drinks, 3)]++;
		const Bot& kb = kv.second;
		hpMin = (std::min)(hpMin, kb.statHp); hpMax = (std::max)(hpMax, kb.statHp);
		stMin = (std::min)(stMin, kb.statSt); stMax = (std::max)(stMax, kb.statSt);
	}
	if (Bots::g_Bots.empty()) hpMin = stMin = 0.0f;
	Logf("fight this match: %d blocked or missed attacks, %d dodge rolls after one; bounces seen %d", Fight::g_Fails, Fight::g_Dodges, Bouncer::g_Bounces);
	Logf("fight: %d bot(s) ready (%.0f s after landing on average), hunted %d player(s) and %d bot(s); fighting now %d (%d with a player); "
		"targets kept up %d time(s); %d fights over, %d of them over 10 m of height (tallest %.0f m); modified max health %.0f-%.0f, max stamina %.0f-%.0f; drinks 0/1/2/3+: %d/%d/%d/%d",
		ready, Fight::g_Readies ? Fight::g_ReadySecSum / Fight::g_Readies : 0.0, Fight::g_Hunts, Fight::g_HuntsBot,
		Fight::Engaged(false), Fight::Engaged(true), Fight::g_Reasserts, Fight::g_Ended, Fight::g_TallChases, Fight::g_TallestChase / 100.0f,
		hpMin, hpMax, stMin, stMax, drinks[0], drinks[1], drinks[2], drinks[3]);
	Probe::Lines(GetTickCount64());
}

// The press at a corpse. An eliminated bot leaves a SheikAIDeadController behind, and the
// game's own PressInputEvent handler faults on it every time (inside its name lookup for the
// input track): a fault a second for as long as the corpse is on the field. Dropped, in every
// mode.
static int g_DeadPresses = 0;

bool OnProcessEvent(UObject* object, UFunction* function, void* parms)
{
	if (!Cfg::Enabled || !Res::g_Ready || !function) return false;
	if ((function == Res::Fn(Res::fAttackResultBP) || function == Res::Fn(Res::fAttackResult)) && parms && object)
	{
		Fight::OnAttackResult(object, ((ASheikAICharacterController_BPOnAttackResultDetermined_Params*)parms)->AttackResult);
		return false;
	}
	if (function != Res::Fn(Res::fPressInputEvent)) return false;
	if (!object || !Res::IsA(object, Res::cSheikAIDeadController)) return false;
	if (g_DeadPresses++ < 5) Logf("dropped a PressInputEvent on a dead bot's controller (the handler faults on it)");
	return true;
}


bool LandedCount(int* alive, int* landed)
{
	if (!Cfg::Enabled) return false;
	int a = 0, l = 0;
	for (const auto& kv : Bots::g_Bots)
	{
		if (kv.second.dead) continue;
		a++;
		if (kv.second.landed) l++;
	}
	if (!a) return false;
	if (alive) *alive = a;
	if (landed) *landed = l;
	return true;
}

void SetSpawnerDeck(float x, float y, float z)
{
	g_Deck = FVector(x, y, z);
	g_HasDeck = true;
}

// A player is taking this bot's body over (dllmain, the mid-match takeover). The bot can be deep
// in the storm with its ring-out countdown already running, and the player would inherit that with
// no way back, so the body is first moved the way a bot the storm is about to take is moved: a
// loot place well inside the ring, on the walk mesh, 50 m from every player.
bool MoveForTakeover(AActor* pawn, float* x, float* y, float* z)
{
	if (!Cfg::Enabled || !Res::g_Ready || !IsLiveActor(pawn)) return false;
	auto it = Bots::g_Bots.find(pawn);
	if (it == Bots::g_Bots.end()) return false;
	Bot& b = it->second;
	if (!IsLive(b.ctrl)) return false;
	b.loc = Bots::PawnLoc(pawn);
	const ULONGLONG now = GetTickCount64();
	FVector dest;
	if (!Rescue::Destination(b, &dest)) return false;
	if (b.errand) Errand::End(b, "moved: a player is taking it over", false, now);
	if (!Safety::Teleport(b, dest, "a player is taking it over", false, now)) return false;
	const FVector at = Bots::PawnLoc(pawn);
	if (x) *x = at.X;
	if (y) *y = at.Y;
	if (z) *z = at.Z;
	return true;
}

bool IsSteady(AActor* pawn)
{
	if (!Cfg::Enabled || !Res::g_Ready || !IsLiveActor(pawn)) return true;
	auto it = Bots::g_Bots.find(pawn);
	if (it == Bots::g_Bots.end()) return true;
	const Bot& b = it->second;
	if (b.errand || b.state != State::Free) return false;
	if (b.mode != kModeWalking && b.mode != kModeNavWalking) return false;
	return GetTickCount64() >= b.shortcutUntil;
}

} // namespace SweatyBots
