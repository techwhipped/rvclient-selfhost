// StatsOverlay.cpp - performance and display settings in the game's Settings >
// Game tab, and the in-game HUD readout they control.
//
// The rows are ordinary WBP_Sheik_MultiToggle widgets added to the Game tab's
// WBP_Sheik_ScrollableVerticalList when the tab is constructed or activated.
// The value is polled (the rows are Blueprint widgets and their OnOptionChanged
// event is not bound here), then stored in RVVoiceConfig.txt through ClientConfig.
//
// The readout is drawn after BP_InGameHUD_C::ReceiveDrawHUD, using the HUD's own
// Canvas via AHUD::DrawText. The module runs from the existing ProcessEvent
// hook's post-call path; its own hooks are on sendto / WSASendTo (and send), which
// learn the game's server address for the ping probe.
//
// Motion blur is applied through the game's own console command. The
// engine's packet-loss counters live in a C++ struct that the SDK class dump does
// not expose, so the network row shows ping and a latency health word instead.
// Ping is measured by this DLL first: an ICMP echo to the server the client is
// sending to, then the launcher's UDP handshake ping when ICMP gets no answer.
// The engine's own figure is the fallback, shown with a tilde. It is
// APlayerState::Ping, which is NOT milliseconds - it is UE4's compressed byte, the
// round trip divided by four and capped at 1020 ms - so it is read the way the
// engine's own GetPingInMilliseconds reads it on a client, times four. Printing it
// raw is what showed a 160 ms connection as 40.
#include "pch.h"
#include "StatsOverlay.h"
#include "CommunityTab.h"
#include "ClientConfig.h"
#include "Bridge.h"
#include "Logger.h"
#include "ServerProbe.h"
#include "Weather.h"
#include "RingHud.h"
#include "HolidayProps.h"
#include "NightLights.h"
#include "MinHook.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <ipexport.h>
#include <icmpapi.h>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")

#include "SDK/WBP_Sheik_Settings_Game_Classes.h"
#include "SDK/WBP_Sheik_MultiToggle_Classes.h"
#include "SDK/WBP_Sheik_ScrollableVerticalList_Classes.h"
#include "SDK/WBP_Sheik_Settings_DescriptionPanel_Classes.h"
#include "SDK/WBP_Sheik_ScreenSettings_Classes.h"
#include "SDK/BP_InGameHUD_Classes.h"
#include "SDK/Engine_Classes.h"
#include "SDK/Engine_Params.h"
#include "SDK/UMG_Classes.h"
#include "SDK/IGUserInterface_Classes.h"
#include "SDK/Sheik_Classes.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace CG;

namespace
{
	// ---------------------------------------------------------------- text helpers
	UKismetTextLibrary* TextLib()
	{
		static UKismetTextLibrary* Lib = nullptr;
		if (!Lib)
			Lib = UObject::FindObject<UKismetTextLibrary>();
		return Lib;
	}

	UWidgetBlueprintLibrary* WidgetLib()
	{
		static UWidgetBlueprintLibrary* Lib = nullptr;
		if (!Lib)
			Lib = UObject::FindObject<UWidgetBlueprintLibrary>();
		return Lib;
	}

	FText MakeText(const wchar_t* Text)
	{
		UKismetTextLibrary* Lib = TextLib();
		if (!Lib || !Text)
			return FText();
		// Conv_StringToText copies the string into the FText, so the source
		// only has to live for this call. The old deque kept every label ever
		// built and grew on each settings visit.
		FString Source(Text);
		return Lib->Conv_StringToText(Source);
	}

	struct ScopedFlag
	{
		bool& Flag;
		explicit ScopedFlag(bool& InFlag) : Flag(InFlag) { Flag = true; }
		~ScopedFlag() { Flag = false; }
	};

	// ---------------------------------------------------------------- state
	bool g_InHandler = false;

	TWeakObjectPtr<UWBP_Sheik_Settings_Game_C> g_GameTab;
	TWeakObjectPtr<UWBP_Sheik_MultiToggle_C> g_FpsRow;
	TWeakObjectPtr<UWBP_Sheik_MultiToggle_C> g_NetRow;
	TWeakObjectPtr<UWBP_Sheik_MultiToggle_C> g_MotionRow;
	TWeakObjectPtr<UWBP_Sheik_MultiToggle_C> g_MaxPingRow;
	TWeakObjectPtr<UWBP_Sheik_MultiToggle_C> g_JoinInProgressRow;
	TWeakObjectPtr<UWBP_Sheik_MultiToggle_C> g_FovRow;
	// The custom-match rows exist twice: in Settings > Game, and on the game's own Create
	// Restricted Match screen under Match Mode. Both show ClientConfig's one copy.
	struct CmRows
	{
		TWeakObjectPtr<UWBP_Sheik_MultiToggle_C> Players, Bots, Full;
		int32_t LastP = -1, LastB = -1, LastF = -1;
		long VersionShown = -1;
	};
	CmRows g_CmSet;      // Settings > Game
	CmRows g_CmCreate;   // the Create Restricted Match screen
	// The Create screen's Region row: its options follow the launcher's list (CUSTOMREGIONS), the keys
	// in the same order as the options.
	TWeakObjectPtr<UWBP_Sheik_MultiToggle_C> g_CmRegion;
	std::vector<std::string> g_CmRegionKeys;
	int32_t g_CmRegionLast = -1;
	long g_CmRegionShown = -1;
	// On that screen: our column's heading and the game's own Create Match button label, so both can
	// say "Reserve Slot" while every custom server is busy (its Create then puts the player in line).
	TWeakObjectPtr<UTextBlock> g_CmHeading;
	TWeakObjectPtr<UTextBlock> g_CreateButtonText;
	long g_BusyShown = -1;
	bool g_RowsAttached = false;

	// Custom matches this player creates (Social > Create): the same choices as the launcher's
	// Create tab, saved on the backend through the launcher. Players + bots fill at most 40.
	const int kCmPlayers[] = { 2, 4, 6, 8, 10, 12, 16, 20, 24, 30, 36, 40 };
	const int kCmPlayersCount = static_cast<int>(sizeof(kCmPlayers) / sizeof(kCmPlayers[0]));
	const int kCmBots[] = { 0, 1, 2, 3, 4, 6, 8, 10, 12, 16, 20, 24, 30, 38 };
	const int kCmBotsCount = static_cast<int>(sizeof(kCmBots) / sizeof(kCmBots[0]));
	// The option index for a value: the largest option not above it (the first one if none is).
	int CmIndexAtMost(const int* Values, int Count, int Value)
	{
		int Best = 0;
		for (int I = 0; I < Count; ++I)
			if (Values[I] <= Value) Best = I;
		return Best;
	}
	int32_t g_LastFpsIndex = -1;
	int32_t g_LastNetIndex = -1;
	int32_t g_LastMotionIndex = -1;
	int32_t g_LastMaxPingIndex = -1;
	int32_t g_LastJoinInProgressIndex = -1;
	int32_t g_LastFovIndex = -1;

	// Field of view choices: one range for everybody (ClientConfig::kFovMin..kFovMax).
	const int kFovValues[] = { 80, 85, 90, 95, 100 };
	const int kFovCount = static_cast<int>(sizeof(kFovValues) / sizeof(kFovValues[0]));

	UFunction* g_GameConstruct = nullptr;
	UFunction* g_GameActivated = nullptr;
	UFunction* g_HudDraw = nullptr;
	ULONGLONG g_NextConstruct = 0;
	ULONGLONG g_NextActivated = 0;
	ULONGLONG g_NextHudDraw = 0;
	ULONGLONG g_WaitConstruct = 1000;
	ULONGLONG g_WaitActivated = 1000;
	ULONGLONG g_WaitHudDraw = 1000;
	ULONGLONG g_LastPoll = 0;

	int g_Fps = -1;
	int g_FrameCount = 0;
	std::chrono::steady_clock::time_point g_FpsStart{};

	// ---------------------------------------------------------------- console and display settings
	void ConsoleCommand(const wchar_t* Command)
	{
		static UFunction* Fn = nullptr;
		if (!Fn)
			Fn = UObject::FindObject<UFunction>(
				"Function Engine.KismetSystemLibrary.ExecuteConsoleCommand");
		// Cache the library like TextLib does. ApplyMotionBlur calls this twice,
		// so the old uncached lookup walked the object table on both calls.
		static UKismetSystemLibrary* KSL = nullptr;
		if (!KSL)
			KSL = UObject::FindObject<UKismetSystemLibrary>();
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (!Fn || !KSL || !World || !Command)
			return;
		struct
		{
			UObject* WorldContextObject;
			FString Command;
			APlayerController* SpecificPlayer;
		} Params;
		Params.WorldContextObject = World;
		Params.Command = FString(Command);
		Params.SpecificPlayer = nullptr;
		KSL->ProcessEvent(Fn, &Params);
	}

	void ApplyMotionBlur(bool On)
	{
		ConsoleCommand(On ? L"r.MotionBlurQuality 3" : L"r.MotionBlurQuality 0");
		ConsoleCommand(On ? L"r.DefaultFeature.MotionBlur 1" : L"r.DefaultFeature.MotionBlur 0");
		RVLog::Line("STATS", std::string("apply motion_blur=") + (On ? "1" : "0"));
	}

	APlayerController* LocalController()
	{
		static UGameplayStatics* GS = nullptr;
		if (!GS)
			GS = UObject::FindObject<UGameplayStatics>();
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		return (GS && World) ? GS->GetPlayerController(World, 0) : nullptr;
	}

