// FrontendTabFix.cpp - keeps the frontend tab shortcuts (1 and 2) working
// after the options menu or the social menu is closed.
//
// Opening either menu turns off InputEnabled on the persistent tab manager.
// Closing normally turns it back on, but a close path leaves it off: the tab
// actions still arrive (TabLeft/TabRight are called) and the manager ignores
// them, so 1 and 2 do nothing until the game is restarted. Mouse clicks keep
// working because the tab buttons do not use that gate.
//
// The fix notices either menu come and go and, if the gate is still off after
// it has gone, calls the persistent tab manager's own SetInputEnabled(true).
// That is the override on WBP_Sheik_TabManager_Persistent_C; the base class
// function with the same name does not change the field on this build.
#include "pch.h"
#include "FrontendTabFix.h"
#include "Logger.h"

#include "SDK/Sheik_Classes.h"
#include "SDK/UMG_Classes.h"
#include "SDK/WBP_Sheik_NavigationTabManager_Classes.h"
#include "SDK/WBP_Sheik_ScreenSettings_Classes.h"

using namespace CG;

namespace
{
	// The menu closes with an animation, so the gate is checked a moment
	// after the close and retried for a few seconds.
	constexpr ULONGLONG kFirstRepairMs = 250;
	constexpr ULONGLONG kRepairStepMs = 500;
	constexpr int kMaxRepairTries = 8;

	bool s_SawMenuOpen = false;
	bool s_MenuWasOpen = false;
	ULONGLONG s_MenuClosedAt = 0;
	ULONGLONG s_RepairAt = 0;
	int s_RepairTries = 0;
	ULONGLONG s_NextTick = 0;

	struct FnTable
	{
		UFunction* SettingsBack = nullptr;
		UFunction* SettingsLeftFace = nullptr;
		UFunction* SocialBack = nullptr;
		UFunction* SetInputEnabled = nullptr;            // persistent class
		UFunction* SetInputEnabledBase = nullptr;        // base class fallback
	};

	bool IsLiveObject(UObject* Object, UClass* Expected);   // defined below

	// Looked up once used to mean forever: leaving a match reloads these blueprints, so the held
	// pointers went stale, and a lookup made before the menus loaded stayed null for the session.
	// Once a second a held pointer is checked (cheap) and dropped if it is no longer a live
	// function of that name; a missing one is looked up again at most every five seconds, because
	// each lookup walks the whole object table.
	const FnTable& Functions()
	{
		static FnTable T;
		static ULONGLONG s_NextCheck = 0, s_NextFind = 0;
		const ULONGLONG Now = GetTickCount64();
		if (Now < s_NextCheck)
			return T;
		s_NextCheck = Now + 1000;
		const bool MayFind = Now >= s_NextFind;
		bool Missing = false;
		const auto Keep = [&](UFunction*& Fn, const char* Name)
		{
			if (Fn)
			{
				const char* Dot = strrchr(Name, '.');
				if (!IsLiveObject((UObject*)Fn, UFunction::StaticClass()) || (Dot && Fn->GetName() != Dot + 1))
					Fn = nullptr;
			}
			if (!Fn && MayFind)
				Fn = UObject::FindObject<UFunction>(Name);
			if (!Fn)
				Missing = true;
		};
		Keep(T.SettingsBack, "Function WBP_Sheik_ScreenSettings.WBP_Sheik_ScreenSettings_C.BackPressed_cb");
		Keep(T.SettingsLeftFace, "Function WBP_Sheik_ScreenSettings.WBP_Sheik_ScreenSettings_C.LeftFaceButtonPressed");
		Keep(T.SocialBack, "Function WBP_Sheik_ScreenSocialMenu.WBP_Sheik_ScreenSocialMenu_C.BackPressed_cb");
		Keep(T.SetInputEnabled, "Function WBP_Sheik_TabManager_Persistent.WBP_Sheik_TabManager_Persistent_C.SetInputEnabled");
		Keep(T.SetInputEnabledBase, "Function WBP_Sheik_NavigationTabManager.WBP_Sheik_NavigationTabManager_C.SetInputEnabled");
		if (MayFind && Missing)
			s_NextFind = Now + 5000;
		return T;
	}

	// The class is checked as well as the slot. The engine recycles both object indices and the
	// memory behind them, so a freed widget's slot can come back holding something else at the
	// same address, and index plus address alone would say that is still our manager.
	bool IsLiveObject(UObject* Object, UClass* Expected)
	{
		// Cached widget pointers can point at freed memory. The validation
		// dereferences the object, so it has to answer false instead of
		// faulting when the pointer is not an object any more.
		__try
		{
			if (!Object || Object->InternalIndex < 0)
				return false;
			auto* Item = UObject::GetGlobalObjects().GetItemByIndex(Object->InternalIndex);
			if (!Item || Item->Object != Object || Item->IsUnreachable() || Item->IsPendingKill())
				return false;
			return !Expected || Object->Class == Expected;
		}
		__except (EXCEPTION_EXECUTE_HANDLER) { return false; }
	}

