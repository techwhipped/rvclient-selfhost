// RingHud.cpp - see RingHud.h.
#include "pch.h"
#include "RingHud.h"
#include "Logger.h"

#include "SDK/Engine_Classes.h"
#include "SDK/UMG_Classes.h"
#include "SDK/WBP_Sheik_MatchInfo_Classes.h"
#include "SDK/WBP_Sheik_RingOutTimer_Classes.h"
#include "SDK/WBP_Sheik_GameFlowAnnouncements_Classes.h"
#include "SDK/Sheik_Classes.h"
#include "SDK/IGActorSystem_Classes.h"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <string>

using namespace CG;

namespace
{
	using Clock = std::chrono::steady_clock;

	// The line waiting to be applied. Filled from the ClientMessage hook, used by the HUD draw; both run on
	// the game thread, the lock only keeps it safe if that ever changes.
	std::mutex g_Lock;
	bool g_Pending = false;
	bool g_Shrinking = false;
	int g_Seconds = 0;
	Clock::time_point g_At{};

	// A line is only good for a little while: the seconds it carries run down from when it arrived, and
	// a widget that never shows up in that time is not waited for.
	constexpr int kKeepSeconds = 15;

	int ApplyLeaf(UWidgetBlueprintLibrary* Lib, UWorld* World, bool Shrinking, int Seconds)
	{
		__try
		{
			TArray<UUserWidget*> Found;
			Lib->GetAllWidgetsOfClass(World, &Found, UWBP_Sheik_MatchInfo_C::StaticClass(), false);
			int Done = 0;
			for (int I = 0; I < Found.Count(); I++)
			{
				auto* W = static_cast<UWBP_Sheik_MatchInfo_C*>(Found[I]);
				if (!W) continue;
				// The same calls the game makes when a ring starts holding or shrinking.
				if (Shrinking) W->OnRingStartsSkrinking_cb(static_cast<float>(Seconds));
				else W->OnRingStartsWaiting_cb(Seconds);
				Done++;
			}
			return Done;
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
	}
}

namespace RingHud
{
	void OnLine(const std::string& Line)
	{
		// "RVSPEC|G|w,93"
		const size_t P = Line.find('|', 7);
		if (P == std::string::npos || P + 3 > Line.size()) return;
		const char Kind = Line[P + 1];
		if ((Kind != 'w' && Kind != 's') || Line[P + 2] != ',') return;
		const int Seconds = std::atoi(Line.c_str() + P + 3);
		if (Seconds <= 0 || Seconds > 900) return;
		RingOutHud::Arm();
		std::lock_guard<std::mutex> L(g_Lock);
		g_Pending = true;
		g_Shrinking = Kind == 's';
		g_Seconds = Seconds;
		g_At = Clock::now();
	}

	void Tick(ABP_InGameHUD_C* Hud)
	{
		bool Shrinking;
		int Seconds;
		{
			std::lock_guard<std::mutex> L(g_Lock);
			if (!g_Pending) return;
			const int Gone = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - g_At).count());
			if (Gone > kKeepSeconds) { g_Pending = false; RVLog::Line("RINGHUD", "no ring timer on screen to update - skipped"); return; }
			Shrinking = g_Shrinking;
			Seconds = g_Seconds - Gone;
		}
		if (Seconds <= 0) { std::lock_guard<std::mutex> L(g_Lock); g_Pending = false; return; }
		static UWidgetBlueprintLibrary* Lib = nullptr;
		if (!Lib) Lib = UObject::FindObject<UWidgetBlueprintLibrary>();
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (!Lib || !World || !Hud) return;
		const int Done = ApplyLeaf(Lib, World, Shrinking, Seconds);
		if (Done == 0) return;   // the match HUD is not built yet: try again next frame
		std::lock_guard<std::mutex> L(g_Lock);
		g_Pending = false;
		RVLog::Line("RINGHUD", std::string("ring timer set after a takeover: ") + (Shrinking ? "shrinking" : "holding") +
			", " + std::to_string(Seconds) + " s left" + (Done < 0 ? " (failed)" : ""));
	}
}