	// APlayerCameraManager::LockedFOV - the value the "fov" command and PlayerController.FOV set
	// (0 = not locked: the game's own camera FOV applies). The SDK dump does not name it; in
	// UE 4.27 it follows DefaultFOV (0x238) at 0x23C.
	constexpr size_t kLockedFovOffset = 0x23C;
	float LockedFov(APlayerCameraManager* Cam)
	{
		return Cam ? *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(Cam) + kLockedFovOffset) : 0.f;
	}

	// The default (90) UNLOCKS the camera - the game exactly as shipped, its own camera effects
	// included. Any other choice locks it there, which is what the fov command does.
	void ApplyFov(int Degrees)
	{
		Degrees = ClientConfig::ClampFov(Degrees);
		const int Lock = Degrees == ClientConfig::kFovDefault ? 0 : Degrees;
		if (APlayerController* PC = LocalController())
			PC->FOV(static_cast<float>(Lock));
		wchar_t Command[32];
		swprintf_s(Command, _countof(Command), L"fov %d", Lock);
		ConsoleCommand(Command);
		RVLog::Line("STATS", "apply fov=" + std::to_string(Degrees) + (Lock ? "" : " (unlocked: game default)"));
	}

	// Keeps the camera inside the range everybody has: a camera locked wider than kFovMax (the
	// console, another mod, an edited file) is put back to the player's own choice. Every 3 s in
	// a match. Narrower is never an advantage, so only the top of the range is held.
	void EnforceFovCap()
	{
		static ULONGLONG Next = 0;
		const ULONGLONG Now = GetTickCount64();
		if (Now < Next)
			return;
		Next = Now + 3000;
		APlayerController* PC = LocalController();
		APlayerCameraManager* Cam = PC ? PC->PlayerCameraManager : nullptr;
		const float Locked = LockedFov(Cam);
		if (Locked > ClientConfig::kFovMax + 0.5f)
		{
			RVLog::Line("FOVGUARD", "camera locked at " + std::to_string((int)Locked) + " - above the " +
				std::to_string(ClientConfig::kFovMax) + " cap, set back to " + std::to_string(ClientConfig::GetFov()));
			ApplyFov(ClientConfig::GetFov());
		}
	}

	void ApplySavedGameplaySettings(ABP_InGameHUD_C* Hud)
	{
		static UObject* LastHud = nullptr;
		static ULONGLONG ApplyAt = 0;
		if (LastHud != Hud)
		{
			LastHud = Hud;
			// The match camera may replace the frontend camera shortly after the
			// first HUD draw, so apply once more after it settles.
			ApplyAt = GetTickCount64() + 1500;
		}
		if (ApplyAt && GetTickCount64() >= ApplyAt)
		{
			ApplyAt = 0;
			ApplyMotionBlur(ClientConfig::GetMotionBlur());
			ApplyFov(ClientConfig::GetFov());
		}
		EnforceFovCap();
	}

	// ---------------------------------------------------------------- settings rows
	UWBP_Sheik_MultiToggle_C* MakeToggleRow(const wchar_t* Label, const wchar_t* Description,
		const std::vector<FText>& Options, int Selected)
	{
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		UGameplayStatics* GS = UObject::FindObject<UGameplayStatics>();
		APlayerController* PC = (GS && World) ? GS->GetPlayerController(World, 0) : nullptr;
		UWidgetBlueprintLibrary* Lib = WidgetLib();
		UClass* Class = UWBP_Sheik_MultiToggle_C::StaticClass();
		if (!World || !PC || !Lib || !Class)
		{
			RVLog::Line("STATS", "row create failed: world/player/lib/class missing");
			return nullptr;
		}
		UUserWidget* Created = Lib->Create(World, Class, PC);
		if (!Created)
		{
			RVLog::Line("STATS", "row create failed: Create returned null");
			return nullptr;
		}
		UWBP_Sheik_MultiToggle_C* Row = static_cast<UWBP_Sheik_MultiToggle_C*>(Created);
		Row->SetDisabled(false);
		if (Row->ArrowLeftButton)
		{
			Row->ArrowLeftButton->SetIsEnabled(true);
			Row->ArrowLeftButton->SetRenderOpacity(1.0f);
		}
		if (Row->ArrowRightButton)
		{
			Row->ArrowRightButton->SetIsEnabled(true);
			Row->ArrowRightButton->SetRenderOpacity(1.0f);
		}
		Row->UpdateArrowsDisabled();
		Row->SetCanBeNavigatedTo(true);
		Row->SetCanBeNavigatedFrom(true);
		Row->Name = MakeText(Label);
		Row->Description = MakeText(Description);
		Row->Label = MakeText(Label);
		Row->RemoveAllOptions(true);
		for (const FText& Option : Options)
			Row->AddOption(Option, false);
		if (Selected < 0 || Selected >= static_cast<int>(Options.size()))
			Selected = 0;
		Row->SetCurrentOptionByIndex(Selected, false);
		Row->ForceCurrentOptionUpdate(false);
		// The WBP binds LabelTextBlock to Label; set the field above and the text
		// block here so both the binding and a direct read agree.
		if (Row->LabelTextBlock)
			Row->LabelTextBlock->SetText(MakeText(Label));
		Row->SetVisibility(ESlateVisibility::Visible);
		return Row;
	}

	UWBP_Sheik_MultiToggle_C* MakeOnOffRow(const wchar_t* Label, const wchar_t* Description, bool On)
	{
		std::vector<FText> Options;
		Options.push_back(MakeText(L"Off"));
		Options.push_back(MakeText(L"On"));
		return MakeToggleRow(Label, Description, Options, On ? 1 : 0);
	}

	// The list makes the rows visible. The settings screen's input group is what
	// makes them focusable with the pad and keyboard, so add every row to the
	// same group as the Game tab's native rows.
	bool IsLiveObject(UObject* Object)
	{
		if (!Object || Object->InternalIndex < 0)
			return false;
		auto* Item = UObject::GetGlobalObjects().GetItemByIndex(Object->InternalIndex);
		return Item && Item->Object == Object && !Item->IsUnreachable() && !Item->IsPendingKill();
	}

	UWBP_Sheik_ScreenSettings_C* FindLiveSettingsScreen()
	{
		UClass* Wanted = UWBP_Sheik_ScreenSettings_C::StaticClass();
		if (!Wanted)
			return nullptr;
		UWBP_Sheik_ScreenSettings_C* Fallback = nullptr;
		auto& Objects = UObject::GetGlobalObjects();
		for (int32_t I = 0; I < Objects.Count(); ++I)
		{
			UObject* Object = Objects.GetByIndex(I);
			if (!Object || Object->Class != Wanted || !IsLiveObject(Object))
				continue;
			const std::string Name = Object->GetName();
			if (Name.rfind("Default__", 0) == 0)
				continue;
			UWBP_Sheik_ScreenSettings_C* Screen = static_cast<UWBP_Sheik_ScreenSettings_C*>(Object);
			if (Screen->TabWidgets.Count() > 0)
				return Screen;
			if (!Fallback)
				Fallback = Screen;
		}
		return Fallback;
	}

	void RegisterRowsInInputGroup(UWBP_Sheik_Settings_Game_C* Tab)
	{
		static bool s_LoggedMissingScreen = false;
		static int32_t s_LoggedTabCount = -1;
		UWBP_Sheik_ScreenSettings_C* Screen = FindLiveSettingsScreen();
		if (!Screen)
		{
			if (!s_LoggedMissingScreen)
			{
				s_LoggedMissingScreen = true;
				RVLog::Line("STATS", "settings screen not found; rows are visible but not in an input group");
			}
			return;
		}

		// FString::ToString walks the character data with wcslen. A game string
		// with no data is not empty, it is invalid, and converting it would
		// read through a null pointer.
		auto TextOf = [](const FString& Value) -> std::string
		{
			return Value.IsValid() ? Value.ToString() : std::string();
		};

		FString GroupName;
		int32_t TabIndex = -1;
		for (int32_t I = 0; I < Screen->TabWidgets.Count(); ++I)
		{
			if (static_cast<UObject*>(Screen->TabWidgets[I]) == static_cast<UObject*>(Tab))
			{
				TabIndex = I;
				break;
			}
		}
		if (TabIndex >= 0 && TabIndex < Screen->InputGroupNames.Count() &&
			Screen->InputGroupNames[TabIndex].IsValid())
			GroupName = FString(Screen->InputGroupNames[TabIndex].wc_str());
		if (GroupName.Count() == 0 && TabIndex >= 0 &&
			Screen->CurrentFocusedInputGroup.IsValid())
			GroupName = FString(Screen->CurrentFocusedInputGroup.wc_str());
		if (GroupName.Count() == 0)
		{
			RVLog::Line("STATS", "Game tab input group not resolved yet (tab index " +
				std::to_string(TabIndex) + ")");
			return;
		}

		if (Screen->TabWidgets.Count() != s_LoggedTabCount)
		{
			s_LoggedTabCount = Screen->TabWidgets.Count();
			for (int32_t I = 0; I < Screen->TabWidgets.Count() && I < Screen->InputGroupNames.Count(); ++I)
				RVLog::Line("STATS", "settings tab " + std::to_string(I) + " " +
					(Screen->TabWidgets[I] ? Screen->TabWidgets[I]->GetName() : std::string("?")) +
					" group=" + TextOf(Screen->InputGroupNames[I]));
			RVLog::Line("STATS", "Game tab index=" + std::to_string(TabIndex) +
				" input group=" + TextOf(GroupName));
		}

		auto AddOne = [&](UWBP_Sheik_MultiToggle_C* Row)
		{
			if (!Row)
				return;
			TArray<UIGUI_WidgetBase*> Current = Screen->GetWidgetsInInputGroup(GroupName);
			for (int32_t I = 0; I < Current.Count(); ++I)
				if (Current[I] == static_cast<UIGUI_WidgetBase*>(Row))
					return;
			Screen->AddWidgetToInputGroup(static_cast<UIGUI_WidgetBase*>(Row), GroupName);
			RVLog::Line("STATS", "added row to input group " + TextOf(GroupName));
		};
		AddOne(g_FpsRow.Get());
		AddOne(g_NetRow.Get());
		AddOne(g_MotionRow.Get());
		AddOne(g_FovRow.Get());
		AddOne(g_MaxPingRow.Get());
		AddOne(g_JoinInProgressRow.Get());
		AddOne(g_CmSet.Players.Get());
		AddOne(g_CmSet.Bots.Get());
		AddOne(g_CmSet.Full.Get());

		// Connect the added rows to the native navigation chain. The settings
		// screen's wrap override still points the first row at the old last
		// row, so Up at the top skipped the rows added here.
		TArray<UIGUI_WidgetBase*> Widgets = Screen->GetWidgetsInInputGroup(GroupName);
		int32_t FirstAdded = -1;
		int32_t LastAdded = -1;
		for (int32_t I = 0; I < Widgets.Count(); ++I)
		{
			UIGUI_WidgetBase* W = Widgets[I];
			if (W == g_FpsRow.Get() || W == g_NetRow.Get() ||
				W == g_MotionRow.Get() || W == g_FovRow.Get() || W == g_MaxPingRow.Get() ||
				W == g_JoinInProgressRow.Get() ||
				W == g_CmSet.Players.Get() || W == g_CmSet.Bots.Get() || W == g_CmSet.Full.Get())
			{
				if (FirstAdded < 0)
					FirstAdded = I;
				LastAdded = I;
			}
		}
		if (FirstAdded > 0 && LastAdded >= FirstAdded)
		{
			UIGUI_WidgetBase* First = Widgets[0];
			UIGUI_WidgetBase* Before = Widgets[FirstAdded - 1];
			UIGUI_WidgetBase* AddedFirst = Widgets[FirstAdded];
			UIGUI_WidgetBase* AddedLast = Widgets[LastAdded];
			if (First)
				First->SetNavigationOverrideWidget(ENavigationDirection::Up, AddedLast);
			if (Before)
				Before->SetNavigationOverrideWidget(ENavigationDirection::Down, AddedFirst);
			if (AddedFirst)
				AddedFirst->SetNavigationOverrideWidget(ENavigationDirection::Up, Before);
			if (AddedLast)
				AddedLast->SetNavigationOverrideWidget(ENavigationDirection::Down, First);
			for (int32_t I = FirstAdded; I <= LastAdded; ++I)
			{
				if (I > FirstAdded)
					Widgets[I]->SetNavigationOverrideWidget(ENavigationDirection::Up, Widgets[I - 1]);
				if (I < LastAdded)
					Widgets[I]->SetNavigationOverrideWidget(ENavigationDirection::Down, Widgets[I + 1]);
			}
			static bool s_LoggedWired = false;
			if (!s_LoggedWired)
			{
				s_LoggedWired = true;
				RVLog::Line("STATS", "navigation wired: firstAdded=" +
					std::to_string(FirstAdded) + " lastAdded=" + std::to_string(LastAdded) +
					" groupCount=" + std::to_string(Widgets.Count()));
			}
		}
	}

	// The three custom-match rows of one set, made from ClientConfig's current values. Prefix:
	// "Custom Match: " in Settings > Game, nothing on the Create screen (it is the custom match).
	void MakeCustomMatchRows(CmRows& R, const wchar_t* Prefix)
	{
		const ClientConfig::CustomMatchSettings Cm = ClientConfig::GetCustomMatch();
		const std::wstring P = Prefix ? Prefix : L"";
		if (!R.Players.IsValid())
		{
			std::vector<FText> Options;
			for (int I = 0; I < kCmPlayersCount; ++I)
				Options.push_back(MakeText(std::to_wstring(kCmPlayers[I]).c_str()));
			UWBP_Sheik_MultiToggle_C* Row = MakeToggleRow(
				(P + L"Max Players").c_str(),
				L"How many people can join the custom matches you create (Social > Create, or the launcher). Players and bots fill at most 40 places.",
				Options, CmIndexAtMost(kCmPlayers, kCmPlayersCount, Cm.MaxPlayers));
			R.Players.Set(Row);
			R.LastP = Row ? Row->CurrentOptionIndex : -1;
		}
		if (!R.Bots.IsValid())
		{
			std::vector<FText> Options;
			for (int I = 0; I < kCmBotsCount; ++I)
				Options.push_back(MakeText(kCmBots[I] == 0 ? L"None" : std::to_wstring(kCmBots[I]).c_str()));
			UWBP_Sheik_MultiToggle_C* Row = MakeToggleRow(
				(P + L"Bots").c_str(),
				L"Bots in the custom matches you create. In Duos, Trios and Squads they play in teams. More bots lower Max Players so the two stay within 40.",
				Options, CmIndexAtMost(kCmBots, kCmBotsCount, Cm.Bots));
			R.Bots.Set(Row);
			R.LastB = Row ? Row->CurrentOptionIndex : -1;
		}
		if (!R.Full.IsValid())
		{
			UWBP_Sheik_MultiToggle_C* Row = MakeOnOffRow(
				(P + L"Launch When Full").c_str(),
				L"Your custom matches start straight away once every place is taken, instead of waiting for the join timer.",
				Cm.LaunchWhenFull);
			R.Full.Set(Row);
			R.LastF = Row ? Row->CurrentOptionIndex : -1;
		}
		R.VersionShown = ClientConfig::CustomMatchVersion();
	}

	void EnsureRows(UWBP_Sheik_Settings_Game_C* Tab)
	{
		if (!Tab || g_InHandler)
			return;
		ScopedFlag Guard(g_InHandler);

		// The settings file keys are written once, the first time the Game
		// tab is built, so the file names every option this module adds.
		static bool s_Seeded = false;
		if (!s_Seeded)
		{
			s_Seeded = true;
			ClientConfig::SeedDefaults();
		}

		if (g_GameTab.Get() != Tab)
		{
			g_GameTab.Set(Tab);
			g_FpsRow.Set(nullptr);
			g_NetRow.Set(nullptr);
			g_MotionRow.Set(nullptr);
			g_FovRow.Set(nullptr);
			g_MaxPingRow.Set(nullptr);
			g_JoinInProgressRow.Set(nullptr);
			g_CmSet.Players.Set(nullptr);
			g_CmSet.Bots.Set(nullptr);
			g_CmSet.Full.Set(nullptr);
			g_RowsAttached = false;
			g_CmSet.LastP = -1;
			g_CmSet.LastB = -1;
			g_CmSet.LastF = -1;
			g_LastFpsIndex = -1;
			g_LastNetIndex = -1;
			g_LastMotionIndex = -1;
			g_LastFovIndex = -1;
			g_LastMaxPingIndex = -1;
			g_LastJoinInProgressIndex = -1;
		}

		UWBP_Sheik_ScrollableVerticalList_C* List = Tab->WBP_Sheik_ScrollableVerticalList;
		if (!List)
		{
			RVLog::Line("STATS", "Game tab has no scrollable list yet");
			return;
		}

		if (!g_FpsRow.IsValid())
		{
			UWBP_Sheik_MultiToggle_C* Row = MakeOnOffRow(
				L"Show FPS", L"Show the frame rate in the corner of the screen.",
				ClientConfig::GetShowFps());
			g_FpsRow.Set(Row);
			g_LastFpsIndex = Row ? Row->CurrentOptionIndex : -1;
		}
		if (!g_NetRow.IsValid())
		{
			UWBP_Sheik_MultiToggle_C* Row = MakeOnOffRow(
				L"Show Network Stats", L"Show ping and a latency health word in the corner of the screen.",
				ClientConfig::GetShowNetworkStats());
			g_NetRow.Set(Row);
			g_LastNetIndex = Row ? Row->CurrentOptionIndex : -1;
		}
		if (!g_MotionRow.IsValid())
		{
			UWBP_Sheik_MultiToggle_C* Row = MakeOnOffRow(
				L"Motion Blur", L"Turns the game's motion blur on or off.",
				ClientConfig::GetMotionBlur());
			g_MotionRow.Set(Row);
			g_LastMotionIndex = Row ? Row->CurrentOptionIndex : -1;
		}
		if (!g_FovRow.IsValid())
		{
			const int Current = ClientConfig::GetFov();
			int Selected = 2;   // 90, the game's default
			std::vector<FText> Options;
			for (int I = 0; I < kFovCount; ++I)
			{
				wchar_t Label[32];
				swprintf_s(Label, _countof(Label), kFovValues[I] == ClientConfig::kFovDefault ? L"%d (default)" : L"%d", kFovValues[I]);
				Options.push_back(MakeText(Label));
				if (kFovValues[I] == Current)
					Selected = I;
			}
			UWBP_Sheik_MultiToggle_C* Row = MakeToggleRow(
				L"Field of View",
				L"How much of the scene the camera shows. 80 to 100 for everyone - the same range for every player, so nobody sees more than anyone else can.",
				Options, Selected);
			g_FovRow.Set(Row);
			g_LastFovIndex = Row ? Row->CurrentOptionIndex : -1;
		}
		if (!g_MaxPingRow.IsValid())
		{
			static const wchar_t* const Labels[] = { L"Auto (160 ms)", L"80 ms", L"100 ms",
				L"120 ms", L"140 ms", L"200 ms", L"250 ms", L"300 ms" };
			static const int Values[] = { 0, 80, 100, 120, 140, 200, 250, 300 };
			const int Count = (int)(sizeof(Values) / sizeof(Values[0]));
			const int Current = CommunityTab::GetMaxPingMs();
			int Selected = 0;
			for (int I = 0; I < Count; ++I)
				if (Values[I] == Current)
				{
					Selected = I;
					break;
				}
			std::vector<FText> Options;
			for (const wchar_t* Label : Labels)
				Options.push_back(MakeText(Label));
			UWBP_Sheik_MultiToggle_C* Row = MakeToggleRow(
				L"Max Ping",
				L"Matchmaking fills the lobby with the most players within this ping. Auto uses the backend default (160 ms).",
				Options, Selected);
			g_MaxPingRow.Set(Row);
			g_LastMaxPingIndex = Row ? Row->CurrentOptionIndex : -1;
		}
		if (!g_JoinInProgressRow.IsValid())
		{
			UWBP_Sheik_MultiToggle_C* Row = MakeOnOffRow(
				L"Join Matches In Progress",
				L"On: matchmaking may put you straight into a game that has already started, in the place of a bot. Off: you only ever start on the barge, which can mean a longer wait for a game.",
				CommunityTab::GetJoinInProgress());
			g_JoinInProgressRow.Set(Row);
			g_LastJoinInProgressIndex = Row ? Row->CurrentOptionIndex : -1;
		}
		// The custom-match rows are not in Settings > Game (owner, 2026-10-27): they live on the game's own
		// Create Restricted Match screen (AttachCreateScreenRows) and the launcher's Create tab.

		if (!g_RowsAttached)
		{
			int32_t Before = -1;
			int32_t After = -1;
			List->GetListCount(&Before);
			if (auto* Row = g_FpsRow.Get())
				List->AddListItem(static_cast<UIGUI_WidgetBase*>(Row));
			if (auto* Row = g_NetRow.Get())
				List->AddListItem(static_cast<UIGUI_WidgetBase*>(Row));
			if (auto* Row = g_MotionRow.Get())
				List->AddListItem(static_cast<UIGUI_WidgetBase*>(Row));
			if (auto* Row = g_FovRow.Get())
				List->AddListItem(static_cast<UIGUI_WidgetBase*>(Row));
			if (auto* Row = g_MaxPingRow.Get())
				List->AddListItem(static_cast<UIGUI_WidgetBase*>(Row));
			if (auto* Row = g_CmSet.Players.Get())
				List->AddListItem(static_cast<UIGUI_WidgetBase*>(Row));
			if (auto* Row = g_CmSet.Bots.Get())
				List->AddListItem(static_cast<UIGUI_WidgetBase*>(Row));
			if (auto* Row = g_CmSet.Full.Get())
				List->AddListItem(static_cast<UIGUI_WidgetBase*>(Row));
			List->GetListCount(&After);

			// If the list cannot report its count, trust AddListItem. If it reports a
			// count that did not grow, the rows did not attach and we add them directly
			// to the vertical box so at least they are visible.
			bool Ok = (After > Before) || (Before < 0 || After < 0);
			if (!Ok && List->ContentVerticalBox)
			{
				if (auto* Row = g_FpsRow.Get())
					List->ContentVerticalBox->AddChildToVerticalBox(Row);
				if (auto* Row = g_NetRow.Get())
					List->ContentVerticalBox->AddChildToVerticalBox(Row);
				if (auto* Row = g_MotionRow.Get())
					List->ContentVerticalBox->AddChildToVerticalBox(Row);
				if (auto* Row = g_FovRow.Get())
					List->ContentVerticalBox->AddChildToVerticalBox(Row);
				if (auto* Row = g_MaxPingRow.Get())
					List->ContentVerticalBox->AddChildToVerticalBox(Row);
				if (auto* Row = g_CmSet.Players.Get())
					List->ContentVerticalBox->AddChildToVerticalBox(Row);
				if (auto* Row = g_CmSet.Bots.Get())
					List->ContentVerticalBox->AddChildToVerticalBox(Row);
				if (auto* Row = g_CmSet.Full.Get())
					List->ContentVerticalBox->AddChildToVerticalBox(Row);
				Ok = true;
				RVLog::Line("STATS", "AddListItem did not grow the list; rows added directly to ContentVerticalBox");
			}
			g_RowsAttached = Ok;
			RVLog::Line("STATS", "settings rows: before=" + std::to_string(Before) +
				" after=" + std::to_string(After) + " attached=" + (Ok ? "1" : "0"));

			if (Ok)
			{
				if (Tab->Description)
					Tab->BindAllOnWidgetFocused(Tab->Description);
				else if (Tab->DescriptionPanel)
					Tab->BindAllOnWidgetFocused(Tab->DescriptionPanel);
			}
		}

		RegisterRowsInInputGroup(Tab);
	}

	// Show these custom-match settings on the three rows without treating it as the player's change.
	void ShowCustomMatchRows(CmRows& R, const ClientConfig::CustomMatchSettings& S)
	{
		if (auto* Row = R.Players.Get())
		{
			const int32_t I = CmIndexAtMost(kCmPlayers, kCmPlayersCount, S.MaxPlayers);
			if (Row->CurrentOptionIndex != I) Row->SetCurrentOptionByIndex(I, false);
			R.LastP = I;
		}
		if (auto* Row = R.Bots.Get())
		{
			const int32_t I = CmIndexAtMost(kCmBots, kCmBotsCount, S.Bots);
			if (Row->CurrentOptionIndex != I) Row->SetCurrentOptionByIndex(I, false);
			R.LastB = I;
		}
		if (auto* Row = R.Full.Get())
		{
			const int32_t I = S.LaunchWhenFull ? 1 : 0;
			if (Row->CurrentOptionIndex != I) Row->SetCurrentOptionByIndex(I, false);
			R.LastF = I;
		}
	}

	// The Region row's options from ClientConfig's list, the picked one selected (not the player's change).
	void FillRegionRow(UWBP_Sheik_MultiToggle_C* Row)
	{
		const std::vector<ClientConfig::CustomRegion> Regions = ClientConfig::GetCustomRegions();
		const std::string Picked = ClientConfig::GetCustomRegionChoice();
		g_CmRegionKeys.clear();
		Row->RemoveAllOptions(true);
		int32_t Selected = 0;
		if (Regions.empty())
		{
			g_CmRegionKeys.push_back("auto");
			Row->AddOption(MakeText(L"Auto"), false);
		}
		for (const auto& R : Regions)
		{
			if (R.Key == Picked) Selected = static_cast<int32_t>(g_CmRegionKeys.size());
			g_CmRegionKeys.push_back(R.Key);
			Row->AddOption(MakeText(R.Label.c_str()), false);
		}
		Row->SetCurrentOptionByIndex(Selected, false);
		Row->ForceCurrentOptionUpdate(false);
		g_CmRegionLast = Selected;
		g_CmRegionShown = ClientConfig::CustomRegionsVersion();
	}

	UWBP_Sheik_MultiToggle_C* MakeRegionRow()
	{
		std::vector<FText> Options{ MakeText(L"Auto") };
		UWBP_Sheik_MultiToggle_C* Row = MakeToggleRow(L"Region",
			L"Where your custom match runs. Auto uses your Region page choice, or the nearest custom server. Only regions with a custom-match server are listed.",
			Options, 0);
		if (Row) FillRegionRow(Row);
		return Row;
	}

	// The launcher sent a new list (or the pick changed there): redraw. The player moved the row: tell the
	// launcher, which sets it on the backend for the next create.
	void PollRegionRow()
	{
		auto* Row = g_CmRegion.Get();
		if (!Row) return;
		if (ClientConfig::CustomRegionsVersion() != g_CmRegionShown)
		{
			FillRegionRow(Row);
			return;
		}
		const int32_t I = Row->CurrentOptionIndex;
		if (I < 0 || I == g_CmRegionLast || I >= static_cast<int32_t>(g_CmRegionKeys.size())) return;
		g_CmRegionLast = I;
		const std::string Key = g_CmRegionKeys[I];
		ClientConfig::SetCustomRegionChoice(Key);
		g_CmRegionShown = ClientConfig::CustomRegionsVersion();
		Bridge::Send("CUSTOMREGION|" + Key);
		RVLog::Line("STATS", "create screen: custom match region " + Key);
	}

	// The player changed a custom-match row: keep players + bots within 40 by moving the OTHER row
	// down, save, and send it to the launcher (which saves it on the backend). The launcher's Create
	// tab changing them arrives as a new CustomMatchVersion and only redraws the rows.
	void PollCustomMatchRows(CmRows& R)
	{
		auto* Players = R.Players.Get();
		auto* Bots = R.Bots.Get();
		auto* Full = R.Full.Get();
		if (!Players || !Bots || !Full)
			return;
		const long Version = ClientConfig::CustomMatchVersion();
		if (Version != R.VersionShown)
		{
			R.VersionShown = Version;
			ShowCustomMatchRows(R, ClientConfig::GetCustomMatch());
			return;
		}
		const int32_t P = Players->CurrentOptionIndex, B = Bots->CurrentOptionIndex, F = Full->CurrentOptionIndex;
		const bool PlayersMoved = P >= 0 && P < kCmPlayersCount && P != R.LastP;
		const bool BotsMoved = B >= 0 && B < kCmBotsCount && B != R.LastB;
		const bool FullMoved = F >= 0 && F != R.LastF;
		if (!PlayersMoved && !BotsMoved && !FullMoved)
			return;
		ClientConfig::CustomMatchSettings S;
		S.MaxPlayers = kCmPlayers[P >= 0 && P < kCmPlayersCount ? P : kCmPlayersCount - 1];
		S.Bots = kCmBots[B >= 0 && B < kCmBotsCount ? B : 0];
		S.LaunchWhenFull = F == 1;
		if (S.MaxPlayers + S.Bots > ClientConfig::kCustomPlaces)
		{
			if (BotsMoved)   // more bots: fewer players
				S.MaxPlayers = kCmPlayers[CmIndexAtMost(kCmPlayers, kCmPlayersCount, ClientConfig::kCustomPlaces - S.Bots)];
			else             // more players: fewer bots
				S.Bots = kCmBots[CmIndexAtMost(kCmBots, kCmBotsCount, ClientConfig::kCustomPlaces - S.MaxPlayers)];
		}
		S = ClientConfig::CapCustomMatch(S);
		ShowCustomMatchRows(R, S);
		ClientConfig::SetCustomMatch(S, false);
		R.VersionShown = ClientConfig::CustomMatchVersion();
		Bridge::Send("CUSTOMSETTINGS|" + std::to_string(S.Bots) + "|" + std::to_string(S.MaxPlayers) + "|" +
			(S.LaunchWhenFull ? "1" : "0"));
		RVLog::Line("STATS", "settings custom match: bots " + std::to_string(S.Bots) + ", max players " +
			std::to_string(S.MaxPlayers) + ", launch when full " + (S.LaunchWhenFull ? "on" : "off"));
	}

	std::wstring TextOfBlock(UTextBlock* T)
	{
		static UKismetTextLibrary* Ktl = nullptr;
		if (!Ktl) Ktl = UObject::FindObject<UKismetTextLibrary>();
		if (!T || !Ktl) return L"";
		const FText Text = T->GetText();
		if (Ktl->TextIsEmpty(Text)) return L"";
		const FString S = Ktl->Conv_TextToString(Text);
		return S.IsValid() ? std::wstring(S.wc_str()) : L"";
	}

	// The first text block under W (through panels and nested user widgets) that reads one of Labels.
	UTextBlock* FindTextBlock(UWidget* W, const wchar_t* const* Labels, int Depth = 0)
	{
		if (!W || Depth > 24) return nullptr;
		if (W->IsA(UTextBlock::StaticClass()))
		{
			const std::wstring T = TextOfBlock(static_cast<UTextBlock*>(W));
			for (const wchar_t* const* L = Labels; *L; ++L)
				if (_wcsicmp(T.c_str(), *L) == 0) return static_cast<UTextBlock*>(W);
			return nullptr;
		}
		if (W->IsA(UUserWidget::StaticClass()))
		{
			UWidgetTree* Tree = static_cast<UUserWidget*>(W)->WidgetTree;
			return Tree ? FindTextBlock(Tree->RootWidget, Labels, Depth + 1) : nullptr;
		}
		if (W->IsA(UPanelWidget::StaticClass()))
		{
			auto* P = static_cast<UPanelWidget*>(W);
			for (int32_t I = 0; I < P->Slots.Count(); ++I)
				if (UPanelSlot* S = P->Slots[I])
					if (UTextBlock* Found = FindTextBlock(S->Content, Labels, Depth + 1)) return Found;
		}
		return nullptr;
	}

	// Our heading and the game's Create Match button follow the busy state the launcher sends.
	void PaintCreateBusy(bool Force)
	{
		const long Version = ClientConfig::CustomBusyVersion();
		if (!Force && Version == g_BusyShown) return;
		UTextBlock* Heading = g_CmHeading.Get();
		UTextBlock* Button = g_CreateButtonText.Get();
		if (!Heading && !Button) return;
		g_BusyShown = Version;
		const bool Busy = ClientConfig::CustomBusy();
		const int Pos = ClientConfig::CustomQueuePosition();
		if (Heading)
		{
			std::wstring H = L"Custom Match";
			if (Pos > 0) H += L" - you're #" + std::to_wstring(Pos) + L" in line";
			else if (Busy) H += L" - every server is busy";
			Heading->SetText(MakeText(H.c_str()));
		}
		if (Button)
			Button->SetText(MakeText(Busy || Pos > 0 ? L"Reserve Slot" : L"Create Match"));
	}

	void PollRows()
	{
		if (g_InHandler)
			return;
		PaintCreateBusy(false);
		if (auto* Row = g_FpsRow.Get())
		{
			const int32_t Index = Row->CurrentOptionIndex;
			if (Index >= 0 && Index != g_LastFpsIndex)
			{
				g_LastFpsIndex = Index;
				const bool On = Index == 1;
				ClientConfig::SetShowFps(On);
				RVLog::Line("STATS", std::string("settings show_fps=") + (On ? "1" : "0"));
			}
		}
		if (auto* Row = g_NetRow.Get())
		{
			const int32_t Index = Row->CurrentOptionIndex;
			if (Index >= 0 && Index != g_LastNetIndex)
			{
				g_LastNetIndex = Index;
				const bool On = Index == 1;
				ClientConfig::SetShowNetworkStats(On);
				RVLog::Line("STATS", std::string("settings show_netstats=") + (On ? "1" : "0"));
			}
		}
		if (auto* Row = g_MotionRow.Get())
		{
			const int32_t Index = Row->CurrentOptionIndex;
			if (Index >= 0 && Index != g_LastMotionIndex)
			{
				g_LastMotionIndex = Index;
				const bool On = Index == 1;
				ClientConfig::SetMotionBlur(On);
				ApplyMotionBlur(On);
				RVLog::Line("STATS", std::string("settings motion_blur=") + (On ? "1" : "0"));
			}
		}
		if (auto* Row = g_FovRow.Get())
		{
			const int32_t Index = Row->CurrentOptionIndex;
			if (Index >= 0 && Index < kFovCount && Index != g_LastFovIndex)
			{
				g_LastFovIndex = Index;
				ClientConfig::SetFov(kFovValues[Index]);
				ApplyFov(kFovValues[Index]);
			}
		}
		if (auto* Row = g_JoinInProgressRow.Get())
		{
			const int32_t Index = Row->CurrentOptionIndex;
			if (Index >= 0 && Index != g_LastJoinInProgressIndex)
			{
				g_LastJoinInProgressIndex = Index;
				const bool On = Index != 0;   // MakeOnOffRow: 0 = Off, 1 = On
				CommunityTab::SetJoinInProgressPref(On);
				RVLog::Line("STATS", std::string("settings join_in_progress=") + (On ? "on" : "off"));
			}
		}
		if (auto* Row = g_MaxPingRow.Get())
		{
			const int32_t Index = Row->CurrentOptionIndex;
			if (Index >= 0 && Index != g_LastMaxPingIndex)
			{
				static const int Values[] = { 0, 80, 100, 120, 140, 200, 250, 300 };
				const int Count = (int)(sizeof(Values) / sizeof(Values[0]));
				g_LastMaxPingIndex = Index;
				const int Ms = Index < Count ? Values[Index] : 0;
				CommunityTab::SetMaxPingMs(Ms);
				RVLog::Line("STATS", "settings max_ping=" +
					(Ms > 0 ? std::to_string(Ms) : std::string("auto")));
			}
		}
		PollCustomMatchRows(g_CmSet);
		PollCustomMatchRows(g_CmCreate);
		PollRegionRow();
	}

	// ---------------------------------------------------------------- ping probe
	// The probe measures the path itself: the game's UDP peer is learned from the
	// packets it sends, an ICMP echo gives the round trip, and the launcher's UDP
	// handshake ping answers when ICMP is blocked. It is preferred over the engine's
	// own figure because it measures the path the game is actually using, at the
	// moment it is asked, rather than a slowly replicated report.
	struct PingPeer
	{
		uint32_t Ip = 0;
		uint16_t Port = 0;
		uint64_t Sends = 0;
	};

	constexpr int kMaxPingPeers = 16;
	PingPeer g_PingPeers[kMaxPingPeers];
	int g_PingPeerCount = 0;
	std::mutex g_PingPeerMutex;
	std::atomic<bool> g_PingProbeStarted{ false };
	std::atomic<int> g_PingProbeMs{ -1 };
	std::atomic<int> g_PingProbeLogs{ 0 };

	using SendFn = int (WSAAPI*)(SOCKET, const char*, int, int);
	using SendToFn = int (WSAAPI*)(SOCKET, const char*, int, int, const sockaddr*, int);
	using WSASendToFn = int (WSAAPI*)(SOCKET, LPWSABUF, DWORD, LPDWORD, DWORD, const sockaddr*, int,
		LPWSAOVERLAPPED, LPWSAOVERLAPPED_COMPLETION_ROUTINE);
	SendFn g_OriginalSend = nullptr;
	SendToFn g_OriginalSendTo = nullptr;
	WSASendToFn g_OriginalWSASendTo = nullptr;

	std::string IpText(uint32_t Ip)
	{
		in_addr Addr{};
		Addr.s_addr = Ip;
		char Buffer[INET_ADDRSTRLEN] = {};
		if (!inet_ntop(AF_INET, &Addr, Buffer, sizeof(Buffer)))
			return "?";
		return Buffer;
	}

	// Every packet the game sends to a game port is counted here, by destination.
	//
	// The game's socket is NOT connected: the engine sends with sendto / WSASendTo and names the
	// destination on each call (WineSockFix hooks the same two for the same reason). Hooking send
	// alone, and asking getpeername for the address, meant this table stayed empty on every normal
	// client: the probe had no server to measure, kept its -1, and the readout fell back to the
	// engine's replicated byte for the whole match.
	//
	// Keying by destination rather than by socket also fits how the engine works, since one socket
	// serves every peer.
	void NotePeer(SOCKET S, const sockaddr* To)
	{
		sockaddr_in Addr{};
		if (To && To->sa_family == AF_INET)
			Addr = *reinterpret_cast<const sockaddr_in*>(To);
		else
		{
			int AddrSize = sizeof(Addr);
			if (getpeername(S, reinterpret_cast<sockaddr*>(&Addr), &AddrSize) != 0 ||
				Addr.sin_family != AF_INET)
				return;
		}
		const uint16_t Port = ntohs(Addr.sin_port);
		// Cheap tests before the lock: this runs on every packet the game sends.
		if (Port < 7000 || Port > 9000 || !Addr.sin_addr.s_addr)
			return;
		const uint32_t Ip = Addr.sin_addr.s_addr;
		std::lock_guard<std::mutex> Lock(g_PingPeerMutex);
		for (int I = 0; I < g_PingPeerCount; ++I)
			if (g_PingPeers[I].Ip == Ip && g_PingPeers[I].Port == Port)
			{
				++g_PingPeers[I].Sends;
				return;
			}
		if (g_PingPeerCount < kMaxPingPeers)
		{
			PingPeer& Peer = g_PingPeers[g_PingPeerCount++];
			Peer.Ip = Ip;
			Peer.Port = Port;
			Peer.Sends = 1;
			return;
		}
		// Full: replace the quietest entry, so a new match's server gets in.
		int Quietest = 0;
		for (int I = 1; I < kMaxPingPeers; ++I)
			if (g_PingPeers[I].Sends < g_PingPeers[Quietest].Sends)
				Quietest = I;
		g_PingPeers[Quietest] = PingPeer{ Ip, Port, 1 };
	}

	int WSAAPI HookSend(SOCKET S, const char* Buffer, int Length, int Flags)
	{
		NotePeer(S, nullptr);
		return g_OriginalSend(S, Buffer, Length, Flags);
	}

	int WSAAPI HookSendTo(SOCKET S, const char* Buffer, int Length, int Flags,
		const sockaddr* To, int ToLength)
	{
		NotePeer(S, To);
		return g_OriginalSendTo(S, Buffer, Length, Flags, To, ToLength);
	}

	int WSAAPI HookWSASendTo(SOCKET S, LPWSABUF Buffers, DWORD BufferCount, LPDWORD Sent,
		DWORD Flags, const sockaddr* To, int ToLength, LPWSAOVERLAPPED Overlapped,
		LPWSAOVERLAPPED_COMPLETION_ROUTINE Routine)
	{
		NotePeer(S, To);
		return g_OriginalWSASendTo(S, Buffers, BufferCount, Sent, Flags, To, ToLength,
			Overlapped, Routine);
	}

	// The active connection sends every network tick; a warm spare or a lost
	// race sends little. The peer with the most sends in the last window is
	// the server the match is actually running on. The shared probe uses ICMP
	// first and the game-port handshake only when ICMP gets no answer.
	void PingProbeLoop()
	{
		uint32_t LastIp = 0;
		const char* LastSource = "";
		bool First = true;
		for (;;)
		{
			Sleep(First ? 300 : 3000);
			First = false;
			uint32_t Ip = 0;
			uint16_t Port = 0;
			uint64_t Best = 0;
			{
				std::lock_guard<std::mutex> Lock(g_PingPeerMutex);
				for (int I = 0; I < g_PingPeerCount; ++I)
					if (g_PingPeers[I].Sends > Best)
					{
						Best = g_PingPeers[I].Sends;
						Ip = g_PingPeers[I].Ip;
						Port = g_PingPeers[I].Port;
					}
				for (int I = 0; I < g_PingPeerCount; ++I)
					g_PingPeers[I].Sends = 0;
			}
			if (!Ip)
			{
				// No packet to a game port since the last pass: not in a match, or the hooks
				// never saw one. Say so once, so a readout stuck on "--" can be explained.
				static bool s_NoPeerLogged = false;
				if (!s_NoPeerLogged)
				{
					s_NoPeerLogged = true;
					RVLog::Line("STATS", "ping probe: no game server seen on the socket yet");
				}
				g_PingProbeMs.store(-1);
				continue;
			}
			if (Ip != LastIp)
			{
				LastIp = Ip;
				RVLog::Line("STATS", "ping probe: server " + IpText(Ip) + ":" +
					std::to_string(Port) + " (" + std::to_string(Best) + " sends/3s)");
			}
			// Behind anycast DDoS protection the ICMP answer comes from the protection's nearest location ("7 ms" to
			// London from the USA): time the game port instead - it travels through the protection to the server.
			const bool Anycast = CommunityTab::IsAnycastIp(IpText(Ip));
			int Ms = Anycast ? -1 : RV::ServerProbe::Icmp(IpText(Ip), 3, 230, 800);
			const char* Source = "icmp";
			if (Ms < 0)
			{
				Ms = RV::ServerProbe::Udp(IpText(Ip), Port, 3, 230, 800);
				Source = "udp";
			}
			const int Previous = g_PingProbeMs.exchange(Ms);
			const bool Changed = Ms >= 0 &&
				(Previous < 0 || Ms < Previous - 30 || Ms > Previous + 30 || Source != LastSource);
			LastSource = Source;
			if (Changed && g_PingProbeLogs.fetch_add(1) < 60)
				RVLog::Line("STATS", "ping probe: " + IpText(Ip) + " " +
					std::to_string(Ms) + " ms " + Source);
		}
	}

	void EnsurePingProbe()
	{
		static std::atomic<bool> s_HookTried{ false };
		if (!s_HookTried.exchange(true))
		{
			// sendto and WSASendTo are the ones that matter - the engine's socket is not
			// connected - but send is hooked too in case a path ever uses it.
			const auto Install = [](const char* Name, LPVOID Detour, LPVOID* Original) -> bool
			{
				LPVOID Target = nullptr;
				MH_STATUS Status = MH_CreateHookApiEx(L"ws2_32", Name, Detour, Original, &Target);
				// Under Wine, WineSockFix already handles sendto / WSASendTo and passes every
				// packet on to NotePacket - covered, not failed.
				if (Status == MH_ERROR_ALREADY_CREATED && strcmp(Name, "send") != 0)
					return true;
				if (Status == MH_OK)
					Status = MH_EnableHook(Target);
				if (Status != MH_OK)
				{
					RVLog::Line("STATS", std::string("ping probe: ") + Name + " handler failed status=" +
						std::to_string(static_cast<int>(Status)));
					return false;
				}
				return true;
			};
			const bool SendTo = Install("sendto", reinterpret_cast<LPVOID>(&HookSendTo),
				reinterpret_cast<LPVOID*>(&g_OriginalSendTo));
			const bool WsaSendTo = Install("WSASendTo", reinterpret_cast<LPVOID>(&HookWSASendTo),
				reinterpret_cast<LPVOID*>(&g_OriginalWSASendTo));
			const bool Send = Install("send", reinterpret_cast<LPVOID>(&HookSend),
				reinterpret_cast<LPVOID*>(&g_OriginalSend));
			if (!SendTo && !WsaSendTo && !Send)
				return;   // nothing to learn the server from; the readout stays "--"
			RVLog::Line("STATS", std::string("ping probe: handlers installed sendto=") +
				(SendTo ? "1" : "0") + " WSASendTo=" + (WsaSendTo ? "1" : "0") +
				" send=" + (Send ? "1" : "0"));
		}
		if (!g_PingProbeStarted.exchange(true))
			std::thread(PingProbeLoop).detach();
	}

	// ---------------------------------------------------------------- HUD readout
	// The engine's figure, in milliseconds.
	//
	// APlayerState::Ping is UE4's compressed byte: the round trip divided by four, capped at
	// 1020 ms. Times four is exactly what the engine's own GetPingInMilliseconds does on a
	// client. This file used to call the value untrustworthy and quote two live readings - 72 ms
	// for a 300 ms round trip, 30 ms for a 100 ms server - but those are 288 and 120 once the
	// four is applied, so both were the missing multiply rather than a bad figure.
	//
	// It stays second choice behind the probe: the game refreshes it from the client's own
	// report and replicates it slowly, so it lags a real change by seconds, and it cannot see a
	// path the game is not sending on. Zero means it has never been filled in (the game's
	// bShouldUpdateReplicatedPing off, or nothing reported yet), not a 0 ms link.
	int ReadReportedPing(ABP_InGameHUD_C* Hud)
	{
		APlayerController* PC = Hud ? Hud->PlayerOwner : nullptr;
		APlayerState* PS = PC ? PC->PlayerState : nullptr;
		if (!PS)
			return -1;
		const int Ms = static_cast<int>(PS->Ping) * 4;
		return Ms > 0 ? Ms : -1;
	}

	const wchar_t* HealthWord(int Ping)
	{
		if (Ping < 0)
			return L"";
		if (Ping <= 60)
			return L"Good";
		if (Ping <= 120)
			return L"Fair";
		return L"Poor";
	}

	FLinearColor PingColor(int Ping)
	{
		if (Ping < 0)
			return FLinearColor(1.0f, 1.0f, 1.0f, 1.0f);
		if (Ping > 120)
			return FLinearColor(1.0f, 0.3f, 0.3f, 1.0f);
		if (Ping > 60)
			return FLinearColor(1.0f, 0.85f, 0.2f, 1.0f);
		return FLinearColor(0.35f, 1.0f, 0.35f, 1.0f);
	}

	float HudScale(const ABP_InGameHUD_C* Hud)
	{
		const int32_t Height = (Hud && Hud->Canvas) ? Hud->Canvas->SizeY : 0;
		if (Height <= 0)
			return 1.0f;
		return std::clamp(Height / 1080.0f, 1.0f, 3.0f);
	}

	void DrawLine(ABP_InGameHUD_C* Hud, const wchar_t* Text, float X, float Y,
		const FLinearColor& Color, float Scale)
	{
		if (!Hud || !Text)
			return;
		const FString Line(Text);
		const float Shadow = (std::max)(1.0f, Scale);
		Hud->DrawText(Line, FLinearColor(0.0f, 0.0f, 0.0f, 0.8f), X + Shadow, Y + Shadow, nullptr, Scale, false);
		Hud->DrawText(Line, Color, X, Y, nullptr, Scale, false);
	}

	void UpdateFps()
	{
		const auto Now = std::chrono::steady_clock::now();
		if (g_FpsStart.time_since_epoch().count() == 0)
		{
			g_FpsStart = Now;
			g_FrameCount = 0;
			return;
		}
		++g_FrameCount;
		const auto Ms = std::chrono::duration_cast<std::chrono::milliseconds>(Now - g_FpsStart).count();
		if (Ms >= 500)
		{
			g_Fps = static_cast<int>((g_FrameCount * 1000.0) / static_cast<double>(Ms) + 0.5);
			g_FrameCount = 0;
			g_FpsStart = Now;
		}
	}

	void DrawHud(ABP_InGameHUD_C* Hud)
	{
		if (!Hud || g_InHandler)
			return;
		ScopedFlag Guard(g_InHandler);

		ApplySavedGameplaySettings(Hud);
		Weather::DrawHud(Hud);
		RingHud::Tick(Hud);
		TakeoverFloor::Tick(Hud);
		RingOutHud::Tick(Hud);
		HolidayProps::Tick();
		NightLights::Tick();

		const bool ShowFps = ClientConfig::GetShowFps();
		const bool ShowNet = ClientConfig::GetShowNetworkStats();
		if (!ShowFps && !ShowNet)
			return;

		const float Scale = HudScale(Hud);
		const float X = 24.0f * Scale;
		float Y = 18.0f * Scale;
		const float Step = 22.0f * Scale;

		if (ShowFps)
		{
			UpdateFps();
			wchar_t Buffer[64];
			if (g_Fps >= 0)
				swprintf_s(Buffer, _countof(Buffer), L"%d FPS", g_Fps);
			else
				wcscpy_s(Buffer, L"-- FPS");
			DrawLine(Hud, Buffer, X, Y, FLinearColor(1.0f, 1.0f, 1.0f, 1.0f), Scale);
			Y += Step;
		}

		if (ShowNet)
		{
			EnsurePingProbe();
			// The probe first, the engine's figure behind it with a tilde. Both are read every
			// frame so the two can be compared in the log below.
			const int Measured = g_PingProbeMs.load(std::memory_order_relaxed);
			const int Reported = ReadReportedPing(Hud);
			const int Ping = Measured >= 0 ? Measured : Reported;
			wchar_t Buffer[128];
			if (Ping >= 0)
				swprintf_s(Buffer, _countof(Buffer),
					Measured >= 0 ? L"PING %d ms  %s" : L"PING ~%d ms  %s",
					Ping, HealthWord(Ping));
			else
				wcscpy_s(Buffer, L"PING --");
			DrawLine(Hud, Buffer, X, Y, PingColor(Ping), Scale);
			// Whether the fallback is worth keeping is a question the client can answer itself:
			// every half minute, when both numbers exist, write them down. If they track each
			// other across enough players, the probe is not earning its ICMP and its hooks; if
			// they do not, this says by how much. Capped, so a long match cannot fill the log.
			if (Measured >= 0 && Reported >= 0)
			{
				static ULONGLONG s_NextCompare = 0;
				static int s_Compares = 0;
				const ULONGLONG Now = GetTickCount64();
				if (Now >= s_NextCompare && s_Compares < 40)
				{
					s_NextCompare = Now + 30000;
					++s_Compares;
					RVLog::Line("STATS", "ping: measured " + std::to_string(Measured) +
						" ms, engine " + std::to_string(Reported) + " ms (byte x4)");
				}
			}
			Y += Step;
		}
	}
}