	UWBP_Sheik_NavigationTabManager_C* FindPersistentTabManager()
	{
		// The persistent tab manager has no generated header in this project,
		// so its class is looked up by name once and the instance is used
		// through the base class that declares InputEnabled.
		static UClass* Wanted = nullptr;
		static ULONGLONG NextTry = 0;
		const ULONGLONG Now = GetTickCount64();
		// Leaving a match reloads this blueprint class; a held pointer to the freed one is dropped.
		if (Wanted && (!IsLiveObject((UObject*)Wanted, nullptr) || Wanted->GetName() != "WBP_Sheik_TabManager_Persistent_C"))
			Wanted = nullptr;
		if (!Wanted && Now >= NextTry)
		{
			NextTry = Now + 1000;
			for (UObject* Obj : UObject::FindObjects<UObject>())
			{
				if (Obj && Obj->GetName() == "WBP_Sheik_TabManager_Persistent_C" &&
					Obj->IsA(UClass::StaticClass()))
				{
					Wanted = static_cast<UClass*>(Obj);
					break;
				}
			}
		}
		// The manager lives for the whole frontend. Reuse it while it is still a live object of the
		// right class instead of walking the whole object array ten times a second. A visible one
		// is always reused. A hidden one is reused too, but only until the next visibility check:
		// caching it forever would pin it and miss the visible manager when it appears, which is
		// the moment the repair is for; not caching it at all would walk the array on every 100 ms
		// tick for as long as the menu stays open. One second is the same retry the class lookup
		// above uses and is fast enough to catch the visible manager after a menu closes.
		static UWBP_Sheik_NavigationTabManager_C* Cached = nullptr;
		static ULONGLONG NextVisibleScan = 0;
		if (Cached && IsLiveObject((UObject*)Cached, Wanted))
		{
			if (Cached->IsVisible())
				return Cached;
			if (Now < NextVisibleScan)
				return Cached;
		}
		Cached = nullptr;

		if (!Wanted)
			return nullptr;
		if (Now < NextVisibleScan)
			return nullptr;
		NextVisibleScan = Now + 1000;

		UWBP_Sheik_NavigationTabManager_C* First = nullptr;
		auto& Objects = UObject::GetGlobalObjects();
		for (int32_t I = 0; I < Objects.Count(); ++I)
		{
			UObject* Object = Objects.GetByIndex(I);
			if (!Object || Object->Class != Wanted)
				continue;
			UWBP_Sheik_NavigationTabManager_C* Manager =
				static_cast<UWBP_Sheik_NavigationTabManager_C*>(Object);
			if (!First)
				First = Manager;
			if (Manager->IsVisible())
			{
				Cached = Manager;
				return Manager;
			}
		}
		Cached = First;
		return First;
	}

	// A widget blueprint class found by its short name, looked up once and then reused while it is
	// still a live object. Matching names across the whole object array builds a string for every
	// object (hundreds of thousands, tens of milliseconds); a class pointer compare costs nothing.
	// A class that is not loaded yet is looked for again at most once a second.
	UClass* WidgetClassByName(const char* Name, UClass*& Cache, ULONGLONG& NextTry)
	{
		// Live AND still that class: a reloaded blueprint can put a different class at the
		// address the old one was freed from.
		if (Cache && IsLiveObject((UObject*)Cache, nullptr) && Cache->GetName() == Name)
			return Cache;
		Cache = nullptr;
		const ULONGLONG Now = GetTickCount64();
		if (Now < NextTry)
			return nullptr;
		NextTry = Now + 1000;
		UClass* ClassClass = UClass::StaticClass();
		auto& Objects = UObject::GetGlobalObjects();
		for (int32_t I = 0; I < Objects.Count(); ++I)
		{
			UObject* Object = Objects.GetByIndex(I);
			if (!Object || !Object->IsA(ClassClass) || Object->GetName() != Name)
				continue;
			Cache = static_cast<UClass*>(Object);
			break;
		}
		return Cache;
	}

