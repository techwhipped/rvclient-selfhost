#include "pch.h"
#include "ClientConfig.h"
#include "Voice.h"
#include "Logger.h"

#include <string>
#include <cstdlib>
#include <atomic>

namespace
{
	const char* kAutoLoadPresetKey = "auto_load_preset";
	const char* kShowFpsKey = "show_fps";
	const char* kShowNetKey = "show_netstats";
	const char* kMotionBlurKey = "motion_blur";
	const char* kFovKey = "fov";
	const char* kCustomBotsKey = "custom_bots";
	const char* kCustomMaxKey = "custom_max_players";
	const char* kCustomFullKey = "custom_launch_when_full";
	// Set from the game thread (settings rows) and the bridge thread (launcher), so atomics.
	std::atomic<int> s_CustomBots{ -1 }, s_CustomMax{ -1 };
	std::atomic<bool> s_CustomFull{ true };
	std::atomic<long> s_CustomVersion{ 0 };
	// Same "value that can never be a real config value" sentinel the Updater uses for its
	// seed-if-absent checks (Updater.cpp).
	const char* kAbsent = "\x01__absent__";

	int ClampSlot(int slot)
	{
		if (slot < 0) return 0;
		if (slot > 3) return 3;
		return slot;
	}

	bool ReadSwitch(const char* key)
	{
		const std::string v = VoiceConfig::ReadLine(key, "0");
		return v == "1" || v == "true" || v == "on" || v == "yes";
	}

	// The HUD reads these every frame, so keep them in memory after the first read.
	// SetShow* keeps the cache in step with the file.
	bool s_ShowFps = false;
	bool s_ShowNet = false;
	bool s_MotionBlur = true;
	int s_Fov = 90;
	bool s_SwitchesLoaded = false;

	void LoadSwitches()
	{
		if (s_SwitchesLoaded)
			return;
		s_ShowFps = ReadSwitch(kShowFpsKey);
		s_ShowNet = ReadSwitch(kShowNetKey);
		s_MotionBlur = ReadSwitch(kMotionBlurKey);
		s_Fov = ClientConfig::ClampFov(atoi(VoiceConfig::ReadLine(kFovKey, "90").c_str()));
		s_SwitchesLoaded = true;
	}
}

namespace ClientConfig
{
	// Cache GetAutoLoadPreset's disk read: VoiceDeviceUI::Tick polls it every 1s, and a
	// ReadLine() opens/parses RVVoiceConfig.txt on every call. Cache for 5s (PERF fix 2).
	static int s_AutoLoadCache = -1;
	static ULONGLONG s_AutoLoadReadMs = 0;
	const ULONGLONG kAutoLoadCacheMs = 5000;

	void SeedDefaults()
	{
		if (VoiceConfig::ReadLine(kAutoLoadPresetKey, kAbsent) == kAbsent)
		{
			VoiceConfig::WriteLine(kAutoLoadPresetKey, "0");
			RVLog::Line("CLIENTCFG", "seeded auto_load_preset=0 (off) into RVVoiceConfig.txt");
		}
		if (VoiceConfig::ReadLine(kShowFpsKey, kAbsent) == kAbsent)
		{
			VoiceConfig::WriteLine(kShowFpsKey, "0");
			RVLog::Line("CLIENTCFG", "seeded show_fps=0 (off) into RVVoiceConfig.txt");
		}
		if (VoiceConfig::ReadLine(kShowNetKey, kAbsent) == kAbsent)
		{
			VoiceConfig::WriteLine(kShowNetKey, "0");
			RVLog::Line("CLIENTCFG", "seeded show_netstats=0 (off) into RVVoiceConfig.txt");
		}
		if (VoiceConfig::ReadLine(kMotionBlurKey, kAbsent) == kAbsent)
		{
			VoiceConfig::WriteLine(kMotionBlurKey, "1");
			RVLog::Line("CLIENTCFG", "seeded motion_blur=1 into RVVoiceConfig.txt");
		}
		if (VoiceConfig::ReadLine(kFovKey, kAbsent) == kAbsent)
		{
			VoiceConfig::WriteLine(kFovKey, std::to_string(kFovDefault));
			RVLog::Line("CLIENTCFG", "seeded fov=90 into RVVoiceConfig.txt");
		}
	}

	int ClampFov(int degrees)
	{
		// Everyone gets the same range, so a wider view is a preference, not an edge. A
		// hand-edited value outside it is pulled back in (0 / garbage = the default).
		if (degrees <= 0) return kFovDefault;
		if (degrees < kFovMin) return kFovMin;
		if (degrees > kFovMax) return kFovMax;
		return degrees;
	}

	int GetFov()
	{
		LoadSwitches();
		return s_Fov;
	}

	void SetFov(int degrees)
	{
		LoadSwitches();
		s_Fov = ClampFov(degrees);
		VoiceConfig::WriteLine(kFovKey, std::to_string(s_Fov));
		RVLog::Line("CLIENTCFG", "fov set to " + std::to_string(s_Fov));
	}