// ---------------------------------------------------------------- Game Modes: scroll arrows
// The Game Modes screen never scrolls. Extracted from the paks: WBP_Sheik_GameModesScreen holds
// "Modules" (WBP_Sheik_GameModes_Module), whose GridPanel "Grid" is filled with one tile per mode the
// backend lists, inside an Overlay "GridOverlay" - and there is no ScrollBox anywhere. Five tiles fill the
// screen; a sixth (Snowball Fight, 2026-10-31) ran off the right edge where nobody could reach it.
//
// So the screen shows kModesShown tiles at a time and gets an arrow over each end (only when there is
// more that way); a click moves the row one tile. The tiles outside the window are collapsed and the
// shown ones renumbered to columns 0..4, so the row keeps the game's own tile size and spacing. When the
// grid or its overlay cannot be found, nothing is hidden - a mode that cannot be reached is worse than a
// row that runs off the edge.
//
// The arrows are the game's own (T_SheikUI_Arrow, the Store's page arrow; mirrored for the right one), a
// little bigger while the mouse is on them. Controller and keyboard (2026-11-01): the row follows the
// selected tile - pushing the D-pad / left stick / an arrow key past the last shown tile scrolls the row
// and selects the next mode (the game's own menu focus: GetCurrentFocusedWidget / SetFocusOnInputGroup),
// with no extra icon on screen (owner 2026-11-01). LB / RB are left alone: the
// frontend uses them for its top tabs.
namespace
{
	constexpr int kModesShown = 5;
	TWeakObjectPtr<UUserWidget> g_ModesScreen;
	TWeakObjectPtr<UGridPanel> g_ModesGrid;
	TWeakObjectPtr<UButton> g_ModesLeft, g_ModesRight;
	TWeakObjectPtr<UImage> g_ModesLeftArrow, g_ModesRightArrow, g_ModesLeftPad, g_ModesRightPad;
	int g_ModesFirst = 0;
	int g_ModesCount = -1;               // tiles in the grid when the window was last applied
	bool g_ModesLeftDown = false, g_ModesRightDown = false;
	ULONGLONG g_ModesNext = 0;
	int g_ModesPrevFocus = -1;           // the selected tile before this tick's input
	bool g_ModesNavLeft = false, g_ModesNavRight = false;   // held last tick (pad, stick or key)