namespace
{
	// The one question being answered (one takeover at a time per player).
	struct FloorQuestion
	{
		bool Active = false;
		unsigned Id = 0;
		float X = 0.0f, Y = 0.0f, Z = 0.0f;
		Clock::time_point At{}, NextLook{};
		int Answered = -1;   // what we last told the server: -1 nothing, 0 no floor yet, 1 the floor is there
	};
	FloorQuestion g_Floor;
	constexpr int kFloorGiveUpSeconds = 15;      // the server holds nobody longer than 10 s
	constexpr int kFloorLookEveryMs = 200;

	// Our own game's view: something solid under the spot, near the height the server named. The trace starts
	// 1.5 m over the spot and ends 4 m under it, our own character left out.
	bool FloorHere(UWorld* World, APawn* Own, float X, float Y, float Z)
	{
		static UKismetSystemLibrary* Ksl = UObject::FindObject<UKismetSystemLibrary>();
		if (!Ksl || !World) return false;
		AActor* IgnoreOne[1] = { reinterpret_cast<AActor*>(Own) };
		TArray<AActor*> Ignore;
		Ignore._data = IgnoreOne;
		Ignore._count = Ignore._max = Own ? 1 : 0;
		FHitResult Hit{};
		const bool Blocked = Ksl->LineTraceSingle(World, FVector(X, Y, Z + 150.0f), FVector(X, Y, Z - 400.0f),
			ETraceTypeQuery::TraceTypeQuery1, false, Ignore, EDrawDebugTrace::None, &Hit, true, FLinearColor(), FLinearColor(), 0.0f);
		return Blocked && Hit.ImpactPoint.Z >= Z - 150.0f;
	}
	int FloorHereLeaf(UWorld* World, APawn* Own, float X, float Y, float Z)
	{
		__try { return FloorHere(World, Own, X, Y, Z) ? 1 : 0; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
	}

	bool AnswerLeaf(APlayerController* Pc, const wchar_t* Text)
	{
		__try { Pc->ServerChangeName(FString(Text)); return true; }
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	// Look for the floor and tell the server when the answer changes.
	void Look(APlayerController* Pc)
	{
		if (!g_Floor.Active || !Pc) return;
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		const int Have = FloorHereLeaf(World, Pc->AcknowledgedPawn, g_Floor.X, g_Floor.Y, g_Floor.Z);
		const int Now = Have > 0 ? 1 : 0;
		if (Now == g_Floor.Answered) return;
		static std::wstring s_Text;   // FString points at it during the call
		s_Text = L"#RVF|" + std::to_wstring(g_Floor.Id) + L"|" + std::to_wstring(Now);
		if (!AnswerLeaf(Pc, s_Text.c_str())) return;
		g_Floor.Answered = Now;
		RVLog::Line("TAKEOVER", std::string("floor under the bot we are taking over: ") + (Now ? "here" : "not here yet") +
			" (question " + std::to_string(g_Floor.Id) + ")");
		if (Now) g_Floor.Active = false;
	}
}

namespace TakeoverFloor
{
	void OnLine(const std::string& Line, APlayerController* Pc)
	{
		// "RVSPEC|P|<id>|x,y,z"
		unsigned Id = 0;
		float X = 0.0f, Y = 0.0f, Z = 0.0f;
		if (sscanf_s(Line.c_str() + 9, "%u|%f,%f,%f", &Id, &X, &Y, &Z) != 4 || !Id) return;
		RingOutHud::Arm();
		if (!(g_Floor.Active && g_Floor.Id == Id))
		{
			g_Floor = FloorQuestion{};
			g_Floor.Active = true;
			g_Floor.Id = Id;
			g_Floor.X = X; g_Floor.Y = Y; g_Floor.Z = Z;
			g_Floor.At = Clock::now();
		}
		else
			g_Floor.Answered = -1;   // asked again: the last answer may have been lost, say it again
		Look(Pc);
	}

	void Tick(ABP_InGameHUD_C* Hud)
	{
		if (!g_Floor.Active || !Hud) return;
		const Clock::time_point Now = Clock::now();
		if (Now - g_Floor.At > std::chrono::seconds(kFloorGiveUpSeconds)) { g_Floor.Active = false; return; }
		if (Now < g_Floor.NextLook) return;
		g_Floor.NextLook = Now + std::chrono::milliseconds(kFloorLookEveryMs);
		Look(reinterpret_cast<AHUD*>(Hud)->PlayerOwner);
	}
}

namespace
{
	// The takeover character being watched. All game thread (ClientMessage hook and HUD draw).
	struct RingOutWatch
	{
		bool Armed = false;
		UWorld* World = nullptr;
		APawn* Pawn = nullptr;            // the character the numbers belong to; a new one starts over
		bool Driving = false;             // the game's value isn't following: we feed the widgets
		int Shown = 0x7fffffff;           // what we last handed the widgets
		int Idle = 0;                     // the game's value with no countdown running (read on a new character)
		int GameLast = 0x7fffffff;        // the game's value at the last look
		Clock::time_point GameSince{};    // since when the game's value is unchanged while a countdown runs
		Clock::time_point NextLook{};
		int Logs = 0;
	};
	RingOutWatch g_RingOut;
	constexpr int kRingOutLookEveryMs = 250;
	constexpr int kRingOutGameStaleMs = 1500;   // a running countdown the game hasn't moved for this long: not followed

	struct RingOutRead { bool Ok = false; bool Running = false; int Seconds = 0; int GameShown = 0; bool HaveGame = false; };

	RingOutRead ReadLeaf(UWorld* World, APlayerController* Pc, APawn* Pawn)
	{
		RingOutRead R;
		__try
		{
			if (!World || !Pc || !Pawn || !Pawn->IsA(ASheikCharacter::StaticClass())) return R;
			auto* Ch = reinterpret_cast<ASheikCharacter*>(Pawn);
			AGameStateBase* Gs = World->GameState;
			if (!Gs) return R;
			const float Now = Gs->GetServerWorldTimeSeconds();
			const float Exit = Ch->LastRingExitTimeStamp, End = Ch->ExpectedRingoutTimeStamp;
			R.Ok = true;
			R.Running = !Ch->bIsDead && Exit >= 0.0f && End < 1.0e8f && End > Now - 1.0f;
			if (R.Running) R.Seconds = static_cast<int>(std::ceil(End - Now));
			if (R.Seconds < 0) R.Seconds = 0;
			UIGGameInfo* Gi = reinterpret_cast<AIGPlayerController*>(Pc)->IGGameInfo;
			if (Gi && Gi->IsA(USheikGameInfo::StaticClass()))
			{
				R.GameShown = reinterpret_cast<USheikGameInfo*>(Gi)->RingOutTimeUIDisplayed;
				R.HaveGame = true;
			}
			return R;
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return RingOutRead{}; }
	}

	// The game's own calls for the ring-out countdown; also keeps its displayed value in step. -1 = failed.
	int FeedLeaf(UWidgetBlueprintLibrary* Lib, UWorld* World, APlayerController* Pc, int Seconds)
	{
		__try
		{
			int Done = 0;
			TArray<UUserWidget*> Timers;
			Lib->GetAllWidgetsOfClass(World, &Timers, UWBP_Sheik_RingOutTimer_C::StaticClass(), false);
			for (int I = 0; I < Timers.Count(); I++)
				if (auto* W = static_cast<UWBP_Sheik_RingOutTimer_C*>(Timers[I])) { W->OnRingOutTimeUpdated_cb(Seconds); Done++; }
			TArray<UUserWidget*> Ann;
			Lib->GetAllWidgetsOfClass(World, &Ann, UWBP_Sheik_GameFlowAnnouncements_C::StaticClass(), false);
			for (int I = 0; I < Ann.Count(); I++)
				if (auto* W = static_cast<UWBP_Sheik_GameFlowAnnouncements_C*>(Ann[I])) { W->OnRingOutTimeChanged_cb(Seconds); Done++; }
			UIGGameInfo* Gi = reinterpret_cast<AIGPlayerController*>(Pc)->IGGameInfo;
			if (Gi && Gi->IsA(USheikGameInfo::StaticClass()))
				reinterpret_cast<USheikGameInfo*>(Gi)->RingOutTimeUIDisplayed = Seconds;
			return Done;
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
	}
}

namespace RingOutHud
{
	void Arm()
	{
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (g_RingOut.Armed && (!World || g_RingOut.World == World)) return;   // already watching this match
		g_RingOut = RingOutWatch{};
		g_RingOut.Armed = true;
		g_RingOut.World = World;
		RVLog::Line("RINGOUT", "watching the ring-out countdown after a takeover");
	}

	void Tick(ABP_InGameHUD_C* Hud)
	{
		RingOutWatch& W = g_RingOut;
		if (!W.Armed || !Hud) return;
		const Clock::time_point Now = Clock::now();
		if (Now < W.NextLook) return;
		W.NextLook = Now + std::chrono::milliseconds(kRingOutLookEveryMs);
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (!World) return;
		if (!W.World) W.World = World;
		if (World != W.World) { W.Armed = false; return; }   // another map / match: done
		APlayerController* Pc = reinterpret_cast<AHUD*>(Hud)->PlayerOwner;
		if (!Pc) return;
		APawn* Pawn = Pc->AcknowledgedPawn;
		if (!Pawn) return;
		const RingOutRead R = ReadLeaf(World, Pc, Pawn);
		if (!R.Ok) return;   // not a fighter (spectating, between bodies): look again later
		if (Pawn != W.Pawn)
		{
			// The takeover body (or the next one): start over, and remember the game's idle value.
			W.Pawn = Pawn;
			W.Driving = false;
			W.Shown = 0x7fffffff;
			W.Idle = R.HaveGame && !R.Running ? R.GameShown : 0;
			W.GameLast = R.GameShown;
			W.GameSince = Now;
		}
		if (!W.Driving)
		{
			if (!R.Running) { W.GameLast = R.GameShown; W.GameSince = Now; return; }
			if (R.HaveGame && R.GameShown != W.GameLast) { W.GameLast = R.GameShown; W.GameSince = Now; }
			// The game shows it itself (its value tracks ours): leave it alone.
			const bool Followed = R.HaveGame && R.GameShown != W.Idle && std::abs(R.GameShown - R.Seconds) <= 1;
			if (Followed) { W.GameSince = Now; return; }
			if (Now - W.GameSince < std::chrono::milliseconds(kRingOutGameStaleMs)) return;
			W.Driving = true;
			if (W.Logs++ < 4)
				RVLog::Line("RINGOUT", "the game isn't showing the ring-out countdown for our new character - showing it (" +
					std::to_string(R.Seconds) + " s left)");
		}
		const int Want = R.Running ? R.Seconds : W.Idle;
		if (Want == W.Shown) return;
		static UWidgetBlueprintLibrary* Lib = nullptr;
		if (!Lib) Lib = UObject::FindObject<UWidgetBlueprintLibrary>();
		if (!Lib) return;
		const int Done = FeedLeaf(Lib, World, Pc, Want);
		if (Done < 0) { W.Armed = false; RVLog::Line("RINGOUT", "ring-out countdown update failed - stopped"); return; }
		W.Shown = Want;
	}
}