	CustomMatchSettings CapCustomMatch(CustomMatchSettings s)
	{
		if (s.MaxPlayers < 2) s.MaxPlayers = 2;
		if (s.MaxPlayers > kCustomPlaces) s.MaxPlayers = kCustomPlaces;
		if (s.Bots < 0) s.Bots = 0;
		if (s.Bots > kCustomPlaces - s.MaxPlayers) s.Bots = kCustomPlaces - s.MaxPlayers;
		return s;
	}

	CustomMatchSettings GetCustomMatch()
	{
		if (s_CustomMax.load() < 0)
		{
			CustomMatchSettings s;
			s.Bots = atoi(VoiceConfig::ReadLine(kCustomBotsKey, "0").c_str());
			s.MaxPlayers = atoi(VoiceConfig::ReadLine(kCustomMaxKey, "40").c_str());
			s.LaunchWhenFull = VoiceConfig::ReadLine(kCustomFullKey, "1") != "0";
			s = CapCustomMatch(s);
			s_CustomBots = s.Bots;
			s_CustomFull = s.LaunchWhenFull;
			s_CustomMax = s.MaxPlayers;
		}
		CustomMatchSettings s;
		s.Bots = s_CustomBots.load();
		s.MaxPlayers = s_CustomMax.load();
		s.LaunchWhenFull = s_CustomFull.load();
		return s;
	}

	void SetCustomMatch(CustomMatchSettings s, bool fromLauncher)
	{
		s = CapCustomMatch(s);
		const CustomMatchSettings was = GetCustomMatch();
		if (was.Bots == s.Bots && was.MaxPlayers == s.MaxPlayers && was.LaunchWhenFull == s.LaunchWhenFull)
			return;
		s_CustomBots = s.Bots;
		s_CustomMax = s.MaxPlayers;
		s_CustomFull = s.LaunchWhenFull;
		VoiceConfig::WriteLine(kCustomBotsKey, std::to_string(s.Bots));
		VoiceConfig::WriteLine(kCustomMaxKey, std::to_string(s.MaxPlayers));
		VoiceConfig::WriteLine(kCustomFullKey, s.LaunchWhenFull ? "1" : "0");
		++s_CustomVersion;
		RVLog::Line("CLIENTCFG", std::string("custom match settings ") + (fromLauncher ? "from the launcher" : "set") +
			": bots " + std::to_string(s.Bots) + ", max players " + std::to_string(s.MaxPlayers) +
			", launch when full " + (s.LaunchWhenFull ? "on" : "off"));
	}

	long CustomMatchVersion() { return s_CustomVersion.load(); }

	static std::atomic<bool> s_CustomBusy{ false };
	static std::atomic<int> s_CustomQueuePos{ 0 };
	static std::atomic<long> s_CustomBusyVersion{ 0 };
	void SetCustomBusy(bool busy, int position)
	{
		if (position < 0) position = 0;
		if (s_CustomBusy.load() == busy && s_CustomQueuePos.load() == position) return;
		s_CustomBusy = busy;
		s_CustomQueuePos = position;
		++s_CustomBusyVersion;
		RVLog::Line("CLIENTCFG", std::string("custom servers ") + (busy ? "all busy" : "free") +
			(position ? ", in line at #" + std::to_string(position) : std::string()));
	}
	bool CustomBusy() { return s_CustomBusy.load(); }

	// The region list is read on the game thread and written on the bridge's: one SRW lock.
	static SRWLOCK s_RegionLock = SRWLOCK_INIT;
	static std::vector<CustomRegion> s_Regions;
	static std::string s_RegionChoice = "auto";
	static std::atomic<long> s_RegionsVersion{ 0 };
	void SetCustomRegions(const std::vector<CustomRegion>& regions, const std::string& selected)
	{
		AcquireSRWLockExclusive(&s_RegionLock);
		bool Same = s_RegionChoice == (selected.empty() ? "auto" : selected) && s_Regions.size() == regions.size();
		for (size_t I = 0; Same && I < regions.size(); ++I)
			Same = s_Regions[I].Key == regions[I].Key && s_Regions[I].Label == regions[I].Label;
		if (!Same)
		{
			s_Regions = regions;
			s_RegionChoice = selected.empty() ? "auto" : selected;
		}
		ReleaseSRWLockExclusive(&s_RegionLock);
		if (Same) return;
		++s_RegionsVersion;
		RVLog::Line("CLIENTCFG", "custom match regions: " + std::to_string(regions.size()) + ", picked " + (selected.empty() ? "auto" : selected));
	}
	std::vector<CustomRegion> GetCustomRegions()
	{
		AcquireSRWLockShared(&s_RegionLock);
		std::vector<CustomRegion> Copy = s_Regions;
		ReleaseSRWLockShared(&s_RegionLock);
		return Copy;
	}
	std::string GetCustomRegionChoice()
	{
		AcquireSRWLockShared(&s_RegionLock);
		std::string Copy = s_RegionChoice;
		ReleaseSRWLockShared(&s_RegionLock);
		return Copy;
	}
	void SetCustomRegionChoice(const std::string& key)
	{
		AcquireSRWLockExclusive(&s_RegionLock);
		s_RegionChoice = key.empty() ? "auto" : key;
		ReleaseSRWLockExclusive(&s_RegionLock);
		++s_RegionsVersion;
	}
	long CustomRegionsVersion() { return s_RegionsVersion.load(); }