	// The game's textures by path (KismetSystemLibrary.LoadAsset_Blocking with a soft pointer from
	// MakeSoftObjectPath: the SDK FName constructor only finds names that already exist).
	UTexture2D* LoadUiTexture(const wchar_t* Path)
	{
		UKismetSystemLibrary* KSL = UObject::FindObject<UKismetSystemLibrary>();
		UFunction* MakeFn = UObject::FindObject<UFunction>("Function Engine.KismetSystemLibrary.MakeSoftObjectPath");
		UFunction* LoadFn = UObject::FindObject<UFunction>("Function Engine.KismetSystemLibrary.LoadAsset_Blocking");
		if (!KSL || !MakeFn || !LoadFn) return nullptr;
		UKismetSystemLibrary_MakeSoftObjectPath_Params P{};
		P.PathString = FString(Path);
		KSL->ProcessEvent(MakeFn, &P);
		if (P.ReturnValue.AssetPathName.ComparisonIndex == 0) return nullptr;
		unsigned char Buf[0x30] = {};
		*reinterpret_cast<int32_t*>(Buf) = -1;
		memcpy(Buf + 0x10, &P.ReturnValue, sizeof(FSoftObjectPath));
		KSL->ProcessEvent(LoadFn, Buf);
		UObject* Asset = *reinterpret_cast<UObject**>(Buf + 0x28);
		return Asset && Asset->IsA(UTexture2D::StaticClass()) ? static_cast<UTexture2D*>(Asset) : nullptr;
	}

