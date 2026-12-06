// LevelDump.cpp - DEV-ONLY ground truth for the web match view (web-lobby/watch.html).
// Writes what the running game really has in its world: every streaming level (loaded / visible) and every
// grabbable item and vendor with its position, to RVLevelDump.json next to the game exe.
//
// Does nothing unless a file named RVLevelDump.flag sits next to the game exe (checked every 5 s), so a
// shipped Client.dll is unaffected. With the flag: 30 s after a world loads, then every 60 s (world
// composition streams tiles as the player moves - walk around and later dumps include more).

#include "pch.h"
#include "LevelDump.h"

#include <cstdio>
#include <fstream>
#include <string>
#include <windows.h>

using namespace CG;

namespace
{
	std::string ExeDir()
	{
		char p[MAX_PATH] = {};
		GetModuleFileNameA(nullptr, p, MAX_PATH);
		std::string s(p);
		return s.substr(0, s.find_last_of("\\/"));
	}

	std::string Esc(const std::string& s)
	{
		std::string o;
		for (char c : s) { if (c == '"' || c == '\\') o += '\\'; if ((unsigned char)c >= 32) o += c; }
		return o;
	}

	std::string NameOf(const FName& n) { return n.ComparisonIndex == 0 ? std::string("None") : n.GetName(); }

	bool Wanted(const std::string& cls)
	{
		return cls.find("Equip_BP") != std::string::npos || cls.find("VendingMachine") != std::string::npos
			|| cls.find("Spawner") != std::string::npos || cls.find("PlaygroundConsole") != std::string::npos;
	}

	void DumpInner()
	{
		UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
		if (!World) return;
		std::string out = "{\n  \"levels\": [\n";
		int n = World->StreamingLevels.Count(), loaded = 0, visible = 0;
		for (int i = 0; i < n; i++)
		{
			ULevelStreaming* sl = World->StreamingLevels[i];
			if (!sl) continue;
			bool isLoaded = sl->LoadedLevel != nullptr;
			loaded += isLoaded; visible += sl->bShouldBeVisible;
			char b[64];
			sprintf_s(b, "\", \"shouldLoad\": %d, \"shouldShow\": %d, \"loaded\": %d}", (int)sl->bShouldBeLoaded, (int)sl->bShouldBeVisible, (int)isLoaded);
			// PackageNameToLoad is only set for overrides; the level's own package comes from its world asset,
			// or from the loaded ULevel's outer package.
			std::string pkg = NameOf(sl->PackageNameToLoad);
			if (pkg == "None") pkg = NameOf(sl->GetWorldAssetPackageFName());
			if ((pkg == "None" || pkg.empty()) && sl->LoadedLevel) pkg = sl->LoadedLevel->GetFullName();
			out += std::string(i ? ",\n" : "") + "    {\"pkg\": \"" + Esc(pkg) + b;
		}
		out += "\n  ],\n  \"items\": [\n";
		int items = 0;
		for (AActor* a : UObject::FindObjects<AActor>())
		{
			if (!a || !a->Class) continue;
			std::string cls = a->Class->GetName();
			if (!Wanted(cls) || cls.rfind("Default__", 0) == 0) continue;
			std::string full = a->GetFullName();
			if (full.find("Default__") != std::string::npos) continue;
			FVector p = a->K2_GetActorLocation();
			FRotator r = a->K2_GetActorRotation();
			char b[512];
			sprintf_s(b, "%s    {\"cls\": \"%s\", \"name\": \"%s\", \"x\": %.0f, \"y\": %.0f, \"z\": %.0f, \"yaw\": %.1f}",
				items ? ",\n" : "", Esc(cls).c_str(), Esc(a->GetName()).c_str(), p.X, p.Y, p.Z, r.Yaw);
			out += b;
			items++;
		}
		char tail[160];
		sprintf_s(tail, "\n  ],\n  \"summary\": {\"levels\": %d, \"loaded\": %d, \"visible\": %d, \"items\": %d}\n}\n", n, loaded, visible, items);
		out += tail;
		std::ofstream f(ExeDir() + "\\RVLevelDump.json", std::ios::trunc);
		f << out;
	}

	void DumpSEH()
	{
		__try { DumpInner(); }
		__except (EXCEPTION_EXECUTE_HANDLER) { }
	}
}

void LevelDump::Tick()
{
	static DWORD lastFlagCheck = 0, worldSince = 0, lastDump = 0;
	static bool enabled = false;
	static uintptr_t lastWorld = 0;
	DWORD now = GetTickCount();
	if (now - lastFlagCheck > 5000)
	{
		lastFlagCheck = now;
		enabled = GetFileAttributesA((ExeDir() + "\\RVLevelDump.flag").c_str()) != INVALID_FILE_ATTRIBUTES;
	}
	if (!enabled) return;
	UWorld* World = UWorld::GWorld ? UWorld::GWorld[0] : nullptr;
	if ((uintptr_t)World != lastWorld) { lastWorld = (uintptr_t)World; worldSince = now; lastDump = 0; }
	if (!World || now - worldSince < 30000) return;
	if (lastDump && now - lastDump < 60000) return;
	lastDump = now;
	DumpSEH();
}