	// The options menu and the social menu, in one pass that only compares class pointers. The
	// social menu has no SDK package compiled into this project, so its class is matched by name
	// once (WidgetClassByName).
	bool FrontendMenuOpenScan()
	{
		static UClass* s_Social = nullptr;
		static ULONGLONG s_SocialNext = 0;
		UClass* Settings = UWBP_Sheik_ScreenSettings_C::StaticClass();
		UClass* Social = WidgetClassByName("WBP_Sheik_ScreenSocialMenu_C", s_Social, s_SocialNext);
		auto& Objects = UObject::GetGlobalObjects();
		for (int32_t I = 0; I < Objects.Count(); ++I)
		{
			UObject* Object = Objects.GetByIndex(I);
			if (!Object || !Object->Class)
				continue;
			if (Object->Class != Social && !(Settings && Object->IsA(Settings)))
				continue;
			if (Object->GetName().rfind("Default__", 0) == 0)
				continue;
			if (static_cast<UUserWidget*>(Object)->IsVisible())
				return true;
		}
		return false;
	}

	// Asked by every repair tick; a menu opening or closing a quarter of a second late changes
	// nothing a player can see, so the answer is reused that long instead of walking the array again.
	bool FrontendMenuOpen()
	{
		static ULONGLONG s_At = 0;
		static bool s_Open = false;
		const ULONGLONG Now = GetTickCount64();
		if (s_At && Now - s_At < 250)
			return s_Open;
		s_At = Now;
		s_Open = FrontendMenuOpenScan();
		return s_Open;
	}

	void ScheduleRepair(ULONGLONG Now)
	{
		if (!s_RepairAt)
		{
			s_RepairAt = Now + kFirstRepairMs;
			s_RepairTries = 0;
		}
	}

	bool RestoreTabInput(UWBP_Sheik_NavigationTabManager_C* Manager)
	{
		const FnTable& F = Functions();
		UFunction* SetInput = F.SetInputEnabled ? F.SetInputEnabled : F.SetInputEnabledBase;
		if (!SetInput)
			return false;
		struct { bool Value; } Params{ true };
		Manager->ProcessEvent(SetInput, &Params);
		return Manager->InputEnabled;
	}
}

namespace FrontendTabFix
{
	bool OnProcessEvent(UObject* Object, UFunction* Function, void* Parms)
	{
		if (!Function)
			return false;
		const FnTable& F = Functions();
		if (Function == F.SettingsBack || Function == F.SettingsLeftFace ||
			Function == F.SocialBack)
		{
			// A frontend menu is closing. Let its close path finish first;
			// Tick calls SetInputEnabled if the gate is still off.
			s_SawMenuOpen = true;
			ScheduleRepair(GetTickCount64());
		}
		return false;
	}

	void Tick()
	{
		const ULONGLONG Now = GetTickCount64();
		if (Now < s_NextTick)
			return;
		s_NextTick = Now + 100;

		UWBP_Sheik_NavigationTabManager_C* Manager = FindPersistentTabManager();
		if (!Manager)
		{
			s_SawMenuOpen = false;
			s_RepairAt = 0;
			return;
		}

		const bool MenuOpen = FrontendMenuOpen();
		if (MenuOpen)
		{
			s_MenuWasOpen = true;
			if (!Manager->InputEnabled)
				s_SawMenuOpen = true;
		}
		else if (s_MenuWasOpen)
		{
			s_MenuWasOpen = false;
			s_MenuClosedAt = Now;
			// Any close path: if the gate is off after the menu is gone, repair it.
			if (!Manager->InputEnabled)
			{
				s_SawMenuOpen = true;
				ScheduleRepair(Now);
			}
		}

		// A close path that did not pass through BackPressed still shows up
		// here: the menu was open with the gate off and now it is gone.
		if (s_SawMenuOpen && !MenuOpen && !Manager->InputEnabled)
			ScheduleRepair(Now);

		// A close that did restore the gate itself is done; stop watching it.
		if (s_SawMenuOpen && !MenuOpen && Manager->InputEnabled && s_MenuClosedAt &&
			Now - s_MenuClosedAt > 1000)
			s_SawMenuOpen = false;

		if (!s_RepairAt || Now < s_RepairAt)
			return;

		if (MenuOpen)
		{
			// Still open (a confirmation popup, for example). Let the game
			// keep the gate off.
			if (++s_RepairTries > kMaxRepairTries)
				s_RepairAt = 0;
			else
				s_RepairAt = Now + kRepairStepMs;
			return;
		}

		if (Manager->InputEnabled)
		{
			s_RepairAt = 0;
			s_SawMenuOpen = false;
			return;
		}

		if (RestoreTabInput(Manager))
		{
			s_RepairAt = 0;
			s_SawMenuOpen = false;
			return;
		}

		if (++s_RepairTries > kMaxRepairTries)
		{
			s_RepairAt = 0;
			RVLog::Line("RVMENU", "could not restore the tab shortcuts after the frontend menu");
		}
		else
			s_RepairAt = Now + kRepairStepMs;
	}
}