	// XInput, loaded by hand (the game ships xinput1_3); every pad's buttons OR'ed together.
	struct ModesPad { WORD wButtons; BYTE bLeftTrigger, bRightTrigger; SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY; };
	struct ModesPadState { DWORD dwPacketNumber; ModesPad Gamepad; };
	typedef DWORD (WINAPI* ModesXInputFn)(DWORD, ModesPadState*);

	bool ReadModesPad(WORD* Buttons, SHORT* StickX)
	{
		static ModesXInputFn s_Get = nullptr;
		static bool s_Tried = false;
		if (!s_Tried)
		{
			s_Tried = true;
			HMODULE Lib = LoadLibraryA("xinput1_4.dll");
			if (!Lib) Lib = LoadLibraryA("xinput1_3.dll");
			if (Lib) s_Get = reinterpret_cast<ModesXInputFn>(reinterpret_cast<void*>(GetProcAddress(Lib, "XInputGetState")));
		}
		*Buttons = 0; *StickX = 0;
		bool Any = false;
		for (DWORD U = 0; s_Get && U < 4; ++U)
		{
			ModesPadState S{};
			if (s_Get(U, &S) != 0) continue;
			Any = true;
			*Buttons |= S.Gamepad.wButtons;
			if (std::abs(S.Gamepad.sThumbLX) > std::abs(*StickX)) *StickX = S.Gamepad.sThumbLX;
		}
		return Any;
	}

