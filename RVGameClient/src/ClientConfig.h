// ClientConfig.h - client-wide (non-voice) settings that live in RVVoiceConfig.txt.
//
// RVVoiceConfig.txt is the only persistent client settings file, and it already carries
// non-voice keys (auto_update / update_repo / update_skip_version for the Updater). This
// namespace adds the character-preset keys and keeps the ReadLine/WriteLine plumbing in one
// place instead of scattering VoiceConfig calls through CharacterMenu/Hook/VoiceDeviceTest.
//
// Currently just auto_load_preset: which named preset slot (1-3) to auto-load every time the
// game starts, or 0 for "off".
#pragma once

#include <string>
#include <vector>

namespace ClientConfig
{
	// Writes any missing client keys with their default value (+ nothing if they already
	// exist). Call once at startup, after the config file is known to exist.
	void SeedDefaults();

	// The preset slot to auto-load on launch: 1-3, or 0 = disabled. Reads the file live each
	// call (cheap - it's a small text file) and range-clamps, so a hand-edited out-of-range
	// value is treated as 0.
	int GetAutoLoadPreset();

	// Persists the auto-load slot (clamped to 0..3) to RVVoiceConfig.txt.
	void SetAutoLoadPreset(int slot);

	// In-game performance overlay switches, stored in RVVoiceConfig.txt.
	bool GetShowFps();
	void SetShowFps(bool on);
	bool GetShowNetworkStats();
	void SetShowNetworkStats(bool on);

	// Post-process setting applied through a console command.
	bool GetMotionBlur();
	void SetMotionBlur(bool on);

	// Field of view, in degrees. ONE range for everybody (80-100, default 90 - the game's own):
	// a much wider view shows more of the fight than other players see, which is why PR #27
	// removed the old 90-120 row. Within the same capped range it is a comfort setting.
	// StatsOverlay also holds the camera to this range in a match (console, other mods).
	constexpr int kFovMin = 80;
	constexpr int kFovMax = 100;
	constexpr int kFovDefault = 90;
	int ClampFov(int degrees);
	int GetFov();
	void SetFov(int degrees);

	// Custom matches this player creates (the game's Social > Create, or the launcher's Create tab):
	// how many people may join, how many bots, and whether a full barge launches at once. The
	// launcher keeps the backend's copy and this one in step (CUSTOMSETTINGS over the bridge).
	// Players + bots fill at most kCustomPlaces places: the bots give way to the player cap.
	constexpr int kCustomPlaces = 40;
	struct CustomMatchSettings { int Bots = 0; int MaxPlayers = kCustomPlaces; bool LaunchWhenFull = true; };
	CustomMatchSettings CapCustomMatch(CustomMatchSettings s);
	CustomMatchSettings GetCustomMatch();
	// fromLauncher: the launcher sent it (nothing to send back). Bumps CustomMatchVersion.
	void SetCustomMatch(CustomMatchSettings s, bool fromLauncher);
	// Changes every time the settings change - the settings rows redraw when it moves.
	long CustomMatchVersion();

	// Every custom server busy right now (the launcher says so): the game's Create Restricted Match
	// screen then reads "Reserve Slot" - its Create puts the player in line. Position = my place in
	// that line (0 = not in it). Bumps CustomBusyVersion.
	void SetCustomBusy(bool busy, int position);
	bool CustomBusy();
	int CustomQueuePosition();
	long CustomBusyVersion();

	// Where the custom matches this player creates run: the regions that have a custom-match server
	// (the launcher sends them, each label with its free count) and the one picked. Key "auto" = Auto
	// (the Region page's choice, or the nearest). Both bump CustomRegionsVersion.
	struct CustomRegion { std::string Key; std::wstring Label; };
	void SetCustomRegions(const std::vector<CustomRegion>& regions, const std::string& selected);
	std::vector<CustomRegion> GetCustomRegions();
	std::string GetCustomRegionChoice();
	void SetCustomRegionChoice(const std::string& key);   // picked in the game (the caller tells the launcher)
	long CustomRegionsVersion();

	// The MATCHMAKING region (the launcher's Region picker): Auto, Preferred regions, a region, a community or
	// a private server - the list and the current pick, from the launcher. Shown on the Playground queue bar,
	// where it can be switched (the caller tells the launcher, which saves it on the account). Locked: in a
	// party the leader's choice applies, so the game shows it read-only.
	void SetMatchRegions(const std::vector<CustomRegion>& regions, const std::string& selected, bool locked);
	std::vector<CustomRegion> GetMatchRegions();
	std::string GetMatchRegionChoice();
	bool MatchRegionLocked();
	void SetMatchRegionChoice(const std::string& key);
}