	// Matchmaking region (see ClientConfig.h) - same locking as the custom-match regions above.
	static SRWLOCK s_MmRegionLock = SRWLOCK_INIT;
	static std::vector<CustomRegion> s_MmRegions;
	static std::string s_MmRegionChoice = "auto";
	static bool s_MmRegionLocked = false;
	void SetMatchRegions(const std::vector<CustomRegion>& regions, const std::string& selected, bool locked)
	{
		AcquireSRWLockExclusive(&s_MmRegionLock);
		s_MmRegions = regions;
		s_MmRegionChoice = selected.empty() ? "auto" : selected;
		s_MmRegionLocked = locked;
		ReleaseSRWLockExclusive(&s_MmRegionLock);
	}
	std::vector<CustomRegion> GetMatchRegions()
	{
		AcquireSRWLockShared(&s_MmRegionLock);
		std::vector<CustomRegion> Copy = s_MmRegions;
		ReleaseSRWLockShared(&s_MmRegionLock);
		return Copy;
	}
	std::string GetMatchRegionChoice()
	{
		AcquireSRWLockShared(&s_MmRegionLock);
		std::string Copy = s_MmRegionChoice;
		ReleaseSRWLockShared(&s_MmRegionLock);
		return Copy;
	}
	bool MatchRegionLocked()
	{
		AcquireSRWLockShared(&s_MmRegionLock);
		const bool L = s_MmRegionLocked;
		ReleaseSRWLockShared(&s_MmRegionLock);
		return L;
	}
	void SetMatchRegionChoice(const std::string& key)
	{
		AcquireSRWLockExclusive(&s_MmRegionLock);
		s_MmRegionChoice = key.empty() ? "auto" : key;
		ReleaseSRWLockExclusive(&s_MmRegionLock);
	}
	int CustomQueuePosition() { return s_CustomQueuePos.load(); }
	long CustomBusyVersion() { return s_CustomBusyVersion.load(); }

	int GetAutoLoadPreset()
	{
		const ULONGLONG now = GetTickCount64();
		if (s_AutoLoadCache >= 0 && now - s_AutoLoadReadMs < kAutoLoadCacheMs)
			return s_AutoLoadCache;
		s_AutoLoadReadMs = now;
		int v = atoi(VoiceConfig::ReadLine(kAutoLoadPresetKey, "0").c_str());
		s_AutoLoadCache = ClampSlot(v);
		return s_AutoLoadCache;
	}

	void SetAutoLoadPreset(int slot)
	{
		slot = ClampSlot(slot);
		VoiceConfig::WriteLine(kAutoLoadPresetKey, std::to_string(slot));
		// Keep the cache consistent with the write so a read within the cache window
		// can't return a stale slot after the user changes it.
		s_AutoLoadCache = slot;
		s_AutoLoadReadMs = GetTickCount64();
		RVLog::Line("CLIENTCFG", "auto_load_preset set to " + std::to_string(slot));
	}

	bool GetShowFps()
	{
		LoadSwitches();
		return s_ShowFps;
	}

	void SetShowFps(bool on)
	{
		LoadSwitches();
		s_ShowFps = on;
		VoiceConfig::WriteLine(kShowFpsKey, on ? "1" : "0");
		RVLog::Line("CLIENTCFG", std::string("show_fps set to ") + (on ? "1" : "0"));
	}

	bool GetShowNetworkStats()
	{
		LoadSwitches();
		return s_ShowNet;
	}

	void SetShowNetworkStats(bool on)
	{
		LoadSwitches();
		s_ShowNet = on;
		VoiceConfig::WriteLine(kShowNetKey, on ? "1" : "0");
		RVLog::Line("CLIENTCFG", std::string("show_netstats set to ") + (on ? "1" : "0"));
	}

	bool GetMotionBlur()
	{
		LoadSwitches();
		return s_MotionBlur;
	}

	void SetMotionBlur(bool on)
	{
		LoadSwitches();
		s_MotionBlur = on;
		VoiceConfig::WriteLine(kMotionBlurKey, on ? "1" : "0");
		RVLog::Line("CLIENTCFG", std::string("motion_blur set to ") + (on ? "1" : "0"));
	}
}