	bool GameHasFocus()
	{
		DWORD Pid = 0;
		GetWindowThreadProcessId(GetForegroundWindow(), &Pid);
		return Pid == GetCurrentProcessId();
	}

	UWidget* FindNamedWidget(UWidget* W, const char* Name, int Depth = 0)
	{
		if (!W || Depth > 24) return nullptr;
		if (W->GetName() == Name) return W;
		if (W->IsA(UPanelWidget::StaticClass()))
		{
			auto* P = static_cast<UPanelWidget*>(W);
			for (int32_t I = 0; I < P->Slots.Count(); ++I)
				if (UPanelSlot* S = P->Slots[I])
					if (UWidget* F = FindNamedWidget(S->Content, Name, Depth + 1)) return F;
		}
		else if (W->IsA(UUserWidget::StaticClass()))
		{
			auto* U = static_cast<UUserWidget*>(W);
			if (U->WidgetTree && U->WidgetTree->RootWidget && U->WidgetTree->RootWidget != W)
				return FindNamedWidget(U->WidgetTree->RootWidget, Name, Depth + 1);
		}
		return nullptr;
	}

	UTextBlock* FirstTextBlock(UWidget* W, int Depth = 0)
	{
		if (!W || Depth > 24) return nullptr;
		if (W->IsA(UTextBlock::StaticClass())) return static_cast<UTextBlock*>(W);
		if (W->IsA(UPanelWidget::StaticClass()))
		{
			auto* P = static_cast<UPanelWidget*>(W);
			for (int32_t I = 0; I < P->Slots.Count(); ++I)
				if (UPanelSlot* S = P->Slots[I])
					if (UTextBlock* T = FirstTextBlock(S->Content, Depth + 1)) return T;
		}
		else if (W->IsA(UUserWidget::StaticClass()))
		{
			auto* U = static_cast<UUserWidget*>(W);
			if (U->WidgetTree && U->WidgetTree->RootWidget && U->WidgetTree->RootWidget != W)
				return FirstTextBlock(U->WidgetTree->RootWidget, Depth + 1);
		}
		return nullptr;
	}

	// One arrow: a see-through button holding the game's arrow image (the texture points left; the right one
	// is mirrored) and, under it, the D-pad icon for that side (shown only while a controller is connected).
	// Without the textures it falls back to a "<" / ">" in the tile font.
	UButton* MakeModeArrow(UGameplayStatics* GS, UObject* Outer, UOverlay* Over, bool Right, UTextBlock* FontLike,
		UTexture2D* ArrowTex, UTexture2D* PadTex, UImage** OutArrow, UImage** OutPad)
	{
		*OutArrow = nullptr; *OutPad = nullptr;
		auto* B = static_cast<UButton*>(GS->SpawnObject(UButton::StaticClass(), Outer));
		auto* Box = static_cast<UVerticalBox*>(GS->SpawnObject(UVerticalBox::StaticClass(), Outer));
		if (!B || !Box) return nullptr;
		B->SetBackgroundColor(FLinearColor{ 1.0f, 1.0f, 1.0f, 0.0f });   // no button plate: just the arrow
		B->AddChild(Box);
		if (ArrowTex)
		{
			auto* Img = static_cast<UImage*>(GS->SpawnObject(UImage::StaticClass(), Outer));
			if (Img)
			{
				Img->SetBrushFromTexture(ArrowTex, false);
				Img->SetBrushSize(FVector2D(75.0f, 84.0f));
				if (Right) Img->SetRenderScale(FVector2D(-1.0f, 1.0f));
				if (UVerticalBoxSlot* S = Box->AddChildToVerticalBox(Img)) S->SetHorizontalAlignment(EHorizontalAlignment::HAlign_Center);
				*OutArrow = Img;
			}
		}
		if (!*OutArrow)
		{
			auto* T = static_cast<UTextBlock*>(GS->SpawnObject(UTextBlock::StaticClass(), Outer));
			if (!T) return nullptr;
			if (FontLike)
			{
				FSlateFontInfo F = FontLike->Font;
				F.Size = 56;
				T->SetFont(F);
			}
			T->SetText(MakeText(Right ? L">" : L"<"));
			Box->AddChildToVerticalBox(T);
		}
		if (PadTex)
		{
			auto* Pad = static_cast<UImage*>(GS->SpawnObject(UImage::StaticClass(), Outer));
			if (Pad)
			{
				Pad->SetBrushFromTexture(PadTex, false);
				Pad->SetBrushSize(FVector2D(44.0f, 44.0f));
				Pad->SetVisibility(ESlateVisibility::Collapsed);
				if (UVerticalBoxSlot* S = Box->AddChildToVerticalBox(Pad))
				{
					S->SetHorizontalAlignment(EHorizontalAlignment::HAlign_Center);
					S->SetPadding(FMargin{ 0.0f, 6.0f, 0.0f, 0.0f });
				}
				*OutPad = Pad;
			}
		}
		if (UOverlaySlot* S = Over->AddChildToOverlay(B))
		{
			S->SetHorizontalAlignment(Right ? EHorizontalAlignment::HAlign_Right : EHorizontalAlignment::HAlign_Left);
			S->SetVerticalAlignment(EVerticalAlignment::VAlign_Center);
		}
		return B;
	}

	// The grid tile a widget belongs to (it may be the tile itself or anything inside it), or -1.
	int TileOf(UGridPanel* Grid, UWidget* W)
	{
		for (int Depth = 0; W && Depth < 24; ++Depth)
		{
			for (int32_t I = 0; I < Grid->Slots.Count(); ++I)
				if (Grid->Slots[I] && Grid->Slots[I]->Content == W) return I;
			UWidget* Up = W->GetParent();
			if (!Up)
			{
				// The root of a user widget's tree: carry on from the user widget that owns the tree.
				UObject* Tree = W->Outer;
				UObject* Owner = Tree ? Tree->Outer : nullptr;
				Up = Owner && Owner->IsA(UUserWidget::StaticClass()) ? static_cast<UWidget*>(Owner) : nullptr;
			}
			W = Up;
		}
		return -1;
	}

	// The tile the game's menu focus (controller / keyboard selection) is on, or -1.
	int FocusedTile(UUserWidget* Screen, UGridPanel* Grid)
	{
		if (!Screen->IsA(UIGUI_ScreenBase::StaticClass())) return -1;
		UIGUI_WidgetBase* F = static_cast<UIGUI_ScreenBase*>(Screen)->GetCurrentFocusedWidget(0);
		return F ? TileOf(Grid, F) : -1;
	}

	UIGUI_WidgetBase* FirstMenuWidget(UWidget* W, int Depth = 0)
	{
		if (!W || Depth > 24) return nullptr;
		if (W->IsA(UIGUI_WidgetBase::StaticClass())) return static_cast<UIGUI_WidgetBase*>(W);
		if (W->IsA(UPanelWidget::StaticClass()))
		{
			auto* P = static_cast<UPanelWidget*>(W);
			for (int32_t I = 0; I < P->Slots.Count(); ++I)
				if (UPanelSlot* S = P->Slots[I])
					if (UIGUI_WidgetBase* F = FirstMenuWidget(S->Content, Depth + 1)) return F;
		}
		return nullptr;
	}

	// Select tile Index the way the game's own navigation does.
	void FocusTile(UUserWidget* Screen, UGridPanel* Grid, int Index)
	{
		if (!Screen->IsA(UIGUI_ScreenBase::StaticClass()) || Index < 0 || Index >= Grid->Slots.Count()) return;
		UPanelSlot* S = Grid->Slots[Index];
		UIGUI_WidgetBase* Tile = S ? FirstMenuWidget(S->Content) : nullptr;
		if (!Tile) return;
		auto* Menu = static_cast<UIGUI_ScreenBase*>(Screen);
		Menu->SetFocusOnInputGroup(Menu->GetInputGroupForUserIndex(0), Tile, false, 0);
	}

	// Show tiles g_ModesFirst .. +kModesShown, and the arrows that still lead somewhere.
	void ApplyModesWindow(UGridPanel* Grid)
	{
		const int N = Grid->Slots.Count();
		const int MaxFirst = N > kModesShown ? N - kModesShown : 0;
		if (g_ModesFirst > MaxFirst) g_ModesFirst = MaxFirst;
		if (g_ModesFirst < 0) g_ModesFirst = 0;
		for (int I = 0; I < N; ++I)
		{
			UPanelSlot* S = Grid->Slots[I];
			if (!S || !S->Content) continue;
			const bool Show = I >= g_ModesFirst && I < g_ModesFirst + kModesShown;
			S->Content->SetVisibility(Show ? ESlateVisibility::Visible : ESlateVisibility::Collapsed);
			if (Show && S->IsA(UGridSlot::StaticClass()))
				static_cast<UGridSlot*>(S)->SetColumn(I - g_ModesFirst);
		}
		if (UButton* L = g_ModesLeft.Get())
			L->SetVisibility(g_ModesFirst > 0 ? ESlateVisibility::Visible : ESlateVisibility::Collapsed);
		if (UButton* R = g_ModesRight.Get())
			R->SetVisibility(g_ModesFirst < MaxFirst ? ESlateVisibility::Visible : ESlateVisibility::Collapsed);
		g_ModesCount = N;
	}

	// Find the grid and add the arrows once per screen; the tiles arrive after the screen shows (the
	// backend's mode list), so this is retried until the grid has more tiles than fit.
	void SetUpModeArrows(UUserWidget* Screen)
	{
		UWidget* Root = Screen->WidgetTree ? Screen->WidgetTree->RootWidget : nullptr;
		UWidget* GridW = Root ? FindNamedWidget(Root, "Grid") : nullptr;
		UWidget* OverW = Root ? FindNamedWidget(Root, "GridOverlay") : nullptr;
		if (!GridW || !GridW->IsA(UGridPanel::StaticClass())) return;
		auto* Grid = static_cast<UGridPanel*>(GridW);
		if (Grid->Slots.Count() <= kModesShown) return;   // everything fits: nothing to add
		if (!OverW || !OverW->IsA(UOverlay::StaticClass()))
		{
			static bool s_Logged = false;
			if (!s_Logged) { s_Logged = true; RVLog::Line("STATS", "game modes: no GridOverlay for the arrows - every tile left shown"); }
			return;
		}
		UGameplayStatics* GS = UObject::FindObject<UGameplayStatics>();
		if (!GS) return;
		UTextBlock* FontLike = nullptr;
		if (UPanelSlot* S0 = Grid->Slots[0]) FontLike = FirstTextBlock(S0->Content);
		auto* Over = static_cast<UOverlay*>(OverW);
		static UTexture2D* s_Arrow = LoadUiTexture(L"/Game/UI/Textures/Generic/T_SheikUI_Arrow.T_SheikUI_Arrow");
		// No D-pad icon under the arrows (owner 2026-11-01: a cleaner screen) - the controller still scrolls.
		UImage *LArrow = nullptr, *LPad = nullptr, *RArrow = nullptr, *RPad = nullptr;
		UButton* L = MakeModeArrow(GS, Grid->Outer, Over, false, FontLike, s_Arrow, nullptr, &LArrow, &LPad);
		UButton* R = MakeModeArrow(GS, Grid->Outer, Over, true, FontLike, s_Arrow, nullptr, &RArrow, &RPad);
		if (!L || !R) return;
		g_ModesGrid.Set(Grid);
		g_ModesLeft.Set(L);
		g_ModesRight.Set(R);
		g_ModesLeftArrow.Set(LArrow);
		g_ModesRightArrow.Set(RArrow);
		g_ModesLeftPad.Set(LPad);
		g_ModesRightPad.Set(RPad);
		g_ModesFirst = 0;
		g_ModesLeftDown = g_ModesRightDown = false;
		g_ModesPrevFocus = -1;
		g_ModesNavLeft = g_ModesNavRight = false;
		ApplyModesWindow(Grid);
		RVLog::Line("STATS", "game modes: " + std::to_string(Grid->Slots.Count()) + " tiles - showing " +
			std::to_string(kModesShown) + " at a time with scroll arrows");
	}

	// Every ProcessEvent passes here; the work runs at most every 50 ms, and only while a Game Modes screen
	// has been seen.
	void ModeArrowsTick(UObject* Object, UFunction* Function, ULONGLONG Now)
	{
		static int32_t s_ShowIdx = -1, s_AnimIdx = -1;
		if (s_ShowIdx == -1)
		{
			auto* Show = UObject::FindObject<UFunction>("Function IGUserInterface.IGUI_ScreenBase.ShowScreen");
			auto* Anim = UObject::FindObject<UFunction>("Function UMG.UserWidget.OnAnimationStarted");
			s_ShowIdx = Show ? Show->Name.ComparisonIndex : -2;
			s_AnimIdx = Anim ? Anim->Name.ComparisonIndex : -2;
		}
		const int32_t Idx = Function->Name.ComparisonIndex;
		if (Object && (Idx == s_ShowIdx || Idx == s_AnimIdx) && Object->IsA(USheikGameModesScreen::StaticClass()))
			g_ModesScreen.Set(static_cast<UUserWidget*>(Object));

		UUserWidget* Screen = g_ModesScreen.Get();
		if (!Screen || Now < g_ModesNext) return;
		g_ModesNext = Now + 50;
		if (!Screen->IsVisible()) return;
		ScopedFlag Guard(g_InHandler);

		UGridPanel* Grid = g_ModesGrid.Get();
		if (!Grid || !g_ModesLeft.Get() || !g_ModesRight.Get())
		{
			SetUpModeArrows(Screen);
			return;
		}
		// The game refilled the list (a mode switched on / off): lay the window out again.
		if (Grid->Slots.Count() != g_ModesCount) ApplyModesWindow(Grid);

		const int N = Grid->Slots.Count();
		// A click = pressed, then let go.
		const bool LDown = g_ModesLeft.Get()->IsPressed(), RDown = g_ModesRight.Get()->IsPressed();
		if (g_ModesLeftDown && !LDown && g_ModesFirst > 0) { --g_ModesFirst; ApplyModesWindow(Grid); }
		if (g_ModesRightDown && !RDown && g_ModesFirst + kModesShown < N) { ++g_ModesFirst; ApplyModesWindow(Grid); }
		g_ModesLeftDown = LDown;
		g_ModesRightDown = RDown;

		// The arrows stay hidden (owner 2026-11-01: a clean screen) - only the mouse over an arrow's spot shows
		// it, a little bigger; the spot stays clickable either way. The right one is mirrored, so keep its sign.
		if (UImage* A = g_ModesLeftArrow.Get())
		{
			const bool Over = g_ModesLeft.Get()->IsHovered();
			A->SetOpacity(Over ? 1.0f : 0.0f);
			const float K = Over && !LDown ? 1.15f : 1.0f;
			A->SetRenderScale(FVector2D(K, K));
		}
		if (UImage* A = g_ModesRightArrow.Get())
		{
			const bool Over = g_ModesRight.Get()->IsHovered();
			A->SetOpacity(Over ? 1.0f : 0.0f);
			const float K = Over && !RDown ? 1.15f : 1.0f;
			A->SetRenderScale(FVector2D(-K, K));
		}

		// Controller / keyboard. The row always shows the selected tile; pushing past the last shown tile
		// scrolls one and selects the next mode (and the same to the left). The selection before this tick's
		// input decides, so a move the game itself made between two ticks is not taken for an edge push.
		WORD Pad = 0;
		SHORT StickX = 0;
		ReadModesPad(&Pad, &StickX);
		const bool Fg = GameHasFocus();
		const bool NavLeft = Fg && ((Pad & 0x0004) || StickX < -20000 || (GetAsyncKeyState(VK_LEFT) & 0x8000));
		const bool NavRight = Fg && ((Pad & 0x0008) || StickX > 20000 || (GetAsyncKeyState(VK_RIGHT) & 0x8000));
		int Focus = FocusedTile(Screen, Grid);
		if (NavRight && !g_ModesNavRight && g_ModesPrevFocus == g_ModesFirst + kModesShown - 1 && g_ModesPrevFocus + 1 < N)
		{
			++g_ModesFirst;
			ApplyModesWindow(Grid);
			Focus = g_ModesPrevFocus + 1;
			FocusTile(Screen, Grid, Focus);
		}
		else if (NavLeft && !g_ModesNavLeft && g_ModesPrevFocus == g_ModesFirst && g_ModesFirst > 0)
		{
			--g_ModesFirst;
			ApplyModesWindow(Grid);
			Focus = g_ModesFirst;
			FocusTile(Screen, Grid, Focus);
		}
		else if (Focus >= 0 && (Focus < g_ModesFirst || Focus >= g_ModesFirst + kModesShown))
		{
			// The game moved the selection onto a hidden tile: bring it into view.
			g_ModesFirst = Focus < g_ModesFirst ? Focus : Focus - kModesShown + 1;
			ApplyModesWindow(Grid);
		}
		g_ModesNavLeft = NavLeft;
		g_ModesNavRight = NavRight;
		g_ModesPrevFocus = Focus;
	}
}

// ---------------------------------------------------------------- holiday decorations (client side)
// A server with the holiday decorations on (Server.dll -RVHolidayDecor) loads the 24 HQ4 sections and sends
// each player the engine's ClientUpdateLevelStreamingStatus for them. The engine's client side drops that
// message for the island: the island is world composition, and "distance dependent streaming levels
// should be controlled by client only" - so players never saw a wreath (RVLevelDump 2026-10-31: all 24
// shouldLoad 0 while the server had them loaded). The message still arrives here, so it is the signal:
// on the first HQ4 one in a world, pin every HQ4 section the way the server does - out of distance
// streaming, loaded and shown. A server without the decorations sends nothing, so nothing changes.
namespace
{
	UWorld* g_HolidayPinnedWorld = nullptr;

	void PinHolidaySections(UWorld* World)
	{
		int Pinned = 0;
		for (int32_t I = 0; I < World->StreamingLevels.Count(); ++I)
		{
			ULevelStreaming* Sl = World->StreamingLevels[I];
			if (!Sl) continue;
			FName N = Sl->PackageNameToLoad;
			if (N.ComparisonIndex == 0) N = Sl->GetWorldAssetPackageFName();
			if (N.ComparisonIndex == 0 || N.GetName().find("/HQ4/") == std::string::npos) continue;
			Sl->bDisableDistanceStreaming = true;
			Sl->SetShouldBeLoaded(true);
			Sl->SetShouldBeVisible(true);
			++Pinned;
		}
		RVLog::Line("STATS", "holiday decorations: the server has them on - " + std::to_string(Pinned) +
			" section(s) loaded on this client");
	}

	// One level's status from the server (either message): an HQ4 one switched on pins them all, once a world.
	void HolidayFromStatus(const FName& Pkg, bool Load, const char* Via)
	{
		static int s_SeenLogs = 0;
		const std::string Name = Pkg.ComparisonIndex ? Pkg.GetName() : std::string("None");
		const bool Hq4 = Name.find("/HQ4/") != std::string::npos;
		if (s_SeenLogs < 12 && (Hq4 || s_SeenLogs < 4))
		{
			++s_SeenLogs;
			RVLog::Line("STATS", std::string("level streaming message from the server (") + Via + "): " + Name +
				" load=" + std::to_string((int)Load));
		}
		if (!Load || !Hq4) return;
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (!World || World == g_HolidayPinnedWorld) return;
		g_HolidayPinnedWorld = World;
		ScopedFlag Guard(g_InHandler);
		PinHolidaySections(World);
		HolidayProps::Enable();
	}

	void HolidayCheck(UFunction* Function, void* Parms)
	{
		static int32_t s_One = -1, s_Many = -1;
		if (s_One == -1)
		{
			auto* One = UObject::FindObject<UFunction>("Function Engine.PlayerController.ClientUpdateLevelStreamingStatus");
			auto* Many = UObject::FindObject<UFunction>("Function Engine.PlayerController.ClientUpdateMultipleLevelsStreamingStatus");
			s_One = One ? One->Name.ComparisonIndex : -2;
			s_Many = Many ? Many->Name.ComparisonIndex : -2;
		}
		const int32_t Idx = Function->Name.ComparisonIndex;
		if (!Parms || (Idx != s_One && Idx != s_Many)) return;
		if (Idx == s_One)
		{
			auto* P = static_cast<APlayerController_ClientUpdateLevelStreamingStatus_Params*>(Parms);
			HolidayFromStatus(P->PackageName, P->bNewShouldBeLoaded, "one");
			return;
		}
		auto* P = static_cast<APlayerController_ClientUpdateMultipleLevelsStreamingStatus_Params*>(Parms);
		const int32_t N = P->LevelStatuses.Count();
		static int s_ManyLogs = 0;
		if (s_ManyLogs < 6) { ++s_ManyLogs; RVLog::Line("STATS", "level streaming message from the server (many): " + std::to_string(N) + " levels"); }
		for (int32_t I = 0; I < N && I < 4096; ++I)
		{
			const FUpdateLevelStreamingLevelStatus& S = P->LevelStatuses[I];
			if (S.PackageName.ComparisonIndex && S.bNewShouldBeLoaded &&
				S.PackageName.GetName().find("/HQ4/") != std::string::npos)
			{
				HolidayFromStatus(S.PackageName, true, "many");
				break;
			}
		}
	}
}

namespace StatsOverlay
{
	void OnPostProcessEvent(UObject* Object, UFunction* Function, void* Parms)
	{
		if (!Function || g_InHandler)
			return;

		const ULONGLONG Now = GetTickCount64();
		// A new world may hold the blueprints the last one did not, so the backoff starts over.
		// Without this, time spent in the frontend widens the HUD draw wait to its ceiling and
		// the overlay would then be missing for most of a minute after the player loads into a
		// match. The resolved pointers are deliberately left alone: that is how this file has
		// always treated them, and changing it is a separate question from the retry rate.
		{
			static UWorld* LastWorld = nullptr;
			UWorld* const World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
			if (World != LastWorld)
			{
				LastWorld = World;
				g_NextConstruct = g_NextActivated = g_NextHudDraw = 0;
				g_WaitConstruct = g_WaitActivated = g_WaitHudDraw = 1000;
			}
		}
		// Each pointer retries on its own widening backoff. Every lookup here is a full walk
		// of the object table, 11 to 17 ms on a healthy machine, so a fixed retry for one that
		// cannot resolve is a dropped frame at that interval forever. The in-game HUD draw is
		// never present in the frontend and the game settings widget is not always present in a
		// match, so in each world at least one of these is unresolvable and would pay that.
		// Doubling from 1 s to a 30 s ceiling keeps the first seconds responsive, which is when
		// a blueprint that is going to load does load, and then costs almost nothing.
		const auto Resolve = [&](UFunction*& Fn, ULONGLONG& Next, ULONGLONG& Wait, const char* Name)
		{
			if (Fn || Now < Next)
				return;
			Fn = UObject::FindObject<UFunction>(Name);
			if (Fn)
				return;
			Next = Now + Wait;
			Wait = Wait < 30000 ? Wait * 2 : 30000;
		};
		Resolve(g_GameConstruct, g_NextConstruct, g_WaitConstruct,
			"Function WBP_Sheik_Settings_Game.WBP_Sheik_Settings_Game_C.ConstructOnlyOnce");
		Resolve(g_GameActivated, g_NextActivated, g_WaitActivated,
			"Function WBP_Sheik_Settings_Game.WBP_Sheik_Settings_Game_C.OnActivated");
		Resolve(g_HudDraw, g_NextHudDraw, g_WaitHudDraw,
			"Function BP_InGameHUD.BP_InGameHUD_C.ReceiveDrawHUD");

		if (Object)
		{
			if (Function == g_GameConstruct || Function == g_GameActivated)
			{
				if (Object->IsA(UWBP_Sheik_Settings_Game_C::StaticClass()))
					EnsureRows(static_cast<UWBP_Sheik_Settings_Game_C*>(Object));
			}
			else if (Function == g_HudDraw)
			{
				if (Object->IsA(ABP_InGameHUD_C::StaticClass()))
					DrawHud(static_cast<ABP_InGameHUD_C*>(Object));
			}
		}

		if (Now - g_LastPoll >= 250)
		{
			g_LastPoll = Now;
			PollRows();
		}

		ModeArrowsTick(Object, Function, Now);
		HolidayCheck(Function, Parms);
	}
}

namespace
{
	std::string Num(float V) { char B[32]; _snprintf_s(B, sizeof(B), _TRUNCATE, "%.0f", V); return B; }

	// A widget's slot, for the log: its kind, and size / position when it is a canvas slot.
	std::string SlotText(UWidget* W)
	{
		UPanelSlot* S = W ? W->Slot : nullptr;
		if (!S) return "no slot";
		std::string T = S->Class->GetName();
		if (S->IsA(UCanvasPanelSlot::StaticClass()))
		{
			auto* C = static_cast<UCanvasPanelSlot*>(S);
			const FVector2D Pos = C->GetPosition(), Size = C->GetSize();
			T += " pos " + Num(Pos.X) + "," + Num(Pos.Y) + " size " + Num(Size.X) + "x" + Num(Size.Y) +
				(C->bAutoSize ? " auto" : "");
		}
		return T;
	}

	// The widget a widget sits in, crossing a user widget's boundary (a user widget's root has no
	// parent panel: the user widget itself is the one placed in the outer layout).
	UWidget* OuterWidget(UWidget* W)
	{
		if (!W) return nullptr;
		if (UPanelWidget* P = W->GetParent()) return P;
		UObject* Tree = W->Outer;                         // WidgetTree
		UObject* Owner = Tree ? Tree->Outer : nullptr;    // the user widget
		if (Owner && Owner->IsA(UUserWidget::StaticClass()) && Owner != W)
			return static_cast<UWidget*>(Owner);
		return nullptr;
	}
}

namespace StatsOverlay
{
	// The screen only gives clicks and focus to widgets in its input groups. Every time the Create
	// screen is shown (it may rebuild its groups), the custom match rows join the Match Mode row's.
	std::string PutCreateRowsInInputGroup(UWBP_Sheik_MultiToggle_C* Anchor)
	{
		// The screen only routes clicks and focus to the widgets in its input groups: the rows go into
		// the group that holds the Match Mode row (the Settings rows needed the same, see
		// RegisterRowsInInputGroup).
		std::string GroupNote = " - not in an input group";
		// The game's own Create Match button label (relabelled "Reserve Slot" while every server is busy).
		if (!g_CreateButtonText.Get())
		{
			UWidget* Top = Anchor;
			for (UWidget* W = Anchor; W; W = OuterWidget(W)) Top = W;
			static const wchar_t* const Labels[] = { L"Create Match", L"Reserve Slot", nullptr };
			UTextBlock* Found = FindTextBlock(Top, Labels);
			g_CreateButtonText.Set(Found);
			RVLog::Line("STATS", std::string("create screen: Create Match button label ") + (Found ? "found" : "not found"));
		}
		PaintCreateBusy(true);
		auto* P = g_CmCreate.Players.Get();
		auto* B = g_CmCreate.Bots.Get();
		auto* F = g_CmCreate.Full.Get();
		if (!P || !B || !F) return GroupNote;
		UIGUI_ScreenBase* Screen = nullptr;
		for (UWidget* W = Anchor; W && !Screen; W = OuterWidget(W))
			if (W->IsA(UIGUI_ScreenBase::StaticClass())) Screen = static_cast<UIGUI_ScreenBase*>(W);
		if (Screen)
		{
			const FString* Group = nullptr;
			for (int32_t G = 0; G < Screen->InputGroups.Count() && !Group; ++G)
			{
				const FInputGroup& IG = Screen->InputGroups[G];
				for (int32_t I = 0; I < IG.FocusableWidgets.Count(); ++I)
					if (static_cast<UObject*>(IG.FocusableWidgets[I]) == static_cast<UObject*>(Anchor)) { Group = &IG.Name; break; }
			}
			if (!Group && Screen->CurrentFocusedInputGroup.IsValid() && Screen->CurrentFocusedInputGroup.Count() > 1)
				Group = &Screen->CurrentFocusedInputGroup;
			if (Group && Group->IsValid())
			{
				const FString Name(Group->wc_str());   // a copy: adding widgets may grow the group array
				TArray<UIGUI_WidgetBase*> Have = Screen->GetWidgetsInInputGroup(Name);
				for (UWBP_Sheik_MultiToggle_C* R : { g_CmRegion.Get(), P, B, F })
				{
					if (!R) continue;
					bool In = false;
					for (int32_t I = 0; I < Have.Count() && !In; ++I)
						In = Have[I] == static_cast<UIGUI_WidgetBase*>(R);
					if (!In) Screen->AddWidgetToInputGroup(static_cast<UIGUI_WidgetBase*>(R), Name);
				}
				GroupNote = " - in input group '" + Name.ToString() + "'";
			}
		}
		return GroupNote;
	}

	// The game's Create Restricted Match screen: Max Players, Bots and Launch When Full go into a
	// "Custom Match" column beside the game's own (Invite Code / Join Timer / Match Mode).
	// PatchClient calls this with the live Match Mode row while that screen is up; it does the work
	// once per row instance (the screen is built once per frontend and reused).
	void AttachCreateScreenRows(CG::UObject* MatchModeRow)
	{
		if (!MatchModeRow || g_InHandler)
			return;
		auto* Anchor = static_cast<UWBP_Sheik_MultiToggle_C*>(MatchModeRow);
		static TWeakObjectPtr<UWBP_Sheik_MultiToggle_C> s_Anchor;
		if (s_Anchor.Get() == Anchor && g_CmCreate.Players.IsValid() && g_CmCreate.Bots.IsValid() && g_CmCreate.Full.IsValid())
		{
			PutCreateRowsInInputGroup(Anchor);   // shown again: the screen may have rebuilt its groups
			return;
		}
		ScopedFlag Guard(g_InHandler);

		// The screen is a stack inside the screen's safe zone - nothing on it has a fixed size, so rows
		// added under Match Mode ran past the card and off the bottom, where nothing can be clicked.
		// The card's content is a horizontal box (CreationDetails = the game's Invite Code / Join
		// Timer / Match Mode column), so ours goes BESIDE it: a second column, "Custom Match".
		UHorizontalBox* Row = nullptr;
		UWidget* Column0 = nullptr;   // the game's column: the child of Row on the way up
		std::string Chain;
		for (UWidget* W = Anchor; W && !Row; W = OuterWidget(W))
		{
			UWidget* Up = OuterWidget(W);
			if (!Up) break;
			Chain += (Chain.empty() ? "" : " < ") + Up->Class->GetName() + " '" + Up->GetName() + "'";
			if (Up->IsA(UHorizontalBox::StaticClass())) { Row = static_cast<UHorizontalBox*>(Up); Column0 = W; }
		}
		UGameplayStatics* GS = UObject::FindObject<UGameplayStatics>();
		if (!Row || !Column0 || !GS)
		{
			static bool s_Logged = false;
			if (!s_Logged)
			{
				s_Logged = true;
				RVLog::Line("STATS", "create screen: no horizontal box above Match Mode (" + Chain + ") - rows not added");
			}
			s_Anchor.Set(Anchor);   // do not retry this row instance every tick
			return;
		}
		UVerticalBox* Column = static_cast<UVerticalBox*>(GS->SpawnObject(UVerticalBox::StaticClass(), Row->Outer));
		if (!Column)
		{
			RVLog::Line("STATS", "create screen: could not make the Custom Match column");
			s_Anchor.Set(Anchor);
			return;
		}
		g_CmCreate.Players.Set(nullptr);
		g_CmCreate.Bots.Set(nullptr);
		g_CmCreate.Full.Set(nullptr);
		MakeCustomMatchRows(g_CmCreate, L"");
		g_CmRegion.Set(MakeRegionRow());
		auto* P = g_CmCreate.Players.Get();
		auto* B = g_CmCreate.Bots.Get();
		auto* F = g_CmCreate.Full.Get();
		if (!P || !B || !F)
		{
			RVLog::Line("STATS", "create screen: the custom match rows could not be made");
			return;
		}

		// The column takes the same share of the card as the game's own, with a gap between them.
		if (UPanelSlot* S = Row->AddChild(Column))
			if (S->IsA(UHorizontalBoxSlot::StaticClass()))
			{
				auto* HS = static_cast<UHorizontalBoxSlot*>(S);
				if (Column0->Slot && Column0->Slot->IsA(UHorizontalBoxSlot::StaticClass()))
				{
					auto* Like0 = static_cast<UHorizontalBoxSlot*>(Column0->Slot);
					HS->SetSize(Like0->Size);
					HS->SetVerticalAlignment(EVerticalAlignment::VAlign_Top);
					FMargin Pad = Like0->Padding;
					Pad.Left += 24.0f;
					HS->SetPadding(Pad);
				}
			}

		// The heading, in the same font and colour as the game's "Match Mode" one when that is a plain
		// text block in the Match Mode box.
		UPanelWidget* Box = Anchor->GetParent();
		UTextBlock* Heading = nullptr;
		UPanelSlot* HeadingLike = nullptr;
		if (Box)
			for (int32_t I = 0; I < Box->Slots.Count() && !Heading; ++I)
			{
				UPanelSlot* S = Box->Slots[I];
				if (S && S->Content && S->Content->IsA(UTextBlock::StaticClass()))
				{
					Heading = static_cast<UTextBlock*>(GS->SpawnObject(UTextBlock::StaticClass(), Row->Outer));
					if (Heading)
					{
						auto* Template = static_cast<UTextBlock*>(S->Content);
						Heading->SetFont(Template->Font);
						Heading->SetColorAndOpacity(Template->ColorAndOpacity);
						HeadingLike = S;
					}
				}
			}
		g_CmHeading.Set(Heading);
		if (Heading)
		{
			Heading->SetText(MakeText(L"Custom Match"));
			UPanelSlot* S = Column->AddChild(Heading);
			if (S && HeadingLike && S->IsA(UVerticalBoxSlot::StaticClass()) && HeadingLike->IsA(UVerticalBoxSlot::StaticClass()))
				static_cast<UVerticalBoxSlot*>(S)->SetPadding(static_cast<UVerticalBoxSlot*>(HeadingLike)->Padding);
		}

		// The rows: laid out like the Match Mode row (its padding and alignment).
		UVerticalBoxSlot* Like = Anchor->Slot && Anchor->Slot->IsA(UVerticalBoxSlot::StaticClass())
			? static_cast<UVerticalBoxSlot*>(Anchor->Slot) : nullptr;
		UWBP_Sheik_MultiToggle_C* G = g_CmRegion.Get();   // Region first, then the match's own settings
		for (UWBP_Sheik_MultiToggle_C* R : { G, P, B, F })
		{
			if (!R) continue;
			UPanelSlot* S = Column->AddChild(R);
			if (Like && S && S->IsA(UVerticalBoxSlot::StaticClass()))
			{
				auto* VS = static_cast<UVerticalBoxSlot*>(S);
				VS->SetPadding(Like->Padding);
				VS->SetHorizontalAlignment(Like->HorizontalAlignment);
				VS->SetVerticalAlignment(Like->VerticalAlignment);
			}
		}
		const std::string GroupNote = PutCreateRowsInInputGroup(Anchor);
		// Navigation: Right from Match Mode into the column, Up/Down inside it, Left back.
		static_cast<UIGUI_WidgetBase*>(Anchor)->SetNavigationOverrideWidget(ENavigationDirection::Right, G ? G : P);
		for (UWBP_Sheik_MultiToggle_C* R : { G, P, B, F })
			if (R) R->SetNavigationOverrideWidget(ENavigationDirection::Left, Anchor);
		if (G)
		{
			G->SetNavigationOverrideWidget(ENavigationDirection::Down, P);
			P->SetNavigationOverrideWidget(ENavigationDirection::Up, G);
		}
		P->SetNavigationOverrideWidget(ENavigationDirection::Down, B);
		B->SetNavigationOverrideWidget(ENavigationDirection::Up, P);
		B->SetNavigationOverrideWidget(ENavigationDirection::Down, F);
		F->SetNavigationOverrideWidget(ENavigationDirection::Up, B);
		s_Anchor.Set(Anchor);
		RVLog::Line("STATS", std::string("create screen: Custom Match column added beside the game's (") + Chain +
			(Heading ? ")" : ") - no text heading to copy, column has no title") + GroupNote);
	}
}

namespace StatsOverlay
{
	void PinHolidayDecorations()
	{
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (!World || World == g_HolidayPinnedWorld) return;
		g_HolidayPinnedWorld = World;
		ScopedFlag Guard(g_InHandler);
		PinHolidaySections(World);
		HolidayProps::Enable();
	}

	void NotePacket(unsigned long long Socket, const ::sockaddr* To)
	{
		NotePeer(static_cast<SOCKET>(Socket), To);
	}
}
